// CaccaGotchi emulator support (QEMU only). See epd_qemu_panel.h.
#include "epd_qemu_panel.h"

#include <cstring>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_qemu_rgb.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

static const char* TAG = "EpdQemuPanel";

// Panel controller commands used by the Waveshare driver.
static constexpr uint8_t kCmdSwReset = 0x12;
static constexpr uint8_t kCmdMasterActivation = 0x20;
static constexpr uint8_t kCmdUpdateControl2 = 0x22;
static constexpr uint8_t kCmdWriteRamBw = 0x24;
static constexpr uint8_t kCmdWriteRamRed = 0x26;  // "previous image" RAM for partial refresh

// QEMU's virtual RGB panel (esp_lcd_qemu_rgb): its registers. The guest gives
// it an area and a pixel buffer and sets UPDATE_STATUS.ENA; QEMU copies the
// pixels and clears ENA only when its display loop next runs (rgb_update).
static constexpr uintptr_t kRgbRegs = 0x21000000;
static constexpr uintptr_t kRgbUpdateFrom = kRgbRegs + 0x08;     // x << 16 | y
static constexpr uintptr_t kRgbUpdateTo = kRgbRegs + 0x0c;       // end, not included
static constexpr uintptr_t kRgbUpdateContent = kRgbRegs + 0x10;  // pixel buffer address
static constexpr uintptr_t kRgbUpdateStatus = kRgbRegs + 0x14;   // bit 0: ENA
// How long a frame may wait for QEMU's display loop before we go on without it.
static constexpr int kPresentTimeoutMs = 5000;

static inline volatile uint32_t& RgbReg(uintptr_t addr) { return *reinterpret_cast<volatile uint32_t*>(addr); }

void EpdQemuPanel::Init(int width, int height) {
    width_ = width;
    height_ = height;
    ram_len_ = static_cast<size_t>((width + 7) / 8) * height;
    ram_ = static_cast<uint8_t*>(heap_caps_malloc(ram_len_, MALLOC_CAP_DEFAULT));
    assert(ram_);
    memset(ram_, 0xFF, ram_len_);

    esp_lcd_rgb_qemu_config_t config = {};
    config.width = width;
    config.height = height;
    config.bpp = RGB_QEMU_BPP_16;
    ESP_ERROR_CHECK(esp_lcd_new_rgb_qemu(&config, &panel_));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel_));
    void* fb = nullptr;
    ESP_ERROR_CHECK(esp_lcd_rgb_qemu_get_frame_buffer(panel_, &fb));
    fb_ = static_cast<uint16_t*>(fb);
    // A blank panel is white.
    for (int i = 0; i < width * height; i++) {
        fb_[i] = 0xFFFF;
    }
    Present();
    ESP_LOGI(TAG, "Emulated %dx%d e-paper panel ready", width, height);
}

void EpdQemuPanel::Write(bool dc, const uint8_t* data, size_t len) {
    if (!dc) {
        for (size_t i = 0; i < len; i++) {
            OnCommand(data[i]);
        }
        return;
    }
    if (cmd_ == kCmdWriteRamBw) {
        size_t n = len;
        if (ram_pos_ + n > ram_len_) {
            ESP_LOGW(TAG, "RAM overflow: %u + %u > %u bytes", (unsigned)ram_pos_, (unsigned)len,
                     (unsigned)ram_len_);
            n = ram_len_ - ram_pos_;
        }
        memcpy(ram_ + ram_pos_, data, n);
        ram_pos_ += n;
        return;
    }
    for (size_t i = 0; i < len; i++) {
        OnData(data[i]);
    }
}

void EpdQemuPanel::OnCommand(uint8_t cmd) {
    cmd_ = cmd;
    switch (cmd) {
        case kCmdWriteRamBw:
        case kCmdWriteRamRed:
            ram_pos_ = 0;
            break;
        case kCmdMasterActivation:
            Refresh();
            break;
        case kCmdSwReset:
            update_ctrl_ = 0;
            break;
        default:
            break;
    }
}

void EpdQemuPanel::OnData(uint8_t value) {
    if (cmd_ == kCmdUpdateControl2) {
        update_ctrl_ = value;
    }
}

void EpdQemuPanel::Refresh() {
    // 0xC7 = full refresh, 0xCF = partial refresh (with the partial LUT);
    // 0xB1/0xC0 only load waveforms/clock and do not change the image.
    bool full = update_ctrl_ == 0xC7 || update_ctrl_ == 0xF7;
    bool partial = update_ctrl_ == 0xCF || update_ctrl_ == 0xFF;
    if (!full && !partial) {
        return;
    }
    if (full) {
        full_refreshes_++;
    } else {
        partial_refreshes_++;
    }
    const int stride = (width_ + 7) / 8;
    for (int y = 0; y < height_; y++) {
        for (int x = 0; x < width_; x++) {
            bool white = ram_[y * stride + (x >> 3)] & (0x80 >> (x & 7));
            fb_[y * width_ + x] = white ? 0xFFFF : 0x0000;
        }
    }
    Present();
    // Machine-readable line for the emulator test scripts.
    ESP_LOGI(TAG, "EPD_REFRESH type=%s full=%lu partial=%lu t_ms=%lld", full ? "full" : "partial",
             (unsigned long)full_refreshes_, (unsigned long)partial_refreshes_,
             (long long)(esp_timer_get_time() / 1000));
}

// Hand the whole frame buffer to QEMU's display, like esp_lcd_rgb_qemu_refresh()
// but without its busy loop. That loop spins on UPDATE_STATUS until QEMU's
// display loop has copied the frame, and it runs in the LVGL task with the
// display lock held. Once in a while (twice in a row in the 0.8.1 release run,
// right after the OTA reboot) the display loop did not get to run while the
// guest spun on that register, so the frame never completed: the LVGL task
// kept the lock for good, the app stopped, and it was never marked valid.
// Polling with a 1-tick sleep lets the emulated CPU go idle, so QEMU's main
// loop runs; the timeout makes sure a stuck display can never hang the app.
void EpdQemuPanel::Present() {
    RgbReg(kRgbUpdateFrom) = 0;
    RgbReg(kRgbUpdateTo) = (static_cast<uint32_t>(width_) << 16) | static_cast<uint32_t>(height_);
    RgbReg(kRgbUpdateContent) = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(fb_));
    RgbReg(kRgbUpdateStatus) = 1;
    int64_t start = esp_timer_get_time();
    while (RgbReg(kRgbUpdateStatus) & 1) {
        if (esp_timer_get_time() - start > kPresentTimeoutMs * 1000LL) {
            ESP_LOGW(TAG, "QEMU display took no frame for %d ms, going on", kPresentTimeoutMs);
            return;
        }
        vTaskDelay(1);
    }
}
