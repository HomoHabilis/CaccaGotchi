// CaccaGotchi emulator support (QEMU only, never built for real hardware).
//
// A tiny software model of the 1.54" e-paper panel controller. The real
// Waveshare driver (custom_lcd_display.cc) keeps running unchanged; only its
// lowest SPI write calls are redirected here. The model decodes the command
// stream, keeps the panel's black/white RAM, and on every "master activation"
// (refresh) copies that RAM to QEMU's virtual framebuffer, so the emulator
// window shows exactly the bits the real panel would receive.
#pragma once

#include <cstddef>
#include <cstdint>
#include <esp_lcd_types.h>

class EpdQemuPanel {
public:
    void Init(int width, int height);
    // dc=false: command byte(s); dc=true: data byte(s)
    void Write(bool dc, const uint8_t* data, size_t len);

    uint32_t full_refreshes() const { return full_refreshes_; }
    uint32_t partial_refreshes() const { return partial_refreshes_; }

private:
    void OnCommand(uint8_t cmd);
    void OnData(uint8_t value);
    void Refresh();
    void Present();

    esp_lcd_panel_handle_t panel_ = nullptr;
    uint16_t* fb_ = nullptr;
    uint8_t* ram_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    size_t ram_len_ = 0;
    size_t ram_pos_ = 0;
    uint8_t cmd_ = 0;
    uint8_t update_ctrl_ = 0;
    uint32_t full_refreshes_ = 0;
    uint32_t partial_refreshes_ = 0;
};
