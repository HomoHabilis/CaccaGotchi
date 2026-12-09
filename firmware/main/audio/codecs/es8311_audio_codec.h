#ifndef _ES8311_AUDIO_CODEC_H
#define _ES8311_AUDIO_CODEC_H

#include "audio_codec.h"

#include <driver/i2c_master.h>
#include <driver/gpio.h>
#include <esp_codec_dev.h>
#include <esp_codec_dev_defaults.h>
#include <atomic>
#include <mutex>
#include <vector>


class Es8311AudioCodec : public AudioCodec {
private:
    const audio_codec_data_if_t* data_if_ = nullptr;
    const audio_codec_ctrl_if_t* ctrl_if_ = nullptr;
    const audio_codec_if_t* codec_if_ = nullptr;
    const audio_codec_gpio_if_t* gpio_if_ = nullptr;

    esp_codec_dev_handle_t dev_ = nullptr;
    gpio_num_t pa_pin_ = GPIO_NUM_NC;
    bool pa_inverted_ = false;
    bool pa_idle_ = false;  // CaccaGotchi: amplifier off while output stays enabled
    std::mutex data_if_mutex_;
    std::vector<int16_t> stereo_out_;  // CaccaGotchi (AEC): mono -> both slots

    int CapVolume(int volume) const;  // CaccaGotchi (AEC)
    // CaccaGotchi (AEC, "duck"): mic gain lowered while the speaker plays
    std::atomic<int64_t> last_loud_us_{0};
    std::atomic<bool> ducked_{false};
    void SetMicGain(float db);
    void CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din);
    void ResetCodec();
    void UpdateDeviceState();

    virtual int Read(int16_t* dest, int samples) override;
    virtual int Write(const int16_t* data, int samples) override;

public:
    // CaccaGotchi (AEC): what keeps loud playback from clipping the mic, so the
    // echo canceller can remove it. Runtime-switchable (dev console "aecloud").
    enum AecLoud { kAecLoudOff = 0, kAecLoudCap = 1, kAecLoudDuck = 2, kAecLoudBoth = 3 };  // bits
    static void SetAecLoudMode(int mode);
    static int AecLoudMode();
    static void SetDuckOverride(int db);  // -1 = by volume
    static int DuckDb(int volume);        // mic gain drop while playing
    static int MaxVolume();               // the volume cap now in force (100 = none)

    Es8311AudioCodec(void* i2c_master_handle, i2c_port_t i2c_port, int input_sample_rate, int output_sample_rate,
        gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
        gpio_num_t pa_pin, uint8_t es8311_addr, bool use_mclk = true, bool pa_inverted = false,
        bool input_reference = false);
    virtual ~Es8311AudioCodec();

    virtual void SetOutputVolume(int volume) override;
    virtual void EnableInput(bool enable) override;
    virtual void EnableOutput(bool enable) override;
    virtual void SetOutputIdle(bool idle) override;
    virtual bool output_idle() const override { return pa_idle_; }
};

#endif // _ES8311_AUDIO_CODEC_H
