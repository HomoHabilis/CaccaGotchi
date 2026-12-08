// Checks that the emulator runs the ESP32-S3 vector (PIE) and FPU code the
// echo canceller relies on correctly: FFTs from dl_fft (S3 assembly on this
// target) against a plain DFT, and the FPU reciprocal seed.
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "dl_fft.h"

static const char* TAG = "selftest";

static void dft(const float* in, float* out, int n) {  // interleaved complex
    for (int k = 0; k < n; k++) {
        double re = 0, im = 0;
        for (int t = 0; t < n; t++) {
            double a = -2 * M_PI * (double)k * t / n;
            re += in[2 * t] * cos(a) - in[2 * t + 1] * sin(a);
            im += in[2 * t] * sin(a) + in[2 * t + 1] * cos(a);
        }
        out[2 * k] = re;
        out[2 * k + 1] = im;
    }
}

void selftest_run(void) {
    const int n = 256;
    float* x = heap_caps_aligned_alloc(16, n * 2 * sizeof(float), MALLOC_CAP_INTERNAL);
    float* ref = malloc(n * 2 * sizeof(float));
    int16_t* xs = heap_caps_aligned_alloc(16, n * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
    srand(1);
    for (int i = 0; i < 2 * n; i++) {
        xs[i] = (rand() % 20000) - 10000;
        x[i] = xs[i];
    }
    dft(x, ref, n);
    double ref_pow = 0;
    for (int i = 0; i < 2 * n; i++) ref_pow += (double)ref[i] * ref[i];

    dl_fft_f32_t* hf = dl_fft_f32_init(n, MALLOC_CAP_INTERNAL);
    dl_fft_f32_run(hf, x);
    double err = 0;
    for (int i = 0; i < 2 * n; i++) err += ((double)x[i] - ref[i]) * ((double)x[i] - ref[i]);
    ESP_LOGI(TAG, "SELFTEST fft_f32 rel_err_db=%.1f", 10 * log10(err / ref_pow + 1e-30));

    {
        // Same transform twice: S3 vector assembly vs plain C, same inputs.
        extern void dl_fft2r_sc16_dif_aes3_(int16_t*, int16_t*, int, int, int);
        extern void dl_fft2r_sc16_dif_ansi(int16_t*, int16_t*, int, int, int);
        dl_fft_s16_t* hs = dl_fft_s16_init(n, MALLOC_CAP_INTERNAL);
        int16_t* y1 = heap_caps_aligned_alloc(16, n * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
        int16_t* y2 = heap_caps_aligned_alloc(16, n * 2 * sizeof(int16_t), MALLOC_CAP_INTERNAL);
        memcpy(y1, xs, n * 4);
        memcpy(y2, xs, n * 4);
        dl_fft2r_sc16_dif_aes3_(y1, hs->fft_table, 15, hs->log2n, n);
        dl_fft2r_sc16_dif_ansi(y2, hs->fft_table, 15, hs->log2n, n);
        double d = 0, p = 0;
        int maxd = 0;
        for (int i = 0; i < 2 * n; i++) {
            int e = y1[i] - y2[i];
            d += (double)e * e;
            p += (double)y2[i] * y2[i];
            if (abs(e) > maxd) maxd = abs(e);
        }
        ESP_LOGI(TAG, "SELFTEST sc16_dif vector_vs_C rel_err_db=%.1f max_abs_diff=%d", 10 * log10(d / p + 1e-30), maxd);
        dl_fft_s16_deinit(hs);
    }

    float in = 3.0f, r = 0;
    __asm__ volatile("recip0.s %0, %1" : "=f"(r) : "f"(in));
    float r2 = 0;
    __asm__ volatile("rsqrt0.s %0, %1" : "=f"(r2) : "f"(in));
    ESP_LOGI(TAG, "SELFTEST recip0(3)=%.6f rsqrt0(3)=%.6f", r, r2);
    float a = 7.0f, b = 3.0f;
    volatile float q = a / b;
    volatile float sq = sqrtf(b);
    ESP_LOGI(TAG, "SELFTEST 7/3=%.7f sqrtf(3)=%.7f", q, sq);
    dl_fft_f32_deinit(hf);
    free(x);
    free(ref);
    free(xs);
}
