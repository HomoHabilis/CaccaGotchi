// CaccaGotchi emulator support (QEMU only). See epd_qemu_panel.h.
#include "epd_qemu_panel.h"

#include <cstring>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_qemu_rgb.h>
#include <esp_log.h>
#include <esp_timer.h>

static const char* TAG = "EpdQemuPanel";

// Panel controller commands used by the Waveshare driver.
static constexpr uint8_t kCmdSwReset = 0x12;
static constexpr uint8_t kCmdMasterActivation = 0x20;
static constexpr uint8_t kCmdUpdateControl2 = 0x22;
static constexpr uint8_t kCmdWriteRamBw = 0x24;
static constexpr uint8_t kCmdWriteRamRed = 0x26;  // "previous image" RAM for partial refresh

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
    esp_lcd_rgb_qemu_refresh(panel_);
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
    esp_lcd_rgb_qemu_refresh(panel_);
    // Machine-readable line for the emulator test scripts.
    ESP_LOGI(TAG, "EPD_REFRESH type=%s full=%lu partial=%lu t_ms=%lld", full ? "full" : "partial",
             (unsigned long)full_refreshes_, (unsigned long)partial_refreshes_,
             (long long)(esp_timer_get_time() / 1000));
}
