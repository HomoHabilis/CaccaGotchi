#include "es8311_audio_codec.h"
#include "sdkconfig.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#define TAG "Es8311AudioCodec"

Es8311AudioCodec::Es8311AudioCodec(void* i2c_master_handle, i2c_port_t i2c_port, int input_sample_rate, int output_sample_rate,
    gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
    gpio_num_t pa_pin, uint8_t es8311_addr, bool use_mclk, bool pa_inverted, bool input_reference) {
    duplex_ = true; // 是否双工
    // CaccaGotchi (AEC): with es8311_codec_cfg_t::no_dac_ref left false (as
    // below), esp_codec_dev sets REG44 = 0x58: the ES8311 sends the
    // microphone on the left slot and the data it is playing (DAC right) on
    // the right slot. Reading both slots gives the AFE [mic, reference]
    // from the same I2S frame. The codec device is then opened with 2
    // channels in both directions (TX and RX share the port), so Write()
    // puts each output sample in both slots.
    input_reference_ = input_reference; // 是否使用参考输入，实现回声消除
    input_channels_ = input_reference ? 2 : 1; // 输入通道数
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    pa_pin_ = pa_pin;
    pa_inverted_ = pa_inverted;
    input_gain_ = 30;

    assert(input_sample_rate_ == output_sample_rate_);
    CreateDuplexChannels(mclk, bclk, ws, dout, din);

    // Do initialize of related interface: data_if, ctrl_if and gpio_if
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
#if CONFIG_CACCAGOTCHI_AUDIO_XTAL_CLOCK
        // CaccaGotchi (battery): esp_codec_dev reconfigures the clock when it
        // opens the codec; keep the crystal (see CreateDuplexChannels)
        .clk_src = I2S_CLK_SRC_XTAL,
#endif
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(data_if_ != NULL);

    // Output
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = i2c_port,
        .addr = es8311_addr,
        .bus_handle = i2c_master_handle,
    };
    ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(ctrl_if_ != NULL);
    ResetCodec();

    gpio_if_ = audio_codec_new_gpio();
    assert(gpio_if_ != NULL);

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = ctrl_if_;
    es8311_cfg.gpio_if = gpio_if_;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH;
    es8311_cfg.pa_pin = pa_pin;
    es8311_cfg.use_mclk = use_mclk;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    es8311_cfg.pa_reverted = pa_inverted_;
    codec_if_ = es8311_codec_new(&es8311_cfg);

    if (codec_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create Es8311AudioCodec");
    } else {
        ESP_LOGI(TAG, "Es8311AudioCodec initialized");
    }
}

void Es8311AudioCodec::ResetCodec() {
    // Hold the ES8311 digital blocks in reset for several milliseconds, as
    // recommended by the initialization guide. Normal codec initialization
    // releases the reset and starts the state machine.
    uint8_t reset_value = 0x1F;
    ESP_ERROR_CHECK(static_cast<esp_err_t>(
        ctrl_if_->write_reg(ctrl_if_, 0x00, 1, &reset_value, 1)));
    vTaskDelay(pdMS_TO_TICKS(5));
    ESP_LOGI(TAG, "ES8311 software reset complete");
}

Es8311AudioCodec::~Es8311AudioCodec() {
    esp_codec_dev_delete(dev_);

    audio_codec_delete_codec_if(codec_if_);
    audio_codec_delete_ctrl_if(ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
}

void Es8311AudioCodec::UpdateDeviceState() {
    if ((input_enabled_ || output_enabled_) && dev_ == nullptr) {
        esp_codec_dev_cfg_t dev_cfg = {
            .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
            .codec_if = codec_if_,
            .data_if = data_if_,
        };
        dev_ = esp_codec_dev_new(&dev_cfg);
        assert(dev_ != NULL);

        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = 16,
            .channel = (uint8_t)(input_reference_ ? 2 : 1),
            .channel_mask = 0,
            .sample_rate = (uint32_t)input_sample_rate_,
            .mclk_multiple = 0,
        };
        ESP_ERROR_CHECK(esp_codec_dev_open(dev_, &fs));
        ESP_ERROR_CHECK(esp_codec_dev_set_in_gain(dev_, input_gain_));
        output_volume_ = CapVolume(output_volume_);  // CaccaGotchi (AEC): a saved louder value too
        ducked_ = false;  // the gain was just set back to input_gain_
        ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(dev_, output_volume_));
    } else if (!input_enabled_ && !output_enabled_ && dev_ != nullptr) {
        ESP_ERROR_CHECK(esp_codec_dev_close(dev_));
        esp_codec_dev_delete(dev_);
        dev_ = nullptr;
    }
    if (pa_pin_ != GPIO_NUM_NC) {
        int level = output_enabled_ ? 1 : 0;
        gpio_set_level(pa_pin_, pa_inverted_ ? !level : level);
    }
    pa_idle_ = false;
}

// CaccaGotchi (battery): see AudioCodec::SetOutputIdle.
void Es8311AudioCodec::SetOutputIdle(bool idle) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (pa_pin_ == GPIO_NUM_NC || !output_enabled_ || idle == pa_idle_) {
        return;
    }
    pa_idle_ = idle;
    int level = idle ? 0 : 1;
    gpio_set_level(pa_pin_, pa_inverted_ ? !level : level);
}

void Es8311AudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din) {
    assert(input_sample_rate_ == output_sample_rate_);

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
#if CONFIG_CACCAGOTCHI_AUDIO_XTAL_CLOCK
            // CaccaGotchi (battery): from the PLL, the I2S driver holds the
            // bus at 80 MHz (and the PLL on) whenever the microphone runs,
            // i.e. always while listening for the wake word; the crystal lets
            // the CPU idle at 40 MHz.
            .clk_src = I2S_CLK_SRC_XTAL,
#else
            .clk_src = I2S_CLK_SRC_DEFAULT,
#endif
#if SOC_I2S_HW_VERSION_2
            .ext_clk_freq_hz = 0,
#endif
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
#if SOC_I2S_HW_VERSION_2
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false
#endif
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = dout,
            .din = din,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_std_mode(rx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_enable(tx_handle_));
    ESP_ERROR_CHECK(i2s_channel_enable(rx_handle_));
    ESP_LOGI(TAG, "Duplex channels created");
}

// CaccaGotchi (AEC): at high volume the echo clips the mic (the ES8311's
// digital ADC scale, REG16, 30 dB here), a clipped echo is no longer a copy of
// the reference and the canceller leaves most of it: the server took it for
// the user (board test at 100, tools/aec_sim/README.md). Two answers, chosen
// by CONFIG_CACCAGOTCHI_AEC_LOUD_* and switchable at runtime for A/B tests:
//  - cap: the volume stops at CONFIG_CACCAGOTCHI_AEC_MAX_VOLUME;
//  - duck: while the speaker plays (and 0.5 s after), the mic gain drops by
//    DuckDb(volume) in 6 dB steps (REG16's resolution). The wake word is not
//    needed then; the echo canceller only sees echo while ducked, so its
//    filter keeps one gain. The user's voice drops by as much as the echo.
//  - both (default): at 100 the speaker itself distorts (17 dB of echo
//    removed with the mic ducked, unclipped); at 85 + 6 dB duck: 35 dB.
#if CONFIG_CACCAGOTCHI_AEC_LOUD_BOTH
static std::atomic<int> s_aec_loud{Es8311AudioCodec::kAecLoudBoth};
#elif CONFIG_CACCAGOTCHI_AEC_LOUD_CAP
static std::atomic<int> s_aec_loud{Es8311AudioCodec::kAecLoudCap};
#elif CONFIG_CACCAGOTCHI_AEC_LOUD_DUCK
static std::atomic<int> s_aec_loud{Es8311AudioCodec::kAecLoudDuck};
#else
static std::atomic<int> s_aec_loud{Es8311AudioCodec::kAecLoudOff};
#endif
static std::atomic<int> s_duck_override{-1};
static constexpr int64_t kDuckHoldUs = 500000;  // echo tail + I2S DMA buffers

void Es8311AudioCodec::SetAecLoudMode(int mode) { s_aec_loud = mode; }
int Es8311AudioCodec::AecLoudMode() { return s_aec_loud.load(); }
void Es8311AudioCodec::SetDuckOverride(int db) { s_duck_override = db; }

int Es8311AudioCodec::DuckDb(int volume) {
    int o = s_duck_override.load();
    if (o >= 0) return o;
    // The volume curve is 0.5 dB per step; 70 measured clean (32 dB of echo
    // removed), 100 clipped (15 dB louder).
    if (volume <= 75) return 0;
    if (volume <= 90) return 6;
    return 12;
}

int Es8311AudioCodec::MaxVolume() {
#if CONFIG_CACCAGOTCHI_AEC
    if ((s_aec_loud.load() & kAecLoudCap)) return CONFIG_CACCAGOTCHI_AEC_MAX_VOLUME;
#endif
    return 100;
}

int Es8311AudioCodec::CapVolume(int volume) const {
    if (input_reference_ && volume > MaxVolume()) return MaxVolume();
    return volume;
}

void Es8311AudioCodec::SetMicGain(float db) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (dev_ != nullptr && input_enabled_) esp_codec_dev_set_in_gain(dev_, db);
}

void Es8311AudioCodec::SetOutputVolume(int volume) {
    volume = CapVolume(volume);
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (dev_ != nullptr) {
        ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(dev_, volume));
    }
    AudioCodec::SetOutputVolume(volume);
}

void Es8311AudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (codec_if_ == nullptr) {
        return;
    }
    if (enable == input_enabled_) {
        return;
    }
    AudioCodec::EnableInput(enable);
    UpdateDeviceState();
}

void Es8311AudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (codec_if_ == nullptr) {
        return;
    }
    if (enable == output_enabled_) {
        return;
    }
    AudioCodec::EnableOutput(enable);
    UpdateDeviceState();
}

int Es8311AudioCodec::Read(int16_t* dest, int samples) {
    if (input_enabled_) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_read(dev_, (void*)dest, samples * sizeof(int16_t)));
    }
    // CaccaGotchi (AEC duck): full gain back once the speaker has been quiet
    if (ducked_.load() && (!(s_aec_loud.load() & kAecLoudDuck) ||
                           esp_timer_get_time() - last_loud_us_.load() > kDuckHoldUs)) {
        ducked_ = false;
        SetMicGain(input_gain_);
        ESP_LOGI(TAG, "AEC_DUCK off: mic gain %.0f dB", input_gain_);
    }
    return samples;
}

int Es8311AudioCodec::Write(const int16_t* data, int samples) {
    // CaccaGotchi (AEC duck): audible playback lowers the mic gain first
    if (input_reference_ && (s_aec_loud.load() & kAecLoudDuck)) {
        bool loud = false;
        for (int i = 0; i < samples && !loud; i++) loud = data[i] > 256 || data[i] < -256;
        if (loud) {
            last_loud_us_ = esp_timer_get_time();
            int drop = DuckDb(output_volume_);
            if (drop > 0 && !ducked_.load()) {
                ducked_ = true;
                SetMicGain(input_gain_ - drop);
                ESP_LOGI(TAG, "AEC_DUCK on: mic gain %.0f dB (volume %d)", input_gain_ - drop, output_volume_);
            }
        }
    }
    if (output_enabled_) {
        if (input_reference_) {
            stereo_out_.resize(samples * 2);
            for (int i = 0; i < samples; i++) {
                stereo_out_[2 * i] = data[i];
                stereo_out_[2 * i + 1] = data[i];
            }
            ESP_ERROR_CHECK_WITHOUT_ABORT(
                esp_codec_dev_write(dev_, (void*)stereo_out_.data(), stereo_out_.size() * sizeof(int16_t)));
        } else {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_write(dev_, (void*)data, samples * sizeof(int16_t)));
        }
    }
    return samples;
}
