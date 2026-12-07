// CaccaGotchi: our own wake word ("Ciao CaccaGotchi"), a microWakeWord model.
//
// The model is a streaming TensorFlow Lite Micro network trained with
// wakeword/ in this repository. It listens to the AFE's processed mono 16 kHz
// audio: the audio frontend turns every 10 ms into 40 spectrogram features,
// the model runs once per 3 feature frames (its stride) and gives a
// probability, and a detection is the average of the last few probabilities
// going over the cutoff. Same pipeline and constants as ESPHome's
// micro_wake_word component, which the model's training tools target.
#ifndef MICRO_WAKE_WORD_H
#define MICRO_WAKE_WORD_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct FrontendState;

class MicroWakeWord {
public:
    struct Model {
        const uint8_t* data;      // .tflite flatbuffer
        size_t size;
        const char* wake_word;    // shown in "Say ... to wake me"
        size_t tensor_arena_size; // from the model's manifest; grown if too small
        uint8_t cutoff;           // probability cutoff, 0..255
        size_t sliding_window;    // probabilities averaged for a detection
    };

    MicroWakeWord();
    ~MicroWakeWord();

    MicroWakeWord(const MicroWakeWord&) = delete;
    MicroWakeWord& operator=(const MicroWakeWord&) = delete;

    // Loads the model and the audio frontend. Logs and returns false on any
    // failure (the caller then falls back to another detector).
    bool Initialize(const Model& model);

    // Forgets audio and probabilities; the next second of audio cannot
    // trigger (the model's internal state needs it to settle).
    void Reset();

    // Feeds mono 16 kHz samples. Returns true when the wake word was heard;
    // the detector then resets itself.
    bool Feed(const int16_t* samples, size_t count);

    const std::string& wake_word() const { return wake_word_; }
    // Latest model output and sliding-window average, 0..255 (the web
    // simulator shows them as a meter).
    uint8_t last_probability() const { return probabilities_.empty() ? 0 : probabilities_[probability_index_]; }
    uint8_t cutoff() const { return cutoff_; }

private:
    static constexpr size_t kFeatureSize = 40;
    // 1024 bytes on the ESP32 (as in ESPHome); pointers double it on a 64-bit host test.
    static constexpr size_t kVariableArenaSize = 1024 * sizeof(void*) / 4;
    static constexpr int kMinSlicesBeforeDetection = 100;

    bool ProcessFeatures(const int8_t* features);
    void ResetProbabilities();
    void LogStats();

    std::string wake_word_;
    uint8_t cutoff_ = 255;
    std::vector<uint8_t> probabilities_;
    size_t probability_index_ = 0;
    int ignore_slices_ = -kMinSlicesBeforeDetection;
    size_t stride_ = 1;
    size_t stride_step_ = 0;

    // Near-miss logging (serial monitor) to help tune the cutoff.
    uint32_t peak_average_ = 0;

    // Timing stats, logged once a minute while listening.
    int64_t stats_start_us_ = 0;
    int64_t invoke_us_ = 0;
    uint32_t invokes_ = 0;

    uint8_t* model_copy_ = nullptr;
    uint8_t* tensor_arena_ = nullptr;
    size_t tensor_arena_size_ = 0;
    uint8_t* var_arena_ = nullptr;
    // TensorFlow Lite Micro objects (defined in the .cc file only, so its
    // headers and namespaces stay out of this one).
    struct Tflm;
    std::unique_ptr<Tflm> tflm_;

    FrontendState* frontend_ = nullptr;
};

#endif
