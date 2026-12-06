// CaccaGotchi emulator board (QEMU only, never flashed to real hardware).
//
// Mirrors the Waveshare ESP32-S3-ePaper-1.54 board so the firmware can be run
// and inspected in Espressif's QEMU before touching the real device:
//   * display: the real Waveshare e-paper driver, with its SPI writes fed into
//     an emulated panel shown on QEMU's virtual framebuffer (epd_qemu_panel)
//   * network: QEMU's emulated Ethernet (OpenCores MAC) instead of Wi-Fi
//   * audio:   a silent dummy codec (QEMU has no I2S/ES8311)
//   * buttons: BOOT (GPIO0) only; the power latch and battery ADC are skipped
#include <esp_log.h>

#include "application.h"
#include "button.h"
#include "codecs/dummy_audio_codec.h"
#include "config.h"
#include "custom_lcd_display.h"
#if CONFIG_CACCAGOTCHI_PET
#include "pet_display.h"
using BoardDisplay = PetDisplay;
#else
using BoardDisplay = CustomLcdDisplay;
#endif
#include "ethernet_board.h"

#define TAG "caccagotchi_qemu"

class CaccaGotchiQemuBoard : public EthernetBoard {
private:
    Button boot_button_;
    BoardDisplay* display_ = nullptr;

    void InitializeButtons() {
#if CONFIG_CACCAGOTCHI_PET
        boot_button_.OnClick([this]() {
            if (display_) display_->Button(PET_BTN_BOOT, PET_PRESS_CLICK);
        });
        boot_button_.OnLongPress([this]() {
            if (display_) display_->Button(PET_BTN_BOOT, PET_PRESS_LONG);
        });
#else
        boot_button_.OnClick([]() { Application::GetInstance().ToggleChatState(); });
#endif
    }

    void InitializeDisplay() {
        // Same parameters as the real board (boards/waveshare/esp32-s3-epaper-1.54).
        custom_lcd_spi_t lcd_spi_data = {};
        lcd_spi_data.cs = EPD_CS_PIN;
        lcd_spi_data.dc = EPD_DC_PIN;
        lcd_spi_data.rst = EPD_RST_PIN;
        lcd_spi_data.busy = EPD_BUSY_PIN;
        lcd_spi_data.mosi = EPD_MOSI_PIN;
        lcd_spi_data.scl = EPD_SCK_PIN;
        lcd_spi_data.spi_host = EPD_SPI_NUM;
        lcd_spi_data.buffer_len = 5000;
        display_ = new BoardDisplay(NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT,
                                        DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X,
                                        DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, lcd_spi_data);
#if CONFIG_CACCAGOTCHI_PET
        PetDisplay::RegisterMcpTools(display_);
#endif
    }

public:
    CaccaGotchiQemuBoard() : boot_button_(BOOT_BUTTON_GPIO) {
        ESP_LOGI(TAG, "Running on the QEMU emulator board");
        InitializeButtons();
        InitializeDisplay();
    }

    AudioCodec* GetAudioCodec() override {
        static DummyAudioCodec audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE);
        return &audio_codec;
    }

    Display* GetDisplay() override { return display_; }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
        level = 80;
        charging = false;
        discharging = true;
        return true;
    }
};

DECLARE_BOARD(CaccaGotchiQemuBoard);
