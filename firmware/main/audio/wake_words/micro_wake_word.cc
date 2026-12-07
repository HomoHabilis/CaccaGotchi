// CaccaGotchi: microWakeWord detector, see micro_wake_word.h.
#include "micro_wake_word.h"

#include <algorithm>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_memory_utils.h>
#include <esp_timer.h>

#include <frontend.h>
#include <frontend_util.h>
#include <tensorflow/lite/micro/micro_allocator.h>
#include <tensorflow/lite/micro/micro_interpreter.h>
#include <tensorflow/lite/micro/micro_mutable_op_resolver.h>
#include <tensorflow/lite/micro/micro_resource_variable.h>

#define TAG "MicroWakeWord"

struct MicroWakeWord::Tflm {
    // The ops a microWakeWord streaming model may use (as in ESPHome).
    tflite::MicroMutableOpResolver<20> resolver;
    tflite::MicroAllocator* var_allocator = nullptr;
    tflite::MicroResourceVariables* resource_variables = nullptr;
    std::unique_ptr<tflite::MicroInterpreter> interpreter;

    bool Register() {
        return resolver.AddCallOnce() == kTfLiteOk && resolver.AddVarHandle() == kTfLiteOk &&
               resolver.AddReshape() == kTfLiteOk && resolver.AddReadVariable() == kTfLiteOk &&
               resolver.AddStridedSlice() == kTfLiteOk &&
               resolver.AddConcatenation() == kTfLiteOk &&
               resolver.AddAssignVariable() == kTfLiteOk && resolver.AddConv2D() == kTfLiteOk &&
               resolver.AddMul() == kTfLiteOk && resolver.AddAdd() == kTfLiteOk &&
               resolver.AddMean() == kTfLiteOk && resolver.AddFullyConnected() == kTfLiteOk &&
               resolver.AddLogistic() == kTfLiteOk && resolver.AddQuantize() == kTfLiteOk &&
               resolver.AddDepthwiseConv2D() == kTfLiteOk &&
               resolver.AddAveragePool2D() == kTfLiteOk && resolver.AddMaxPool2D() == kTfLiteOk &&
               resolver.AddPad() == kTfLiteOk && resolver.AddPack() == kTfLiteOk &&
               resolver.AddSplitV() == kTfLiteOk;
    }
};

static uint8_t* AllocPreferInternal(size_t size) {
    // Internal RAM is faster, which matters when the CPU idles at 80 MHz.
    auto* p = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(16, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (p == nullptr) {
        p = static_cast<uint8_t*>(
            heap_caps_aligned_alloc(16, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    return p;
}

MicroWakeWord::MicroWakeWord() = default;

MicroWakeWord::~MicroWakeWord() {
    tflm_.reset();
    if (frontend_ != nullptr) {
        FrontendFreeStateContents(frontend_);
        delete frontend_;
    }
    heap_caps_free(tensor_arena_);
    heap_caps_free(var_arena_);
    heap_caps_free(model_copy_);
}

bool MicroWakeWord::Initialize(const Model& model) {
    wake_word_ = model.wake_word;
    cutoff_ = model.cutoff;
    probabilities_.assign(std::max<size_t>(model.sliding_window, 1), 0);

    // The embedded file has no alignment guarantee, and the interpreter reads
    // weights and biases in place: keep an aligned copy (PSRAM is fine).
    model_copy_ = static_cast<uint8_t*>(
        heap_caps_aligned_alloc(16, model.size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (model_copy_ == nullptr) {
        model_copy_ = static_cast<uint8_t*>(heap_caps_aligned_alloc(16, model.size, MALLOC_CAP_8BIT));
    }
    if (model_copy_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the model (%u bytes)", (unsigned)model.size);
        return false;
    }
    memcpy(model_copy_, model.data, model.size);
    const tflite::Model* tfl_model = tflite::GetModel(model_copy_);
    if (tfl_model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE(TAG, "Unsupported model schema %u", (unsigned)tfl_model->version());
        return false;
    }

    tflm_ = std::make_unique<Tflm>();
    if (!tflm_->Register()) {
        ESP_LOGE(TAG, "Failed to register the model's operators");
        return false;
    }

    var_arena_ = AllocPreferInternal(kVariableArenaSize);
    if (var_arena_ == nullptr) {
        ESP_LOGE(TAG, "No memory for the variable arena");
        return false;
    }

    // The manifest's arena size was measured on ESPHome's build; ours may
    // need a little more, so grow it until the tensors fit.
    const size_t base = (model.tensor_arena_size + 15) & ~size_t{15};
    for (size_t size : {base, (base * 3 / 2 + 15) & ~size_t{15}, base * 2}) {
        tflm_->interpreter.reset();
        heap_caps_free(tensor_arena_);
        tensor_arena_ = AllocPreferInternal(size);
        if (tensor_arena_ == nullptr) {
            continue;
        }
        tensor_arena_size_ = size;
        tflm_->var_allocator = tflite::MicroAllocator::Create(var_arena_, kVariableArenaSize);
        tflm_->resource_variables = tflm_->var_allocator == nullptr
                                        ? nullptr
                                        : tflite::MicroResourceVariables::Create(
                                              tflm_->var_allocator, 20);
        if (tflm_->resource_variables == nullptr) {
            ESP_LOGE(TAG, "Variable arena too small");
            break;
        }
        tflm_->interpreter = std::make_unique<tflite::MicroInterpreter>(
            tfl_model, tflm_->resolver, tensor_arena_, size, tflm_->resource_variables);
        if (tflm_->interpreter->AllocateTensors() == kTfLiteOk) {
            break;
        }
        ESP_LOGW(TAG, "Tensor arena of %u bytes is too small", (unsigned)size);
        tflm_->interpreter.reset();
    }
    if (tflm_->interpreter == nullptr) {
        ESP_LOGE(TAG, "Could not allocate the model's tensors");
        return false;
    }

    TfLiteTensor* input = tflm_->interpreter->input(0);
    TfLiteTensor* output = tflm_->interpreter->output(0);
    if (input->type != kTfLiteInt8 || input->dims->size != 3 || input->dims->data[0] != 1 ||
        input->dims->data[2] != static_cast<int>(kFeatureSize) || output->type != kTfLiteUInt8 ||
        output->dims->size != 2 || output->dims->data[0] != 1 || output->dims->data[1] != 1) {
        ESP_LOGE(TAG, "The model's input/output tensors are not a microWakeWord model's");
        return false;
    }
    stride_ = input->dims->data[1];

    // Audio frontend; these settings must match the ones used in training.
    FrontendConfig config;
    FrontendFillConfigWithDefaults(&config);
    config.window.size_ms = 30;
    config.window.step_size_ms = 10;
    config.filterbank.num_channels = kFeatureSize;
    config.filterbank.lower_band_limit = 125.0f;
    config.filterbank.upper_band_limit = 7500.0f;
    config.noise_reduction.smoothing_bits = 10;
    config.noise_reduction.even_smoothing = 0.025f;
    config.noise_reduction.odd_smoothing = 0.06f;
    config.noise_reduction.min_signal_remaining = 0.05f;
    config.pcan_gain_control.enable_pcan = 1;
    config.pcan_gain_control.strength = 0.95f;
    config.pcan_gain_control.offset = 80.0f;
    config.pcan_gain_control.gain_bits = 21;
    config.log_scale.enable_log = 1;
    config.log_scale.scale_shift = 6;
    frontend_ = new FrontendState();
    if (!FrontendPopulateState(&config, frontend_, 16000)) {
        ESP_LOGE(TAG, "Failed to set up the audio frontend");
        delete frontend_;
        frontend_ = nullptr;
        return false;
    }

    ESP_LOGI(TAG,
             "'%s' ready: model %u bytes, arena %u/%u bytes (%s), stride %u, cutoff %u/255, "
             "window %u",
             wake_word_.c_str(), (unsigned)model.size, (unsigned)tflm_->interpreter->arena_used_bytes(),
             (unsigned)tensor_arena_size_,
             esp_ptr_internal(tensor_arena_) ? "internal" : "PSRAM",
             (unsigned)stride_, cutoff_, (unsigned)probabilities_.size());
    Reset();
    return true;
}

void MicroWakeWord::ResetProbabilities() {
    std::fill(probabilities_.begin(), probabilities_.end(), 0);
    ignore_slices_ = -kMinSlicesBeforeDetection;
    peak_average_ = 0;
}

void MicroWakeWord::Reset() {
    if (frontend_ != nullptr) {
        FrontendReset(frontend_);
    }
    stride_step_ = 0;
    ResetProbabilities();
}

bool MicroWakeWord::Feed(const int16_t* samples, size_t count) {
    if (tflm_ == nullptr || tflm_->interpreter == nullptr || frontend_ == nullptr) {
        return false;
    }
    while (count > 0) {
        size_t read = 0;
        FrontendOutput out = FrontendProcessSamples(frontend_, samples, count, &read);
        samples += read;
        count -= read;
        if (out.size == kFeatureSize) {
            int8_t features[kFeatureSize];
            for (size_t i = 0; i < kFeatureSize; ++i) {
                // Frontend values (about 0..670) to the model's int8 input:
                // (value / 25.6 / 26.0) * 256 - 128, in integer math.
                int32_t v = (static_cast<int32_t>(out.values[i]) * 256 + 333) / 666 - 128;
                features[i] = static_cast<int8_t>(std::clamp<int32_t>(v, -128, 127));
            }
            if (ProcessFeatures(features)) {
                Reset();
                return true;
            }
        }
        if (read == 0) {
            break;
        }
    }
    return false;
}

bool MicroWakeWord::ProcessFeatures(const int8_t* features) {
    TfLiteTensor* input = tflm_->interpreter->input(0);
    memcpy(tflite::GetTensorData<int8_t>(input) + kFeatureSize * stride_step_, features,
           kFeatureSize);
    if (++stride_step_ < stride_) {
        return false;
    }
    stride_step_ = 0;

    const int64_t start = esp_timer_get_time();
    if (tflm_->interpreter->Invoke() != kTfLiteOk) {
        ESP_LOGW(TAG, "Model invoke failed");
        return false;
    }
    const int64_t now = esp_timer_get_time();
    invoke_us_ += now - start;
    ++invokes_;
    if (stats_start_us_ == 0) {
        stats_start_us_ = now;
    } else if (now - stats_start_us_ >= 60 * 1000000LL) {
        LogStats();
        stats_start_us_ = now;
    }

    probability_index_ = (probability_index_ + 1) % probabilities_.size();
    const uint8_t probability = tflm_->interpreter->output(0)->data.uint8[0];
    probabilities_[probability_index_] = probability;

    // After a reset the model needs time to settle: count slices (one per
    // 10 ms) spent below the cutoff before detections are allowed.
    if (probability < cutoff_) {
        ignore_slices_ = std::min(ignore_slices_ + static_cast<int>(stride_), 0);
    }
    if (ignore_slices_ < 0) {
        return false;
    }

    uint32_t sum = 0;
    for (uint8_t p : probabilities_) {
        sum += p;
    }
    const uint32_t average = sum / probabilities_.size();
    if (sum > static_cast<uint32_t>(cutoff_) * probabilities_.size()) {
        ESP_LOGI(TAG, "Heard '%s' (average %u%%, cutoff %u%%)", wake_word_.c_str(),
                 (unsigned)(average * 100 / 255), (unsigned)(cutoff_ * 100 / 255));
        return true;
    }

    // Near misses: log the peak once the average falls back, so the cutoff
    // can be tuned from the serial log.
    if (average * 2 >= cutoff_) {
        peak_average_ = std::max(peak_average_, average);
    } else if (peak_average_ != 0) {
        ESP_LOGI(TAG, "Almost heard '%s' (peak %u%%, cutoff %u%%)", wake_word_.c_str(),
                 (unsigned)(peak_average_ * 100 / 255), (unsigned)(cutoff_ * 100 / 255));
        peak_average_ = 0;
    }
    return false;
}

void MicroWakeWord::LogStats() {
    if (invokes_ == 0) {
        return;
    }
    // One invoke per 30 ms of audio: the share of real time spent in it.
    ESP_LOGI(TAG, "Model invoke: %u us average, %u%% of real time",
             (unsigned)(invoke_us_ / invokes_),
             (unsigned)(invoke_us_ * 100 / (static_cast<int64_t>(invokes_) * 10000 * stride_)));
    invoke_us_ = 0;
    invokes_ = 0;
}
