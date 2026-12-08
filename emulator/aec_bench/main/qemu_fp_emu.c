// QEMU only: Espressif's QEMU (esp_develop 9.2.2, 2026-11) has no
// RECIP0.S / RSQRT0.S, the ESP32-S3 FPU's reciprocal and reciprocal square
// root seed instructions, which esp-sr's DSP code uses. They raise
// IllegalInstruction there; this handler computes the value and steps over
// the instruction. On the real chip they never trap, so it never runs.
//
// The seed is exact here (the chip's is a ~8-bit approximation that the
// following Newton steps refine), so results match the board to float
// rounding, not bit for bit.
//
// Integer arithmetic only: the interrupted code's FPU registers are live
// and must not be touched except the destination.
#include <stdint.h>
#include <string.h>
#include "esp_log.h"
#include "xtensa_api.h"
#include "xtensa_context.h"

static uint32_t emu_count;

#define RFR_CASE(n) case n: __asm__ volatile("rfr %0, f" #n : "=a"(v)); break;
#define WFR_CASE(n) case n: __asm__ volatile("wfr f" #n ", %0" ::"a"(v)); break;

static uint32_t read_f(int r) {
    uint32_t v = 0;
    switch (r) {
        RFR_CASE(0) RFR_CASE(1) RFR_CASE(2) RFR_CASE(3) RFR_CASE(4) RFR_CASE(5) RFR_CASE(6) RFR_CASE(7)
        RFR_CASE(8) RFR_CASE(9) RFR_CASE(10) RFR_CASE(11) RFR_CASE(12) RFR_CASE(13) RFR_CASE(14) RFR_CASE(15)
    }
    return v;
}

static void write_f(int r, uint32_t v) {
    switch (r) {
        WFR_CASE(0) WFR_CASE(1) WFR_CASE(2) WFR_CASE(3) WFR_CASE(4) WFR_CASE(5) WFR_CASE(6) WFR_CASE(7)
        WFR_CASE(8) WFR_CASE(9) WFR_CASE(10) WFR_CASE(11) WFR_CASE(12) WFR_CASE(13) WFR_CASE(14) WFR_CASE(15)
    }
}

static uint64_t isqrt64(uint64_t n) {
    uint64_t r = 0, bit = 1ULL << 62;
    while (bit > n) bit >>= 2;
    while (bit) {
        if (n >= r + bit) {
            n -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return r;
}

// Packs value = q * 2^(exp2) (q > 0) as a float with sign s.
static uint32_t pack(uint32_t s, uint64_t q, int exp2) {
    while (q >= (1ULL << 24)) {
        q >>= 1;
        exp2++;
    }
    while (q < (1ULL << 23)) {
        q <<= 1;
        exp2--;
    }
    int e = exp2 + 150;
    if (e >= 255) return s | 0x7f800000;
    if (e <= 0) return s;
    return s | ((uint32_t)e << 23) | ((uint32_t)q & 0x7fffff);
}

static uint32_t recip(uint32_t x) {
    uint32_t s = x & 0x80000000, e = (x >> 23) & 0xff, m = x & 0x7fffff;
    if (e == 0) return s | 0x7f800000;            // 0 / denormal -> inf
    if (e == 255) return m ? x : s;               // NaN stays, inf -> 0
    m |= 0x800000;                                // x = m * 2^(e-150)
    uint64_t q = (1ULL << 47) / m;                // 1/x = q * 2^(103-e-...)
    return pack(s, q, -47 - ((int)e - 150));
}

static uint32_t rsqrt(uint32_t x) {
    uint32_t s = x & 0x80000000, e = (x >> 23) & 0xff, m = x & 0x7fffff;
    if (s && (e || m)) return 0x7fc00000;         // negative -> NaN
    if (e == 0) return 0x7f800000;
    if (e == 255) return m ? x : 0;
    uint64_t mm = m | 0x800000;
    int p = (int)e - 150;
    if (p & 1) {
        mm <<= 1;
        p -= 1;
    }
    uint64_t sq = isqrt64(mm << 38);              // sqrt(mm) * 2^19
    uint64_t r = (1ULL << 62) / sq;               // 2^43 / sqrt(mm)
    return pack(0, r, -43 - p / 2);
}

static void illegal_handler(XtExcFrame* f) {
    const uint8_t* pc = (const uint8_t*)f->pc;
    uint32_t insn = pc[0] | (pc[1] << 8) | (pc[2] << 16);
    uint32_t op0 = insn & 0xf, t = (insn >> 4) & 0xf, fs = (insn >> 8) & 0xf, fr = (insn >> 12) & 0xf;
    uint32_t op1 = (insn >> 16) & 0xf, op2 = (insn >> 20) & 0xf;
    if (op0 == 0 && op1 == 0xa && op2 == 0xf && (t == 0x8 || t == 0xa)) {
        uint32_t v = read_f(fs);
        write_f(fr, t == 0x8 ? recip(v) : rsqrt(v));
        f->pc += 3;
        emu_count++;
        return;
    }
    ESP_EARLY_LOGE("qemu_fp_emu", "illegal instruction %06lx at %08lx", (unsigned long)insn, (unsigned long)f->pc);
    abort();
}

void qemu_fp_emu_install(void) {
    xt_set_exception_handler(EXCCAUSE_ILLEGAL, illegal_handler);
}

uint32_t qemu_fp_emu_count(void) {
    return emu_count;
}
