// CaccaGotchi AEC bench: runs Espressif's echo canceller (esp-sr, the same
// library and settings as firmware/main/audio/engines/afe_audio_engine.cc)
// on 16 kHz audio stored in flash, and writes the result back to flash.
//
// Input  ("pcmin" partition):  "AECB" u32 samples u32 channels(=2) u32 rate
//                               u32 flags, then int16 interleaved [mic, reference].
// Output ("pcmout" partition): "AECO" u32 samples u32 afe_offset u32 raw_offset
//                               then int16 mono: AFE output at afe_offset,
//                               plain aec_process() output at raw_offset (bytes).
//
// Same binary in QEMU (tools/aec_sim/run_bench.py) and on the board.
#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdbool.h>
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_cpu.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"

#include "esp_aec.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"

static const char* TAG = "aec_bench";

void qemu_fp_emu_install(void);
void selftest_run(void);
uint32_t qemu_fp_emu_count(void);

static void install_core1(void* arg) {
    qemu_fp_emu_install();
    xTaskNotifyGive((TaskHandle_t)arg);
    vTaskDelete(NULL);
}

typedef struct {
    char magic[4];
    uint32_t samples;
    uint32_t channels;
    uint32_t rate;
    uint32_t flags;  // bit 0: also time the other AEC modes (diagnostics)
                     // bit 1: skip the AFE run (its output equals aec_process's)
                     // bits 4-5: NLP level + 1 (0 = firmware default, very aggressive)
} in_header_t;

typedef struct {
    char magic[4];
    uint32_t samples;
    uint32_t afe_offset;
    uint32_t raw_offset;
} out_header_t;

static const esp_partition_t* in_part;
static const esp_partition_t* out_part;
static in_header_t in_hdr;

#define OUT_AFE_OFFSET 4096
#define OUT_RAW_OFFSET (1024 * 1024)

// Reads samples [start, start+n) of the interleaved input into dst.
static void read_input(int16_t* dst, uint32_t start, uint32_t n) {
    size_t off = sizeof(in_header_t) + (size_t)start * in_hdr.channels * sizeof(int16_t);
    ESP_ERROR_CHECK(esp_partition_read(in_part, off, dst, (size_t)n * in_hdr.channels * sizeof(int16_t)));
}

static aec_nlp_level_t nlp_level(void) {
    uint32_t v = (in_hdr.flags >> 4) & 3;
    return v == 0 ? AEC_NLP_LEVEL_VERYAGGR : (aec_nlp_level_t)(v - 1);
}

static void write_output(uint32_t base, uint32_t start, const int16_t* src, uint32_t n) {
    ESP_ERROR_CHECK(esp_partition_write(out_part, base + start * sizeof(int16_t), src, n * sizeof(int16_t)));
}

// 1) Plain aec_process(), timed frame by frame with the CPU cycle counter.
static void run_raw_aec_mode(aec_mode_t mode, bool save) {
    aec_config_t cfg = {
        .mic_num = 1,
        .ref_num = 1,
        .out_num = 1,
        .filter_length = 4,
        .sample_rate = 16000,
        .caps = MALLOC_CAP_SPIRAM,
        .mode = mode,
        .nlp_level = nlp_level(),
    };
    aec_handle_t* aec = aec_create_from_config(&cfg);
    if (aec == NULL) {
        // Older signature fallback.
        aec = aec_create(16000, 4, 1, AEC_MODE_FD_LOW_COST);
    }
    if (aec == NULL) {
        ESP_LOGE(TAG, "aec_create failed");
        return;
    }
    const int chunk = aec_get_chunksize(aec);
    ESP_LOGI(TAG, "aec created, chunk %d", chunk);
    int16_t* inter = heap_caps_aligned_alloc(16, chunk * 2 * sizeof(int16_t), MALLOC_CAP_DEFAULT);
    int16_t* mic = heap_caps_aligned_alloc(16, chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    int16_t* ref = heap_caps_aligned_alloc(16, chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    int16_t* out = heap_caps_aligned_alloc(16, chunk * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    uint64_t total_cycles = 0;
    uint32_t max_cycles = 0;
    int64_t total_us = 0;
    uint32_t frames = 0;
    double in_energy = 0, out_energy = 0;
    for (uint32_t pos = 0; pos + chunk <= in_hdr.samples; pos += chunk) {
        read_input(inter, pos, chunk);
        for (int i = 0; i < chunk; i++) {
            mic[i] = inter[2 * i];
            ref[i] = inter[2 * i + 1];
        }
        int64_t t0 = esp_timer_get_time();
        uint32_t c0 = esp_cpu_get_cycle_count();
        aec_process(aec, mic, ref, out);
        uint32_t c = esp_cpu_get_cycle_count() - c0;
        total_us += esp_timer_get_time() - t0;
        total_cycles += c;
        if (c > max_cycles) max_cycles = c;
        frames++;
        for (int i = 0; i < chunk; i++) {
            in_energy += (double)mic[i] * mic[i];
            out_energy += (double)out[i] * out[i];
        }
        if (save) write_output(OUT_RAW_OFFSET, pos, out, chunk);
    }
    ESP_LOGI(TAG, "RAW_AEC mode=%s nlp=%s chunk=%d frames=%" PRIu32 " avg_cycles=%" PRIu64
             " max_cycles=%" PRIu32 " avg_us=%" PRId64 " out_vs_mic_db=%.1f",
             aec_get_mode_string(cfg.mode), aec_get_nlp_string(cfg.nlp_level), chunk, frames,
             frames ? total_cycles / frames : 0, max_cycles, frames ? total_us / frames : 0,
             10 * log10((out_energy + 1) / (in_energy + 1)));
    aec_destroy(aec);
    free(inter);
    free(mic);
    free(ref);
    free(out);
}

// 2) The AFE exactly as AfeAudioEngine sets it up for a codec with a
// reference channel ("MR", FD type, low cost, very aggressive NLP), minus the
// VAD and wake word models (not needed to judge the echo canceller).
static const esp_afe_sr_iface_t* afe_iface;
static esp_afe_sr_data_t* afe_data;
static volatile uint32_t fed_samples, fetched_samples;

static void feed_task(void* arg) {
    const int chunk = afe_iface->get_feed_chunksize(afe_data);
    int16_t* buf = heap_caps_malloc(chunk * 2 * sizeof(int16_t), MALLOC_CAP_DEFAULT);
    for (uint32_t pos = 0; pos + chunk <= in_hdr.samples; pos += chunk) {
        // Stay a few frames ahead of the fetch side, like the real mic does.
        while (fed_samples - fetched_samples > (uint32_t)chunk * 6) {
            vTaskDelay(1);
        }
        read_input(buf, pos, chunk);
        afe_iface->feed(afe_data, buf);
        fed_samples = pos + chunk;
    }
    free(buf);
    vTaskDelete(NULL);
}

static void run_afe(void) {
    afe_config_t* cfg = afe_config_init("MR", NULL, AFE_TYPE_FD, AFE_MODE_LOW_COST);
    cfg->aec_init = true;
    // FD_HIGH_PERF: Espressif's QEMU runs the LOW_COST variant's int16 FFT
    // code wrong (garbage out, even with a silent reference); HIGH_PERF's
    // float path checks out (see selftest.c), so the bench uses it.
    cfg->aec_mode = AEC_MODE_FD_HIGH_PERF;
    cfg->aec_nlp_level = nlp_level();
    cfg->ns_init = false;
    cfg->vad_init = false;
    cfg->wakenet_init = false;
    cfg->agc_init = false;
    cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    ESP_LOGI(TAG, "AFE aec_filter_length %d", cfg->aec_filter_length);
    afe_iface = esp_afe_handle_from_config(cfg);
    afe_data = afe_iface->create_from_config(cfg);
    afe_config_free(cfg);
    if (afe_data == NULL) {
        ESP_LOGE(TAG, "AFE create failed");
        return;
    }
    afe_iface->print_pipeline(afe_data);
    afe_iface->enable_aec(afe_data);
    ESP_LOGI(TAG, "AFE feed chunk %d, fetch chunk %d", afe_iface->get_feed_chunksize(afe_data),
             afe_iface->get_fetch_chunksize(afe_data));

    fed_samples = fetched_samples = 0;
    xTaskCreatePinnedToCore(feed_task, "feed", 8192, NULL, 5, NULL, 0);
    uint32_t out_pos = 0;
    const uint32_t total = in_hdr.samples;
    while (out_pos + afe_iface->get_fetch_chunksize(afe_data) <= total) {
        afe_fetch_result_t* r = afe_iface->fetch_with_delay(afe_data, pdMS_TO_TICKS(2000));
        if (r == NULL || r->ret_value == ESP_FAIL || r->data_size <= 0) {
            if (fed_samples >= total - (total % afe_iface->get_feed_chunksize(afe_data))) break;
            continue;
        }
        uint32_t n = r->data_size / sizeof(int16_t);
        write_output(OUT_AFE_OFFSET, out_pos, r->data, n);
        out_pos += n;
        fetched_samples = out_pos;
    }
    ESP_LOGI(TAG, "AFE_DONE samples=%" PRIu32, out_pos);
    afe_iface->destroy(afe_data);
}

void app_main(void) {
    qemu_fp_emu_install();
    xTaskCreatePinnedToCore(install_core1, "emu1", 2048, xTaskGetCurrentTaskHandle(), 5, NULL, 1);
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    selftest_run();
    in_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "pcmin");
    out_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "pcmout");
    if (!in_part || !out_part) {
        ESP_LOGE(TAG, "partitions missing");
        return;
    }
    ESP_ERROR_CHECK(esp_partition_read(in_part, 0, &in_hdr, sizeof(in_hdr)));
    if (memcmp(in_hdr.magic, "AECB", 4) != 0 || in_hdr.channels != 2 || in_hdr.rate != 16000) {
        ESP_LOGE(TAG, "bad input header");
        return;
    }
    ESP_LOGI(TAG, "input: %" PRIu32 " samples (%.1f s)", in_hdr.samples, in_hdr.samples / 16000.0);
    ESP_ERROR_CHECK(esp_partition_erase_range(out_part, 0, out_part->size));
    ESP_LOGI(TAG, "output erased");

    if (in_hdr.flags & 1) {
        run_raw_aec_mode(AEC_MODE_SR_LOW_COST, false);
        run_raw_aec_mode(AEC_MODE_SR_HIGH_PERF, false);
        run_raw_aec_mode(AEC_MODE_FD_LOW_COST, false);
    }
    run_raw_aec_mode(AEC_MODE_FD_HIGH_PERF, true);
    if (!(in_hdr.flags & 2)) run_afe();

    out_header_t oh = {{'A', 'E', 'C', 'O'}, in_hdr.samples, OUT_AFE_OFFSET, OUT_RAW_OFFSET};
    ESP_ERROR_CHECK(esp_partition_write(out_part, 0, &oh, sizeof(oh)));
    ESP_LOGI(TAG, "internal free %u, psram free %u", heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "emulated FPU seed instructions: %" PRIu32 " (0 on the real chip)", qemu_fp_emu_count());
    ESP_LOGI(TAG, "BENCH_DONE");
}
