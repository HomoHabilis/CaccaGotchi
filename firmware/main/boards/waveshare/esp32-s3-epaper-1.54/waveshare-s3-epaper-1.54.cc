#include <stdio.h>
#include <driver/i2c_master.h>
#include <driver/spi_common.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include "application.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "wifi_board.h"
#include "board_power_bsp.h"
#include "custom_lcd_display.h"
#include "lvgl.h"
#if CONFIG_CACCAGOTCHI_PET
#include "pet_display.h"
#endif
#include "mcp_server.h"
#include "led/led.h"
#include <esp_pm.h>

#define TAG "waveshare_epaper_1_54"

#if CONFIG_PM_ENABLE
// CaccaGotchi (battery): the CPU may slow down to CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ
// while the device only listens for the wake word, and runs at full speed in
// every other state (starting, connecting, talking, updating...). The LED
// interface is used because the application tells it about every state change.
class CpuSpeedByState : public Led {
  public:
    CpuSpeedByState() {
        if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "caccagotchi_busy", &lock_) == ESP_OK) {
            esp_pm_lock_acquire(lock_);
            held_ = true;
        }
    }
    void OnStateChanged() override {
        if (!lock_) return;
        bool busy = Application::GetInstance().GetDeviceState() != kDeviceStateIdle;
        if (busy && !held_) {
            esp_pm_lock_acquire(lock_);
        } else if (!busy && held_) {
            esp_pm_lock_release(lock_);
        }
        held_ = busy;
    }

  private:
    esp_pm_lock_handle_t lock_ = nullptr;
    bool held_ = false;
};
#endif

class CustomBoard : public WifiBoard {
  private:
    i2c_master_bus_handle_t   i2c_bus_;
    Button                    boot_button_;
    Button                    pwr_button_;
#if CONFIG_CACCAGOTCHI_PET
    PetDisplay               *display_ = nullptr;
#else
    CustomLcdDisplay         *display_ = nullptr;
#endif
    BoardPowerBsp            *power_;
    adc_oneshot_unit_handle_t adc1_handle;
    adc_cali_handle_t         cali_handle;

    void InitializeI2c() {
        i2c_master_bus_config_t i2c_bus_cfg = {};
        i2c_bus_cfg.i2c_port          = (i2c_port_t) 0;
        i2c_bus_cfg.sda_io_num        = AUDIO_CODEC_I2C_SDA_PIN;
        i2c_bus_cfg.scl_io_num        = AUDIO_CODEC_I2C_SCL_PIN;
        i2c_bus_cfg.clk_source        = I2C_CLK_SRC_DEFAULT;
        i2c_bus_cfg.glitch_ignore_cnt = 7;
        i2c_bus_cfg.intr_priority     = 0;
        i2c_bus_cfg.trans_queue_depth = 0;
        i2c_bus_cfg.flags.enable_internal_pullup = 1;
        ESP_ERROR_CHECK(i2c_new_master_bus(&i2c_bus_cfg, &i2c_bus_));
    }

    void InitializeButtons() {
#if CONFIG_CACCAGOTCHI_PET
        // CaccaGotchi: BOOT = next, PWR = choose (hold: power off).
        // Hold BOOT: talk on the pet's home screen (or stop a conversation
        // anywhere), back in its menus. The wake word works too.
        boot_button_.OnClick([this]() {
            auto &app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            if (PetButtonsActive()) display_->Button(PET_BTN_BOOT, PET_PRESS_CLICK);
        });
        boot_button_.OnLongPress([this]() {
#if CONFIG_CACCAGOTCHI_BOOT_HOLD_TALKS
            auto &app = Application::GetInstance();
            auto state = app.GetDeviceState();
            if (state == kDeviceStateListening || state == kDeviceStateSpeaking ||
                state == kDeviceStateConnecting) {
                app.ToggleChatState();  // end the conversation from any screen
                return;
            }
#endif
            if (PetButtonsActive()) display_->Button(PET_BTN_BOOT, PET_PRESS_LONG);
        });
        pwr_button_.OnClick([this]() {
            if (PetButtonsActive()) display_->Button(PET_BTN_PWR, PET_PRESS_CLICK);
        });
#else
        boot_button_.OnClick([this]() {
            auto &app = Application::GetInstance();
            // During startup (before connected), pressing BOOT button enters Wi-Fi config mode without reboot
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
#endif

        pwr_button_.OnLongPress([this]() {
            GetDisplay()->SetChatMessage("system", "OFF");
            vTaskDelay(pdMS_TO_TICKS(1000));
            power_->PowerAudioOff();
            power_->PowerEpdOff();
            power_->VbatPowerOff();
        });
    }

#if CONFIG_CACCAGOTCHI_PET
    // Keep the Wi-Fi setup / activation / update notices on screen.
    bool PetButtonsActive() {
        auto state = Application::GetInstance().GetDeviceState();
        return display_ && state != kDeviceStateWifiConfiguring && state != kDeviceStateActivating &&
               state != kDeviceStateUpgrading;
    }
#endif

    void InitializeTools() {
        auto &mcp_server = McpServer::GetInstance();
        mcp_server.AddTool("self.disp.network", "重新配网", PropertyList(), [this](const PropertyList &) -> ReturnValue {
            EnterWifiConfigMode();
            return true;
        });
    }

    void InitializeLcdDisplay() {
        custom_lcd_spi_t lcd_spi_data = {};
        lcd_spi_data.cs               = EPD_CS_PIN;
        lcd_spi_data.dc               = EPD_DC_PIN;
        lcd_spi_data.rst              = EPD_RST_PIN;
        lcd_spi_data.busy             = EPD_BUSY_PIN;
        lcd_spi_data.mosi             = EPD_MOSI_PIN;
        lcd_spi_data.scl              = EPD_SCK_PIN;
        lcd_spi_data.spi_host         = EPD_SPI_NUM;
        lcd_spi_data.buffer_len       = 5000;
#if CONFIG_CACCAGOTCHI_PET
        display_                      = new PetDisplay(NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, lcd_spi_data);
        PetDisplay::RegisterMcpTools(display_);
#else
        display_                      = new CustomLcdDisplay(NULL, NULL, EXAMPLE_LCD_WIDTH, EXAMPLE_LCD_HEIGHT, DISPLAY_OFFSET_X, DISPLAY_OFFSET_Y, DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y, DISPLAY_SWAP_XY, lcd_spi_data);
#endif
    }

    void Power_Init() {
        power_ = new BoardPowerBsp(EPD_PWR_PIN, Audio_PWR_PIN, VBAT_PWR_PIN);
        power_->VbatPowerOn();
        power_->PowerAudioOn();
        power_->PowerEpdOn();
        do {
            vTaskDelay(pdMS_TO_TICKS(10));
        } while (!gpio_get_level(VBAT_PWR_GPIO));
    }

    void InitializePowerManagement() {
#if CONFIG_PM_ENABLE
        // No light sleep: the always-on wake word keeps the microphone running.
        esp_pm_config_t pm_config = {
            .max_freq_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            .min_freq_mhz = CONFIG_CACCAGOTCHI_IDLE_CPU_MHZ,
            .light_sleep_enable = false,
        };
        esp_err_t err = esp_pm_configure(&pm_config);
        ESP_LOGI(TAG, "CPU %d-%d MHz: %s", pm_config.min_freq_mhz, pm_config.max_freq_mhz, esp_err_to_name(err));
#endif
    }

    uint16_t BatterygetVoltage(void) {
        static bool initialized = false;
        static adc_oneshot_unit_handle_t adc_handle;
        static adc_cali_handle_t cali_handle = NULL;
        if (!initialized) {
            adc_oneshot_unit_init_cfg_t init_config = {
                .unit_id = ADC_UNIT_1,
            };
            adc_oneshot_new_unit(&init_config, &adc_handle);
    
            adc_oneshot_chan_cfg_t ch_config = {
                .atten = ADC_ATTEN_DB_12,
                .bitwidth = ADC_BITWIDTH_12,
            };
            adc_oneshot_config_channel(adc_handle, ADC_CHANNEL_3, &ch_config);
    
            adc_cali_curve_fitting_config_t cali_config = {
                .unit_id = ADC_UNIT_1,
                .atten = ADC_ATTEN_DB_12,
                .bitwidth = ADC_BITWIDTH_12,
            };
            if (adc_cali_create_scheme_curve_fitting(&cali_config, &cali_handle) == ESP_OK) {
                initialized = true;
            }
        }

        if (initialized) {
            int raw_value = 0;
            int raw_voltage = 0;
            int voltage = 0; // mV
            adc_oneshot_read(adc_handle, ADC_CHANNEL_3, &raw_value);
            adc_cali_raw_to_voltage(cali_handle, raw_value, &raw_voltage);
            voltage =  raw_voltage * 2;
            // ESP_LOGI(TAG, "voltage: %dmV", voltage);
            return (uint16_t)voltage;
        }

        return 0;
    }

    uint8_t BatterygetPercent() {
        int voltage = 0;
        for (uint8_t i = 0; i < 10; i++) {
            voltage += BatterygetVoltage();
        }

        voltage /= 10;
        int percent = (-1 * voltage * voltage + 9016 * voltage - 19189000) / 10000;
        percent = (percent > 100) ? 100 : (percent < 0) ? 0 : percent;
        // ESP_LOGI(TAG, "voltage: %dmV, percentage: %d%%", voltage, percent);
        return (uint8_t)percent;
    }

  public:
    // CaccaGotchi (battery): buttons wake on an interrupt instead of being
    // checked every 5 ms (enable_power_save).
    CustomBoard() : boot_button_(BOOT_BUTTON_GPIO, false, 0, 0, true), pwr_button_(VBAT_PWR_GPIO, false, 0, 0, true) {
        Power_Init();
        InitializePowerManagement();
        InitializeI2c();
        InitializeButtons();
        InitializeTools();
        InitializeLcdDisplay();
    }

    virtual AudioCodec *GetAudioCodec() override {
        static Es8311AudioCodec audio_codec(i2c_bus_, I2C_NUM_0, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        return &audio_codec;
    }

#if CONFIG_PM_ENABLE
    virtual Led *GetLed() override {
        static CpuSpeedByState cpu_speed;
        return &cpu_speed;
    }
#endif

    virtual Display *GetDisplay() override {
        return display_;
    }

    virtual bool GetBatteryLevel(int &level, bool& charging, bool& discharging) override {
        charging = false;
        discharging = !charging;
        level = (int)BatterygetPercent();

        return true;
    }
};

DECLARE_BOARD(CustomBoard);