// CaccaGotchi: development-only tools, see caccagotchi_dev.h.
#include "caccagotchi_dev.h"

#if CONFIG_CACCAGOTCHI_DEV_CONSOLE || CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || \
    CONFIG_CACCAGOTCHI_DEV_POWER_TRACE || CONFIG_CACCAGOTCHI_DEV_PCM_DUMP

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <driver/usb_serial_jtag.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_private/esp_clk.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_attr.h>
#include <esp_debug_helpers.h>
#include <esp_cpu_utils.h>
#include <esp_private/panic_internal.h>
#include <xtensa_context.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <freertos/message_buffer.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>
#include <mbedtls/base64.h>
#include <cstdarg>

#include "application.h"
#include "board.h"
#include "audio/codecs/es8311_audio_codec.h"
#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
#include "assets/lang_config.h"
#endif
#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
#include <esp_pm.h>
#include <esp_sleep.h>
#endif

#define TAG "dev"

namespace caccagotchi_dev {

#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
static std::atomic<int> mic_arm_s_{0};  // "rec": seconds to record from the next mic block
struct Rec {
    const char* kind;
    int16_t* buf = nullptr;
    size_t cap = 0, len = 0, want = 0;
    int rate = 0, channels = 1;
    int64_t start_us = 0;
    std::atomic<int> state{0};  // 0 idle/recording, 1 full (task prints), 2 printing
};
static Rec rec_out_{"out"}, rec_mic_{"mic"};
#endif

static int WifiRssi() {
    wifi_ap_record_t ap = {};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}

// Wi-Fi power save: none = radio always on, min/max = sleeps between beacons
// (packets can wait up to a beacon interval, ~100 ms or more).
static const char* WifiPs() {
    wifi_ps_type_t ps;
    if (esp_wifi_get_ps(&ps) != ESP_OK)
        return "?";
    return ps == WIFI_PS_NONE ? "none" : ps == WIFI_PS_MIN_MODEM ? "min" : "max";
}

static int CpuMhz() { return esp_clk_cpu_freq() / 1000000; }

#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
void DumpPowerLines();
#endif

#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE || CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
// E-paper BUSY intervals (display task writes, readers only take snapshots)
static std::atomic<int64_t> epd_busy_since_us_{0}, epd_last_start_us_{0}, epd_last_end_us_{0};
static std::atomic<uint32_t> epd_refreshes_{0};
static std::atomic<int64_t> epd_busy_total_us_{0};

void EpdBusy(bool busy) {
    int64_t now = esp_timer_get_time();
    if (busy) {
        epd_busy_since_us_ = now;
        epd_last_start_us_ = now;
    } else {
        epd_busy_since_us_ = 0;
        epd_last_end_us_ = now;
        epd_refreshes_++;
        epd_busy_total_us_ += now - epd_last_start_us_.load();
    }
}
#endif

#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
// ---------------------------------------------------------------- experiments
// "prio <task> <n>": keep a task at priority n, re-applied every 100 ms because
// some tasks (udp_receive) are recreated for every conversation.
static std::atomic<int> wake_override_{-1};
static std::atomic<int64_t> wake_override_until_us_{0};
void (*on_wake_override_changed)() = nullptr;
void (*on_button)(int which) = nullptr;
int WakeOverride() { return wake_override_.load(); }
static std::atomic<int> usb_power_override_{-1};
void (*on_usb_power_override_changed)() = nullptr;
void (*on_update_now)() = nullptr;
int UsbPowerOverride() { return usb_power_override_.load(); }
void SetWakeOverride(int v) {
    wake_override_ = v;
    wake_override_until_us_ = 0;
    if (on_wake_override_changed) on_wake_override_changed();
}
void SetUsbPowerOverride(int v) {
    usb_power_override_ = v;
    if (on_usb_power_override_changed) on_usb_power_override_changed();
}

static char prio_task_[configMAX_TASK_NAME_LEN] = "";
static int prio_value_ = -1;

static void ApplyPriorityOverride() {
    if (prio_value_ < 0 || !prio_task_[0])
        return;
    TaskHandle_t t = xTaskGetHandle(prio_task_);
    if (t && (int)uxTaskPriorityGet(t) != prio_value_) {
        vTaskPrioritySet(t, prio_value_);
        ESP_LOGI(TAG, "DEV_PRIO %s -> %d", prio_task_, prio_value_);
    }
}

// "netlog <ip> <port>": also send every log line by UDP to that address
// (RAM only). With the wake word off the chip light-sleeps and USB goes
// silent, but Wi-Fi keeps working, so tools/dev/epd_capture.py --netlog still
// sees the log (until Wi-Fi itself is off). Each line costs a Wi-Fi packet:
// power figures read a little high while it is on.
static int netlog_sock_ = -1;
static sockaddr_in netlog_dest_ = {};
static SemaphoreHandle_t netlog_mutex_ = nullptr;
static MessageBufferHandle_t netlog_queue_ = nullptr;
static TaskHandle_t netlog_task_ = nullptr;
static char netlog_buf_[512];

// Logging tasks only copy the line into a buffer (never wait: a full buffer
// or a busy formatter drops the line); this task does the sending, so a
// stalled network (Wi-Fi restarting) cannot block whoever logged.
static void NetlogTask(void*) {
    static char line[512];
    for (;;) {
        size_t n = xMessageBufferReceive(netlog_queue_, line, sizeof(line), portMAX_DELAY);
        int s = netlog_sock_;
        if (n > 0 && s >= 0) {
            sendto(s, line, n, MSG_DONTWAIT, (sockaddr*)&netlog_dest_, sizeof(netlog_dest_));
        }
    }
}

// Black box: the last log lines, kept in RTC memory, which survives a crash
// reboot (not a power cut). Printed at the next boot after a crash or a
// watchdog reset: the only record of what happened while USB and Wi-Fi were
// off (doze, light sleep).
static constexpr uint32_t kBlackboxMagic = 0xCA55B0C5;
struct Blackbox {
    uint32_t magic;
    uint32_t head;  // total bytes written; data wraps
    char data[3072];
};
RTC_NOINIT_ATTR static Blackbox blackbox_;

static void BlackboxWrite(const char* p, size_t n) {
    for (size_t i = 0; i < n; i++) blackbox_.data[(blackbox_.head + i) % sizeof(blackbox_.data)] = p[i];
    blackbox_.head += n;
}

#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
// Panic hooks (linker --wrap, main/CMakeLists.txt): the panic text goes only
// to USB, so the reason and a backtrace are also written here. Only plain
// stores: this runs inside the panic handler.
static void BlackboxStr(const char* s) {
    if (s) BlackboxWrite(s, strlen(s));
}
static void BlackboxHex(uint32_t v) {
    char b[11] = "0x";
    for (int i = 0; i < 8; i++) b[2 + i] = "0123456789abcdef"[(v >> (28 - 4 * i)) & 0xf];
    b[10] = 0;
    BlackboxStr(b);
}
static void BlackboxDec(int v) {
    char b[12];
    int n = 0;
    unsigned u = v < 0 ? -v : v;
    do { b[n++] = '0' + u % 10; u /= 10; } while (u && n < 11);
    if (v < 0) BlackboxStr("-");
    while (n) BlackboxWrite(&b[--n], 1);
}
static void BlackboxBacktrace(esp_backtrace_frame_t frame) {
    BlackboxStr("PANIC Backtrace:");
    for (int i = 0; i < 24; i++) {
        BlackboxStr(" ");
        BlackboxHex(esp_cpu_process_stack_pc(frame.pc));
        BlackboxStr(":");
        BlackboxHex(frame.sp);
        if (frame.next_pc == 0 || !esp_backtrace_get_next_frame(&frame)) break;
    }
    BlackboxStr("\n");
}
extern "C" {
void __real_esp_system_abort(const char* details) __attribute__((noreturn));
void __wrap_esp_system_abort(const char* details) {
    BlackboxStr("PANIC abort: ");
    BlackboxStr(details);
    BlackboxStr("\n");
    esp_backtrace_frame_t frame = {};
    esp_backtrace_get_start(&frame.pc, &frame.sp, &frame.next_pc);
    BlackboxBacktrace(frame);
    __real_esp_system_abort(details);
}
void __real__esp_error_check_failed(esp_err_t rc, const char* file, int line, const char* function,
                                    const char* expression);
void __wrap__esp_error_check_failed(esp_err_t rc, const char* file, int line, const char* function,
                                    const char* expression) {
    BlackboxStr("PANIC ESP_ERROR_CHECK failed: ");
    BlackboxStr(esp_err_to_name(rc));
    BlackboxStr(" (");
    BlackboxHex((uint32_t)rc);
    BlackboxStr(") at ");
    BlackboxStr(file);
    BlackboxStr(":");
    BlackboxDec(line);
    BlackboxStr(" in ");
    BlackboxStr(function);
    BlackboxStr(": ");
    BlackboxStr(expression);
    BlackboxStr("\n");
    __real__esp_error_check_failed(rc, file, line, function, expression);
}
void __real_esp_panic_handler(panic_info_t* info);
void __wrap_esp_panic_handler(panic_info_t* info) {
    if (info && info->frame && info->exception != PANIC_EXCEPTION_ABORT) {  // abort: done above
        BlackboxStr("PANIC exception: ");
        BlackboxStr(info->reason);
        BlackboxStr(" at ");
        BlackboxHex((uint32_t)info->addr);
        BlackboxStr(" core ");
        BlackboxDec(info->core);
        BlackboxStr("\n");
        const XtExcFrame* f = (const XtExcFrame*)info->frame;
        esp_backtrace_frame_t frame = {.pc = (uint32_t)f->pc, .sp = (uint32_t)f->a1, .next_pc = (uint32_t)f->a0, .exc_frame = f};
        BlackboxBacktrace(frame);
    }
    __real_esp_panic_handler(info);
}
}
#endif

// At boot, a crash's black box is copied to PSRAM ("crash" prints it any
// time later: at boot USB is often not reconnected yet).
static char* crash_copy_ = nullptr;
static size_t crash_len_ = 0;
static int crash_reason_ = 0;

static void BlackboxKeep(esp_reset_reason_t reason) {
    crash_reason_ = (int)reason;
    bool crash = reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT || reason == ESP_RST_TASK_WDT ||
                 reason == ESP_RST_WDT || reason == ESP_RST_BROWNOUT;
    if (crash && blackbox_.magic == kBlackboxMagic) {
        size_t size = sizeof(blackbox_.data);
        size_t n = blackbox_.head < size ? blackbox_.head : size;
        uint32_t start = blackbox_.head - n;
        crash_copy_ = (char*)heap_caps_malloc(n + 1, MALLOC_CAP_SPIRAM);
        if (crash_copy_) {
            for (size_t i = 0; i < n; i++) crash_copy_[i] = blackbox_.data[(start + i) % size];
            crash_copy_[n] = 0;
            crash_len_ = n;
        }
    }
    blackbox_.magic = kBlackboxMagic;
    blackbox_.head = 0;
}

static void CrashDump() {
    ESP_LOGW(TAG, "CRASH reset_reason=%d (4 panic, 5 int wdt, 6 task wdt, 7 other wdt, 9 brownout)%s",
             crash_reason_, crash_copy_ ? "" : ": no black box (not a crash, or power cut)");
    if (!crash_copy_) return;
    ESP_LOGW(TAG, "BLACKBOX_BEGIN the last %u bytes logged before the reset", (unsigned)crash_len_);
    std::string line;
    for (size_t i = 0; i < crash_len_; i++) {
        char c = crash_copy_[i];
        if (c == '\n') {
            ESP_LOGW(TAG, "BLACKBOX %s", line.c_str());
            line.clear();
            vTaskDelay(pdMS_TO_TICKS(5));
        } else if (c != '\r' && line.size() < 300) {
            line += c;
        }
    }
    ESP_LOGW(TAG, "BLACKBOX_END");
}

static vprintf_like_t log_prev_ = nullptr;

// Installed at start (dev console builds): every log line also goes to the
// black box and, with "netlog", to the Wi-Fi log queue.
static int DevVprintf(const char* fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    int r = log_prev_ ? log_prev_(fmt, ap) : vprintf(fmt, ap);
    if (!xPortInIsrContext() && netlog_mutex_ && xTaskGetCurrentTaskHandle() != netlog_task_ &&
        xSemaphoreTake(netlog_mutex_, 0) == pdTRUE) {
        int n = vsnprintf(netlog_buf_, sizeof(netlog_buf_), fmt, copy);
        if (n > 0) {
            if (n >= (int)sizeof(netlog_buf_)) n = sizeof(netlog_buf_) - 1;
            BlackboxWrite(netlog_buf_, n);
            if (netlog_sock_ >= 0 && netlog_queue_) xMessageBufferSend(netlog_queue_, netlog_buf_, n, 0);
        }
        xSemaphoreGive(netlog_mutex_);
    }
    va_end(copy);
    return r;
}

static void LogHooksStart() {
    esp_reset_reason_t reason = esp_reset_reason();
    netlog_mutex_ = xSemaphoreCreateMutex();
    ESP_LOGI(TAG, "DEV_BOOT reset_reason=%d", (int)reason);
    BlackboxKeep(reason);
    log_prev_ = esp_log_set_vprintf(DevVprintf);
}

// Console commands also arrive by UDP on the netlog port (from
// tools/dev/epd_capture.py --netlog), so a stuck or sleeping USB link does
// not cut the console off. Prefix "#<n> " (a sequence number) is ignored.
static void Handle(const std::string& line);
static void NetcmdTask(void* arg) {
    int port = (int)(intptr_t)arg;
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me = {};
    me.sin_family = AF_INET;
    me.sin_port = htons(port);
    me.sin_addr.s_addr = htonl(INADDR_ANY);
    if (s < 0 || bind(s, (sockaddr*)&me, sizeof(me)) != 0) {
        ESP_LOGW(TAG, "netlog: no command socket on UDP %d", port);
        if (s >= 0) close(s);
        vTaskDelete(nullptr);
    }
    static char buf[256];
    for (;;) {
        int n = recv(s, buf, sizeof(buf) - 1, 0);
        if (n <= 0) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        buf[n] = 0;
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (!line.empty() && line[0] == '#') {
            size_t sp = line.find(' ');
            line = sp == std::string::npos ? "" : line.substr(sp + 1);
        }
        if (!line.empty()) {
            ESP_LOGI(TAG, "DEV_NETCMD %s", line.c_str());
            Handle(line);
        }
    }
}

static void NetlogCommand(const std::string& args) {
    char ip[40] = {};
    int port = 0;
    if (args == "off") {
        if (netlog_sock_ >= 0) {
            int s = netlog_sock_;
            netlog_sock_ = -1;
            close(s);
        }
        ESP_LOGI(TAG, "DEV_NETLOG off");
        return;
    }
    if (sscanf(args.c_str(), "%39s %d", ip, &port) != 2 || port <= 0 || port > 65535) {
        ESP_LOGW(TAG, "usage: netlog <ip> <port> | netlog off");
        return;
    }
    if (!netlog_queue_) netlog_queue_ = xMessageBufferCreate(8192);
    if (!netlog_task_) xTaskCreate(NetlogTask, "dev_netlog", 3072, nullptr, 1, &netlog_task_);
    netlog_dest_.sin_family = AF_INET;
    netlog_dest_.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &netlog_dest_.sin_addr) != 1) {
        ESP_LOGW(TAG, "netlog: bad address %s", ip);
        return;
    }
    if (netlog_sock_ < 0) {
        int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s < 0) {
            ESP_LOGW(TAG, "netlog: no socket");
            return;
        }
        netlog_sock_ = s;
    }
    static bool netcmd_started = false;
    if (!netcmd_started) {
        netcmd_started = true;
        xTaskCreate(NetcmdTask, "dev_netcmd", 4096, (void*)(intptr_t)port, 1, nullptr);
    }
    ESP_LOGI(TAG, "DEV_NETLOG to %s:%d (commands accepted on UDP %d)", ip, port, port);
}

// Sleeps until a console command needs it, so it does not wake the chip
// (and skew power measurements) when no experiment runs.
static TaskHandle_t experiment_task_ = nullptr;
static void PokeExperimentTask() {
    if (experiment_task_) xTaskNotifyGive(experiment_task_);
}

// "later <seconds> <command>": runs a console command on the board after a
// delay, e.g. a button press while USB and Wi-Fi are off (doze, light sleep).
static void Handle(const std::string& line);
static std::string later_cmd_;
static std::atomic<int64_t> later_at_us_{0};

static void ExperimentTask(void*) {
    for (;;) {
        ApplyPriorityOverride();
        int64_t at = later_at_us_.load();
        if (at && esp_timer_get_time() >= at) {
            later_at_us_ = 0;
            ESP_LOGI(TAG, "DEV_LATER running: %s", later_cmd_.c_str());
            Handle(later_cmd_);
        }
        int64_t until = wake_override_until_us_.load();
        if (until && esp_timer_get_time() >= until) {
            wake_override_until_us_ = 0;
            wake_override_ = -1;
            ESP_LOGI(TAG, "DEV_WAKE override ended, back to the setting");
            if (on_wake_override_changed) on_wake_override_changed();
        }
        bool busy = prio_value_ >= 0 || wake_override_until_us_.load() || later_at_us_.load();
        ulTaskNotifyTake(pdTRUE, busy ? pdMS_TO_TICKS(500) : portMAX_DELAY);
    }
}
#endif

#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE
// ---------------------------------------------------------------- audio trace
//
// A "cut" is a moment the speaker had nothing left to play: the audio written
// so far ran out (now > play_end) before the next frame was written, while
// speech was still going (the previous frame ended less than 1 s ago).
// The I2S DMA buffer hides very short delays, so small cuts may be inaudible;
// CONFIG_CACCAGOTCHI_DEV_AUDIO_CUT_MS sets the reporting threshold.

struct CutEvent {
    int64_t t_us;
    int32_t gap_ms;
    int32_t recent_pkt_gap_ms;  // longest gap between packets in the last second
    int32_t srv_ts_delta;       // server timestamp step across that gap
    int32_t epd_busy_ms;        // e-paper refresh time overlapping the cut
    int32_t last_in_gap_ms;     // time between the last two network packets
    int32_t since_in_ms;        // time since the last network packet
    int32_t decode_queue;
    int32_t playback_queue;
    int32_t decode_us_max;  // slowest decode in the last period
};

static constexpr int kRing = 16;
static CutEvent ring_[kRing];
static std::atomic<uint32_t> ring_head_{0};
static uint32_t ring_tail_ = 0;  // reporter only

// Per-period counters (reset by the reporter)
static std::atomic<uint32_t> pkts_in_{0}, pkts_dropped_{0}, frames_out_{0}, cuts_{0};
static std::atomic<int32_t> in_gap_max_ms_{0}, decode_us_max_{0}, out_us_max_{0};
static std::atomic<int32_t> decq_min_{1 << 30}, decq_max_{0}, cut_ms_total_{0};
static std::atomic<int64_t> last_activity_us_{0};

// Output task state (only touched by the audio output task)
static int64_t play_end_us_ = 0;  // when the audio written so far runs out
static int64_t out_start_us_ = 0;
// Packet arrival (only touched by the network receive path)
static std::atomic<int64_t> last_in_us_{0};
static std::atomic<int32_t> last_in_gap_ms_{0};
// Totals for the whole conversation (reset when speech starts after a pause)
static std::atomic<uint32_t> total_cuts_{0}, total_cut_ms_{0}, total_frames_{0};
// Recent packet gaps (receive path writes, output task reads; races only blur a stat)
static constexpr int kGaps = 16;
static int64_t gap_at_us_[kGaps];
static int32_t gap_ms_[kGaps];
static int32_t gap_ts_delta_[kGaps];
static uint32_t last_ts_ = 0;
static std::atomic<uint32_t> ts_logged_{0};
static std::atomic<uint32_t> gap_head_{0};

static int32_t EpdBusyOverlapMs(int64_t from, int64_t to) {
    int64_t s = epd_busy_since_us_.load();
    int64_t a = s ? s : epd_last_start_us_.load();
    int64_t b = s ? to : epd_last_end_us_.load();
    if (a == 0)
        return 0;
    int64_t lo = a > from ? a : from, hi = b < to ? b : to;
    return hi > lo ? (int32_t)((hi - lo) / 1000) : 0;
}

static int32_t RecentPacketGapMs(int64_t now, int32_t* ts_delta) {
    int32_t m = 0;
    *ts_delta = -1;
    uint32_t h = gap_head_.load();
    for (int i = 0; i < kGaps && i < (int)h; i++) {
        int k = (h - 1 - i) % kGaps;
        if (now - gap_at_us_[k] > 1000000)
            break;
        if (gap_ms_[k] > m) {
            m = gap_ms_[k];
            *ts_delta = gap_ts_delta_[k];
        }
    }
    return m;
}

static void AtomicMax(std::atomic<int32_t>& a, int32_t v) {
    int32_t cur = a.load(std::memory_order_relaxed);
    while (v > cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
static void AtomicMin(std::atomic<int32_t>& a, int32_t v) {
    int32_t cur = a.load(std::memory_order_relaxed);
    while (v < cur && !a.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}

// Arrival time of every voice packet of the current answer (ms since its first
// packet), printed once the answer is over: tools/dev/jitter_sim.py replays
// them to compare buffering strategies on real traffic.
static constexpr int kArrivals = 1500;
static std::atomic<int32_t> start_delay_ms_{-1};
static uint32_t arrivals_ms_[kArrivals];
static std::atomic<int> arrivals_n_{0};
static int64_t arrivals_t0_us_ = 0;
static std::atomic<bool> arrivals_pending_{false};

void AudioPacketIn(bool accepted, size_t decode_queue_size, uint32_t server_timestamp) {
    int64_t now = esp_timer_get_time();
    {
        int64_t prev_in = last_in_us_.load();
        if (prev_in == 0 || now - prev_in > 1500000) {  // a new answer
            arrivals_n_ = 0;
            arrivals_t0_us_ = now;
        }
        int n = arrivals_n_.load();
        if (n < kArrivals) {
            arrivals_ms_[n] = (uint32_t)((now - arrivals_t0_us_) / 1000);
            arrivals_n_ = n + 1;
        }
        arrivals_pending_ = true;
    }
    int32_t ts_delta = (int32_t)(server_timestamp - last_ts_);
    last_ts_ = server_timestamp;
    if (ts_logged_ < 8) {  // a few raw values, to learn the timestamp's unit
        ts_logged_++;
        ESP_LOGI(TAG, "AUDIO_TS ts=%lu delta=%ld", (unsigned long)server_timestamp, (long)ts_delta);
    }
    int64_t prev = last_in_us_.exchange(now);
    if (prev) {
        int32_t gap = (int32_t)((now - prev) / 1000);
        last_in_gap_ms_ = gap;
        if (gap < 2000) {  // not across conversations
            AtomicMax(in_gap_max_ms_, gap);
            uint32_t h = gap_head_.load();
            gap_at_us_[h % kGaps] = now;
            gap_ms_[h % kGaps] = gap;
            gap_ts_delta_[h % kGaps] = ts_delta;
            gap_head_ = h + 1;
        }
    }
    pkts_in_++;
    if (!accepted)
        pkts_dropped_++;
    AtomicMin(decq_min_, (int32_t)decode_queue_size);
    AtomicMax(decq_max_, (int32_t)decode_queue_size);
    last_activity_us_ = now;
}

void AudioDecoded(int64_t decode_us) { AtomicMax(decode_us_max_, (int32_t)decode_us); }

void AudioOutputStart(size_t samples, int sample_rate, size_t decode_queue_size,
                      size_t playback_queue_size) {
    int64_t now = esp_timer_get_time();
    out_start_us_ = now;
    int64_t frame_us = sample_rate > 0 ? (int64_t)samples * 1000000 / sample_rate : 60000;
    // Within 1 s of the previous frame's end we are mid-utterance; after 5 s of
    // silence a new conversation starts its own totals.
    bool speaking = play_end_us_ != 0 && now - play_end_us_ < 1000000;
    if (!speaking && arrivals_t0_us_ && now - arrivals_t0_us_ < 5000000) {
        // First frame of an answer: how long after its first packet it played
        start_delay_ms_ = (int32_t)((now - arrivals_t0_us_) / 1000);
    }
    if (play_end_us_ == 0 || now - play_end_us_ >= 5000000) {
        total_cuts_ = 0;
        total_cut_ms_ = 0;
        total_frames_ = 0;
    }
    if (speaking && now > play_end_us_) {
        int32_t gap_ms = (int32_t)((now - play_end_us_) / 1000);
        if (gap_ms >= CONFIG_CACCAGOTCHI_DEV_AUDIO_CUT_MS) {
            cuts_++;
            total_cuts_++;
            cut_ms_total_ += gap_ms;
            total_cut_ms_ += gap_ms;
            uint32_t h = ring_head_.load();
            CutEvent& e = ring_[h % kRing];
            e.t_us = now;
            e.gap_ms = gap_ms;
            e.last_in_gap_ms = last_in_gap_ms_.load();
            int64_t li = last_in_us_.load();
            e.since_in_ms = li ? (int32_t)((now - li) / 1000) : -1;
            e.decode_queue = (int32_t)decode_queue_size;
            e.playback_queue = (int32_t)playback_queue_size;
            e.decode_us_max = decode_us_max_.load();
            e.recent_pkt_gap_ms = RecentPacketGapMs(now, &e.srv_ts_delta);
            e.epd_busy_ms = EpdBusyOverlapMs(play_end_us_, now);
            ring_head_ = h + 1;
        }
    }
    play_end_us_ = (now > play_end_us_ ? now : play_end_us_) + frame_us;
    frames_out_++;
    total_frames_++;
    last_activity_us_ = now;
}

void AudioOutputEnd() { AtomicMax(out_us_max_, (int32_t)(esp_timer_get_time() - out_start_us_)); }

static const char* Guess(const CutEvent& e) {
    // Packets stopped coming for longer than the cut: they arrived late. That
    // is either the network or the receive task not running (see epd_busy).
    bool late = e.recent_pkt_gap_ms >= e.gap_ms || e.since_in_ms >= e.gap_ms;
    bool epd = e.epd_busy_ms >= e.gap_ms / 2;
    if (late && epd)
        return "packets late while e-paper refresh (receive task starved?)";
    if (late)
        return "packets late (network)";
    if (e.playback_queue > 0)
        return epd ? "output task starved during e-paper refresh"
                   : "output task starved (decoded audio waiting)";
    return epd ? "decoder starved during e-paper refresh" : "decoder starved (CPU busy?)";
}

static void ReportTask(void*) {
    int64_t last_print = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        // Cuts: print each one as soon as possible
        while (ring_tail_ != ring_head_.load()) {
            const CutEvent& e = ring_[ring_tail_ % kRing];
            ESP_LOGW(TAG,
                     "AUDIO_CUT t_ms=%lld gap_ms=%ld decq=%ld playq=%ld since_pkt_ms=%ld "
                     "recent_pkt_gap_ms=%ld srv_ts_delta=%ld epd_busy_ms=%ld decode_us_max=%ld "
                     "rssi=%d wifi_ps=%s "
                     "cpu_mhz=%d -> %s",
                     e.t_us / 1000, (long)e.gap_ms, (long)e.decode_queue, (long)e.playback_queue,
                     (long)e.since_in_ms, (long)e.recent_pkt_gap_ms, (long)e.srv_ts_delta,
                     (long)e.epd_busy_ms, (long)e.decode_us_max, WifiRssi(), WifiPs(), CpuMhz(),
                     Guess(e));
            ring_tail_++;
        }
        int64_t now = esp_timer_get_time();
        // Answer over (no packet for 1.5 s): print its packet arrival times
        if (arrivals_pending_.load() && now - last_in_us_.load() > 1500000) {
            arrivals_pending_ = false;
            int n = arrivals_n_.load();
            ESP_LOGI(TAG, "AUDIO_ANSWER packets=%d first_word_after_ms=%ld", n,
                     (long)start_delay_ms_.exchange(-1));
            ESP_LOGI(TAG, "AUDIO_ARRIVALS_BEGIN n=%d", n);
            char line[400];
            int len = 0;
            for (int i = 0; i < n; i++) {
                len += snprintf(line + len, sizeof(line) - len, "%lu,",
                                (unsigned long)arrivals_ms_[i]);
                if (len > (int)sizeof(line) - 16 || i == n - 1) {
                    ESP_LOGI(TAG, "AUDIO_ARRIVALS %s", line);
                    len = 0;
                }
            }
            ESP_LOGI(TAG, "AUDIO_ARRIVALS_END");
        }
        bool active = now - last_activity_us_.load() < 1500000;
        if (!active || now - last_print < CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE_PERIOD_MS * 1000) {
            continue;
        }
        last_print = now;
        int32_t dmin = decq_min_.exchange(1 << 30);
        ESP_LOGI(TAG,
                 "AUDIO_STAT pkts=%lu dropped=%lu max_pkt_gap_ms=%ld decq=%ld..%ld frames=%lu "
                 "decode_us_max=%ld out_us_max=%ld cuts=%lu cut_ms=%ld rssi=%d wifi_ps=%s "
                 "cpu_mhz=%d heap_int=%u "
                 "| conv: frames=%lu cuts=%lu cut_ms=%lu",
                 (unsigned long)pkts_in_.exchange(0), (unsigned long)pkts_dropped_.exchange(0),
                 (long)in_gap_max_ms_.exchange(0), (long)(dmin == (1 << 30) ? 0 : dmin),
                 (long)decq_max_.exchange(0), (unsigned long)frames_out_.exchange(0),
                 (long)decode_us_max_.exchange(0), (long)out_us_max_.exchange(0),
                 (unsigned long)cuts_.exchange(0), (long)cut_ms_total_.exchange(0), WifiRssi(),
                 WifiPs(), CpuMhz(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned long)total_frames_.load(), (unsigned long)total_cuts_.load(),
                 (unsigned long)total_cut_ms_.load());
    }
}
#endif  // CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE

#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
// ---------------------------------------------------------------- console
// Lines typed on the USB serial port (tools/dev/epd_capture.py forwards them):
//   say <text>   start a conversation as if the owner had said <text>
//   state        print the device state, Wi-Fi signal and free memory
//   prio <task> <n>   keep task <task> at priority <n> (experiment; "prio off")
//   tasks        list tasks with their priority
//   wake on|off|doze|auto [s]  override the wake word setting in RAM (doze = as
//                         the "auto" setting, auto = follow the setting),
//                for s seconds if given
//   power        print the POWER lines kept in RAM (USB drops in light sleep)
//   usbpower on|off|auto  count the board as on USB power or on battery (RAM
//                only; auto = detect). The computer itself counts as USB power.
//   update       run the periodic update check now
//   battest arm|status|dump|end|stop|clear   battery test (tools/battery/README.md)
//   aecloud [both|cap|duck|off] [<dB>|auto]  AEC builds: cap the volume or lower the mic
//                gain while the speaker plays (RAM only); no argument prints it
static void Handle(const std::string& line) {
    auto& app = Application::GetInstance();
    if (line.rfind("say ", 0) == 0 && line.size() > 4) {
        std::string text = line.substr(4);
        for (auto& c : text) {
            if (c == '"' || c == '\\' || (unsigned char)c < 0x20)
                c = '\'';  // goes into JSON
        }
        ESP_LOGI(TAG, "DEV_SAY \"%s\"", text.c_str());
        app.TextInvoke(text);
    } else if (line == "state") {
        ESP_LOGI(TAG, "DEV_STATE state=%d rssi=%d heap_int=%u heap_psram=%u",
                 (int)app.GetDeviceState(), WifiRssi(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    } else if (line.rfind("wake ", 0) == 0) {
        // wake on|off|auto [seconds]: with seconds, back to "auto" afterwards
        // (wake word off lets the chip light-sleep, which drops USB: a timed
        // override brings the board back without touching it)
        char mode[8] = {};
        int secs = 0;
        sscanf(line.c_str() + 5, "%7s %d", mode, &secs);
        // "doze": behave as the "auto" listening setting (doze when idle)
        int v = strcmp(mode, "on") == 0 ? 1 : strcmp(mode, "off") == 0 ? 0 : strcmp(mode, "doze") == 0 ? 2 : -1;
        wake_override_ = v;
        wake_override_until_us_ = secs > 0 ? esp_timer_get_time() + secs * 1000000LL : 0;
        ESP_LOGI(TAG, "DEV_WAKE override=%d for %d s (RAM only, not saved)", v, secs);
        if (on_wake_override_changed) on_wake_override_changed();
        PokeExperimentTask();
    } else if (line.rfind("usbpower ", 0) == 0) {
        const char* mode = line.c_str() + 9;
        int v = strcmp(mode, "on") == 0 ? 1 : strcmp(mode, "off") == 0 ? 0 : -1;
        usb_power_override_ = v;
        ESP_LOGI(TAG, "DEV_USBPOWER override=%d (RAM only, not saved)", v);
        if (on_usb_power_override_changed) on_usb_power_override_changed();
    } else if (line == "update") {
        ESP_LOGI(TAG, "DEV_UPDATE %s", on_update_now ? "checking now" : "no periodic check in this build");
        if (on_update_now) on_update_now();
    } else if (line == "pmlocks") {
#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
        // Which power locks keep the CPU fast / awake, with their held time
        char* buf = nullptr;
        size_t len = 0;
        FILE* f = open_memstream(&buf, &len);
        if (f) {
            esp_pm_dump_locks(f);
            fclose(f);
            for (char* l = strtok(buf, "\n"); l; l = strtok(nullptr, "\n")) {
                ESP_LOGI(TAG, "PMLOCK %s", l);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            free(buf);
        }
#endif
#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
    } else if (line.rfind("rec ", 0) == 0) {
        // rec <seconds> [test]: record the microphone; "test" also plays the
        // same sounds every time (popup, spoken digits, success), so runs
        // with different builds can be compared sample for sample.
        int secs = 0;
        char what[16] = {};
        sscanf(line.c_str() + 4, "%d %15s", &secs, what);
        if (secs < 1) secs = 1;
        if (secs > 8) secs = 8;
        if (rec_mic_.state.load() != 0 || rec_out_.state.load() != 0) {
            ESP_LOGW(TAG, "DEV_REC busy: the previous recording is still printing");
            return;
        }
        mic_arm_s_ = secs;
        ESP_LOGI(TAG, "DEV_REC mic %d s%s", secs, what[0] ? " + test sounds" : "");
        if (strcmp(what, "test") == 0) {
            auto& audio = Application::GetInstance().GetAudioService();
            vTaskDelay(pdMS_TO_TICKS(300));
            audio.PlaySound(Lang::Sounds::OGG_POPUP);
            for (auto d : {Lang::Sounds::OGG_1, Lang::Sounds::OGG_2, Lang::Sounds::OGG_3, Lang::Sounds::OGG_4,
                           Lang::Sounds::OGG_5, Lang::Sounds::OGG_6, Lang::Sounds::OGG_7})
                audio.PlaySound(d);
            audio.PlaySound(Lang::Sounds::OGG_SUCCESS);
        }
#endif
    } else if (line.rfind("aecloud", 0) == 0) {
        // aecloud [both|cap|duck|off] [duck dB|auto]: how loud playback is kept
        // from clipping the mic with the AEC (A/B tests, RAM only)
        char mode[8] = {}, db[8] = {};
        sscanf(line.c_str() + 7, "%7s %7s", mode, db);
        if (strcmp(mode, "both") == 0) Es8311AudioCodec::SetAecLoudMode(Es8311AudioCodec::kAecLoudBoth);
        else if (strcmp(mode, "cap") == 0) Es8311AudioCodec::SetAecLoudMode(Es8311AudioCodec::kAecLoudCap);
        else if (strcmp(mode, "duck") == 0) Es8311AudioCodec::SetAecLoudMode(Es8311AudioCodec::kAecLoudDuck);
        else if (strcmp(mode, "off") == 0) Es8311AudioCodec::SetAecLoudMode(Es8311AudioCodec::kAecLoudOff);
        else if (mode[0]) ESP_LOGW(TAG, "usage: aecloud [both|cap|duck|off] [<duck dB>|auto]");
        if (db[0]) Es8311AudioCodec::SetDuckOverride(strcmp(db, "auto") == 0 ? -1 : atoi(db));
        auto* codec = Board::GetInstance().GetAudioCodec();
        codec->SetOutputVolume(codec->output_volume());  // applies a cap now
        static const char* names[] = {"off", "cap", "duck", "both"};
        ESP_LOGI(TAG, "DEV_AECLOUD mode=%s volume=%d max=%d duck_db=%d", names[Es8311AudioCodec::AecLoudMode() & 3],
                 codec->output_volume(), Es8311AudioCodec::MaxVolume(),
                 Es8311AudioCodec::DuckDb(codec->output_volume()));
    } else if (line == "crash") {
        CrashDump();
    } else if (line.rfind("later ", 0) == 0) {
        int secs = 0, used = 0;
        if (sscanf(line.c_str() + 6, "%d %n", &secs, &used) == 1 && secs > 0 && used > 0) {
            later_cmd_ = line.substr(6 + used);
            later_at_us_ = esp_timer_get_time() + secs * 1000000LL;
            ESP_LOGI(TAG, "DEV_LATER in %d s: %s", secs, later_cmd_.c_str());
            PokeExperimentTask();
        } else {
            ESP_LOGW(TAG, "usage: later <seconds> <command>");
        }
    } else if (line == "button boot" || line == "button pwr") {
        ESP_LOGI(TAG, "DEV_BUTTON %s click", line.c_str() + 7);
        // Run it from the esp_timer task, like the real buttons' callbacks,
        // not from the console task that got the command (small stacks).
        static esp_timer_handle_t press = nullptr;
        static int which = 1;
        which = line == "button boot" ? 0 : 1;
        if (!press) {
            esp_timer_create_args_t args = {};
            args.callback = [](void*) {
                if (on_button) on_button(which);
            };
            args.name = "dev_button";
            esp_timer_create(&args, &press);
        }
        esp_timer_stop(press);
        esp_timer_start_once(press, 1000);
#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
    } else if (line == "battest" || line.rfind("battest ", 0) == 0) {
        BatteryTestCommand(line.size() > 8 ? line.substr(8) : "");
#endif
    } else if (line.rfind("netlog", 0) == 0) {
        NetlogCommand(line.size() > 7 ? line.substr(7) : "");
    } else if (line == "timers") {
        // esp_timer callbacks: how often each fired (counts need
        // CONFIG_ESP_TIMER_PROFILING, as in sdkconfig.power)
        char* buf = nullptr;
        size_t len = 0;
        FILE* f = open_memstream(&buf, &len);
        if (f) {
            esp_timer_dump(f);
            fclose(f);
            for (char* l = strtok(buf, "\n"); l; l = strtok(nullptr, "\n")) {
                ESP_LOGI(TAG, "TIMER %s", l);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            free(buf);
        }
    } else if (line == "power") {
#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
        DumpPowerLines();
#else
        ESP_LOGW(TAG, "power trace not built in (CONFIG_CACCAGOTCHI_DEV_POWER_TRACE)");
#endif
    } else if (line == "prio off") {
        prio_value_ = -1;
        ESP_LOGI(TAG, "DEV_PRIO override off (takes effect when the task is recreated)");
    } else if (line.rfind("prio ", 0) == 0) {
        char name[configMAX_TASK_NAME_LEN] = {};
        int value = -1;
        if (sscanf(line.c_str() + 5, "%15s %d", name, &value) == 2 && value >= 1 &&
            value < configMAX_PRIORITIES) {
            strlcpy(prio_task_, name, sizeof(prio_task_));
            prio_value_ = value;
            PokeExperimentTask();
            ESP_LOGI(TAG, "DEV_PRIO keep %s at %d", prio_task_, prio_value_);
            ApplyPriorityOverride();
        } else {
            ESP_LOGW(TAG, "usage: prio <task> <1..%d> | prio off", configMAX_PRIORITIES - 1);
        }
    } else if (line == "tasks") {
        // Each task's share of CPU time over 5 s (both cores: 200% = both
        // fully busy), its priority and free stack.
        UBaseType_t cap = uxTaskGetNumberOfTasks() + 8;
        auto* a = (TaskStatus_t*)malloc(sizeof(TaskStatus_t) * cap);
        auto* b = (TaskStatus_t*)malloc(sizeof(TaskStatus_t) * cap);
        if (a && b) {
            configRUN_TIME_COUNTER_TYPE ta = 0, tb = 0;
            UBaseType_t na = uxTaskGetSystemState(a, cap, &ta);
            vTaskDelay(pdMS_TO_TICKS(5000));
            UBaseType_t nb = uxTaskGetSystemState(b, cap, &tb);
            uint64_t span = (uint64_t)(tb - ta);
            for (UBaseType_t i = 0; i < nb; i++) {
                configRUN_TIME_COUNTER_TYPE before = 0;
                for (UBaseType_t j = 0; j < na; j++)
                    if (a[j].xHandle == b[i].xHandle) before = a[j].ulRunTimeCounter;
                uint64_t used = (uint64_t)(b[i].ulRunTimeCounter - before);
                ESP_LOGI(TAG, "DEV_TASK %-16s cpu_pm=%4lu prio=%u stack_free=%lu", b[i].pcTaskName,
                         (unsigned long)(span ? used * 1000 / span : 0), (unsigned)b[i].uxCurrentPriority,
                         (unsigned long)b[i].usStackHighWaterMark);
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        free(a);
        free(b);
    } else if (!line.empty()) {
        ESP_LOGW(TAG, "unknown command \"%s\" (say <text> | state | tasks | prio <task> <n>)",
                 line.c_str());
    }
}

static void ConsoleTask(void*) {
    if (!usb_serial_jtag_is_driver_installed()) {
        usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
        if (usb_serial_jtag_driver_install(&cfg) != ESP_OK) {
            ESP_LOGE(TAG, "console: USB serial driver install failed");
            vTaskDelete(nullptr);
        }
    }
    ESP_LOGI(TAG, "DEV_CONSOLE ready: say <text> | state");
    std::string line;
    uint8_t buf[64];
    for (;;) {
        int n = usb_serial_jtag_read_bytes(buf, sizeof(buf), portMAX_DELAY);
        for (int i = 0; i < n; i++) {
            char c = (char)buf[i];
            if (c == '\n' || c == '\r') {
                Handle(line);
                line.clear();
            } else if (line.size() < 200) {
                line += c;
            }
        }
    }
}
#endif  // CONFIG_CACCAGOTCHI_DEV_CONSOLE

#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
// ---------------------------------------------------------------- power trace
// Every period: share of time in each power-management mode (light sleep,
// 80 MHz, 240 MHz; from ESP-IDF's PM profiling) and what was switched on.
// tools/dev/power_model.py turns these lines into an estimated current.
static const char* kModes[] = {"SLEEP", "APB_MIN", "APB_MAX", "CPU_MAX"};

static bool ReadPmStats(int64_t us[4], int mhz[4], uint32_t* sleeps, uint32_t* rejects) {
    char* buf = nullptr;
    size_t len = 0;
    FILE* f = open_memstream(&buf, &len);
    if (!f) return false;
    esp_pm_dump_locks(f);
    fclose(f);
    // Modes missing from the dump (light sleep disabled) keep the values passed
    // in, so their delta is 0 rather than negative.
    char* line = strtok(buf, "\n");
    while (line) {
        for (int i = 0; i < 4; i++) {
            size_t n = strlen(kModes[i]);
            if (strncmp(line, kModes[i], n) == 0 && line[n] == ' ') {
                long long t = 0;
                int m = 0;
                // "%-3uM": "80 M" or "240M"
                if (sscanf(line + n, " %d M %lld", &m, &t) == 2) {
                    us[i] = t;
                    mhz[i] = m;
                }
            }
        }
        unsigned long a = 0, b = 0;
        if (sscanf(line, "light_sleep_counts:%lu light_sleep_reject_counts:%lu", &a, &b) == 2) {
            *sleeps = a;
            *rejects = b;
        }
        line = strtok(nullptr, "\n");
    }
    free(buf);
    return true;
}

static constexpr int kPowerLines = 48;  // 8 min at 10 s
static char power_lines_[kPowerLines][340];
static std::atomic<uint32_t> power_head_{0};

void DumpPowerLines() {
    uint32_t h = power_head_.load();
    uint32_t n = h < kPowerLines ? h : kPowerLines;
    ESP_LOGI(TAG, "POWER_DUMP_BEGIN n=%lu", (unsigned long)n);
    for (uint32_t i = h - n; i < h; i++) {
        ESP_LOGI(TAG, "POWER_KEPT %s", power_lines_[i % kPowerLines]);
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGI(TAG, "POWER_DUMP_END");
}

// What ended each light sleep (needs CONFIG_PM_LIGHT_SLEEP_CALLBACKS). A timer
// wake is split by who asked for it: an esp_timer callback, or a FreeRTOS task
// whose delay / timeout ran out (the sleep length is the nearer of the two).
enum Wake { kWakeEspTimer, kWakeTask, kWakeWifi, kWakeGpio, kWakeOther, kWakeKinds };
static const char* kWakeNames[kWakeKinds] = {"esptimer", "task", "wifi", "gpio", "other"};
static std::atomic<uint32_t> wakes_[kWakeKinds];
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
static bool planned_by_esp_timer_;

static esp_err_t IRAM_ATTR SleepEnter(int64_t sleep_time_us, void*) {
    int64_t to_timer = esp_timer_get_next_alarm_for_wake_up() - esp_timer_get_time();
    planned_by_esp_timer_ = to_timer <= sleep_time_us + 1000;
    return ESP_OK;
}

static esp_err_t IRAM_ATTR SleepExit(int64_t slept_us, void*) {
    if (slept_us <= 0) return ESP_OK;  // sleep skipped or rejected
    uint32_t causes = esp_sleep_get_wakeup_causes();
    Wake w = kWakeOther;
    if (causes & BIT(ESP_SLEEP_WAKEUP_WIFI)) w = kWakeWifi;
    else if (causes & BIT(ESP_SLEEP_WAKEUP_GPIO)) w = kWakeGpio;
    else if (causes & BIT(ESP_SLEEP_WAKEUP_TIMER)) w = planned_by_esp_timer_ ? kWakeEspTimer : kWakeTask;
    wakes_[w].fetch_add(1, std::memory_order_relaxed);
    return ESP_OK;
}
#endif

static void PowerTask(void*) {
#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    esp_pm_sleep_cbs_register_config_t cbs = {};
    cbs.enter_cb = SleepEnter;
    cbs.exit_cb = SleepExit;
    if (esp_pm_light_sleep_register_cbs(&cbs) != ESP_OK) ESP_LOGW(TAG, "light sleep callbacks not registered");
#endif
    uint32_t prev_wakes[kWakeKinds] = {};
    int64_t prev[4] = {}, cur[4];
    int mhz[4] = {};
    uint32_t prev_sleeps = 0, prev_rejects = 0, sleeps, rejects;
    uint32_t prev_epd = 0;
    int64_t prev_epd_us = 0, prev_t = esp_timer_get_time();
    ReadPmStats(prev, mhz, &prev_sleeps, &prev_rejects);
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_CACCAGOTCHI_DEV_POWER_TRACE_PERIOD_S * 1000));
        for (int i = 0; i < 4; i++) cur[i] = prev[i];
        sleeps = prev_sleeps;
        rejects = prev_rejects;
        if (!ReadPmStats(cur, mhz, &sleeps, &rejects)) continue;
        int64_t now = esp_timer_get_time();
        int64_t span = now - prev_t;
        int64_t d[4];
        for (int i = 0; i < 4; i++) {
            d[i] = cur[i] - prev[i];
            prev[i] = cur[i];
        }
        uint32_t epd = epd_refreshes_.load();
        int64_t epd_us = epd_busy_total_us_.load();
        auto& app = Application::GetInstance();
        auto* codec = Board::GetInstance().GetAudioCodec();
        const char* state = app.GetDeviceState() == kDeviceStateIdle        ? "idle"
                            : app.GetDeviceState() == kDeviceStateSpeaking ? "speaking"
                            : app.GetDeviceState() == kDeviceStateListening ? "listening"
                                                                            : "other";
        auto pct = [&](int i) { return span > 0 ? (int)(d[i] * 1000 / span) : 0; };  // per mille
        char* l = power_lines_[power_head_.load() % kPowerLines];
        snprintf(l, sizeof(power_lines_[0]),
                 "span_ms=%lld sleep_pm=%d apb_min_pm=%d apb_max_pm=%d cpu_max_pm=%d "
                 "min_mhz=%d max_mhz=%d sleeps=%lu rejects=%lu state=%s wake_word=%d mic=%d "
                 "spk=%d amp=%d wifi_ps=%s rssi=%d epd_n=%lu epd_busy_ms=%lld",
                 span / 1000, pct(0), pct(1), pct(2), pct(3), mhz[1], mhz[3],
                 (unsigned long)(sleeps - prev_sleeps), (unsigned long)(rejects - prev_rejects), state,
                 app.GetAudioService().IsWakeWordRunning() ? 1 : 0,
                 codec && codec->input_enabled() ? 1 : 0, codec && codec->output_enabled() ? 1 : 0,
                 codec && codec->output_enabled() && !codec->output_idle() ? 1 : 0,
                 WifiPs(), WifiRssi(), (unsigned long)(epd - prev_epd), (epd_us - prev_epd_us) / 1000);
        size_t used = strlen(l);
        for (int i = 0; i < kWakeKinds; i++) {
            uint32_t w = wakes_[i].load();
            used += snprintf(l + used, sizeof(power_lines_[0]) - used, " wk_%s=%lu", kWakeNames[i],
                             (unsigned long)(w - prev_wakes[i]));
            prev_wakes[i] = w;
            if (used >= sizeof(power_lines_[0])) break;
        }
        power_head_++;
        ESP_LOGI(TAG, "POWER %s", l);
        prev_sleeps = sleeps;
        prev_rejects = rejects;
        prev_epd = epd;
        prev_epd_us = epd_us;
        prev_t = now;
    }
}
#endif  // CONFIG_CACCAGOTCHI_DEV_POWER_TRACE

#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
// ---------------------------------------------------------------- PCM dump
// Two recorders, kept in PSRAM and printed by a priority-1 task (PCM_BEGIN,
// PCM lines of 128 samples, short enough for netlog, PCM_END):
//  - "out": the first 2 s sent to the speaker after at least 1 s of silence;
//  - "mic": what the microphone heard, for the seconds asked by "rec".
// tools/dev/epd_capture.py saves each as a WAV file.
static int64_t pcm_last_us_ = 0;
static uint32_t pcm_id_ = 0;
static TaskHandle_t pcm_task_ = nullptr;

static void RecStart(Rec& r, int rate, int channels, size_t samples) {
    r.len = 0;
    r.rate = rate;
    r.channels = channels > 0 ? channels : 1;
    r.want = samples < r.cap ? samples : r.cap;
    r.start_us = esp_timer_get_time();
}

static void RecAdd(Rec& r, const int16_t* samples, size_t count) {
    if (r.want == 0 || r.len >= r.want) return;
    size_t n = count < r.want - r.len ? count : r.want - r.len;
    memcpy(r.buf + r.len, samples, n * sizeof(int16_t));
    r.len += n;
    if (r.len >= r.want) {
        r.state = 1;
        xTaskNotifyGive(pcm_task_);
    }
}

void PcmOut(const int16_t* samples, size_t count, int sample_rate, int channels) {
    int64_t now = esp_timer_get_time();
    bool new_start = now - pcm_last_us_ > 1000000;
    pcm_last_us_ = now;
    if (!rec_out_.buf || rec_out_.state.load() != 0) return;
    if (new_start) RecStart(rec_out_, sample_rate, channels, (size_t)sample_rate * channels * 2);
    RecAdd(rec_out_, samples, count);
}


void PcmIn(const int16_t* samples, size_t count, int sample_rate, int channels) {
    if (!rec_mic_.buf || rec_mic_.state.load() != 0) return;
    int secs = mic_arm_s_.exchange(0);
    if (secs > 0) RecStart(rec_mic_, sample_rate, channels, (size_t)sample_rate * channels * secs);
    RecAdd(rec_mic_, samples, count);
}

static void PrintRec(Rec& r) {
    static char line[400];
    uint32_t id = ++pcm_id_;
    ESP_LOGI(TAG, "PCM_BEGIN id=%lu t_ms=%lld rate=%d channels=%d samples=%u kind=%s", (unsigned long)id,
             r.start_us / 1000, r.rate, r.channels, (unsigned)r.len, r.kind);
    for (size_t i = 0; i < r.len; i += 128) {
        size_t n = r.len - i < 128 ? r.len - i : 128;
        size_t out = 0;
        mbedtls_base64_encode((unsigned char*)line, sizeof(line), &out, (const unsigned char*)(r.buf + i),
                              n * sizeof(int16_t));
        line[out] = 0;
        ESP_LOGI(TAG, "PCM id=%lu i=%u b64=%s", (unsigned long)id, (unsigned)i, line);
        vTaskDelay(pdMS_TO_TICKS(3));
    }
    ESP_LOGI(TAG, "PCM_END id=%lu", (unsigned long)id);
    r.want = 0;
    r.state = 0;
}

static void PcmTask(void*) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (Rec* r : {&rec_out_, &rec_mic_}) {
            int expected = 1;
            if (r->state.compare_exchange_strong(expected, 2)) PrintRec(*r);
        }
    }
}

static void PcmAlloc(Rec& r, size_t samples) {
    r.buf = (int16_t*)heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    r.cap = r.buf ? samples : 0;
}
#endif  // CONFIG_CACCAGOTCHI_DEV_PCM_DUMP

void Start() {
#if CONFIG_CACCAGOTCHI_DEV_PCM_DUMP
    PcmAlloc(rec_out_, 2 * 24000 * 2);  // 2 s, 24 kHz, up to stereo
    PcmAlloc(rec_mic_, 8 * 24000 * 2);  // 8 s
    xTaskCreate(PcmTask, "dev_pcm", 3072, nullptr, 1, &pcm_task_);
#endif
#if CONFIG_CACCAGOTCHI_DEV_POWER_TRACE
    xTaskCreate(PowerTask, "dev_power", 4096, nullptr, 1, nullptr);
#endif
#if CONFIG_CACCAGOTCHI_DEV_AUDIO_TRACE
    xTaskCreate(ReportTask, "dev_audio", 4096, nullptr, 1, nullptr);
#endif
#if CONFIG_CACCAGOTCHI_DEV_CONSOLE
    LogHooksStart();
    xTaskCreate(ConsoleTask, "dev_console", 4096, nullptr, 1, nullptr);
    xTaskCreate(ExperimentTask, "dev_exp", 4096, nullptr, 1, &experiment_task_);
#endif
#if CONFIG_CACCAGOTCHI_DEV_BATTERY_TEST
    BatteryTestStart();
#endif
}

}  // namespace caccagotchi_dev

#else

namespace caccagotchi_dev {
void Start() {}
}  // namespace caccagotchi_dev

#endif
