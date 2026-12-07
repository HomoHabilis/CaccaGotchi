// CaccaGotchi simulator: the firmware's wake word detector
// (firmware/main/audio/wake_words/micro_wake_word.cc, unchanged) compiled to
// WebAssembly, so the model can be tried with a browser microphone.
// Native builds add a small command line test: mww_sim model.tflite audio.raw
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "micro_wake_word.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#else
#define EMSCRIPTEN_KEEPALIVE
#endif

static MicroWakeWord* detector;
static std::vector<uint8_t> model_data;
static uint32_t peak;

extern "C" {

EMSCRIPTEN_KEEPALIVE void* mww_alloc(size_t size) { return malloc(size); }

// model: .tflite bytes (copied); cutoff_pct and window as in the firmware's Kconfig.
EMSCRIPTEN_KEEPALIVE int mww_init(const uint8_t* model, size_t size, int cutoff_pct, int window) {
    delete detector;
    model_data.assign(model, model + size);
    detector = new MicroWakeWord();
    MicroWakeWord::Model m = {model_data.data(), model_data.size(), "Ciao CaccaGotchi", 30000,
                              static_cast<uint8_t>(cutoff_pct * 255 / 100),
                              static_cast<size_t>(window)};
    if (!detector->Initialize(m)) {
        delete detector;
        detector = nullptr;
        return 0;
    }
    return 1;
}

// 16 kHz mono samples. Returns 1 when the wake word was heard.
EMSCRIPTEN_KEEPALIVE int mww_feed(const int16_t* samples, size_t count) {
    if (detector == nullptr) return 0;
    const bool heard = detector->Feed(samples, count);
    if (detector->last_probability() > peak) peak = detector->last_probability();
    return heard ? 1 : 0;
}

// Highest model output (0..255) since the last call.
EMSCRIPTEN_KEEPALIVE int mww_take_peak(void) {
    const int p = static_cast<int>(peak);
    peak = 0;
    return p;
}

EMSCRIPTEN_KEEPALIVE void mww_reset(void) {
    if (detector != nullptr) detector->Reset();
}

}  // extern "C"

#ifndef __EMSCRIPTEN__
static std::vector<uint8_t> read_file(const char* path) {
    std::vector<uint8_t> data;
    FILE* f = fopen(path, "rb");
    if (f == nullptr) return data;
    uint8_t buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    return data;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s model.tflite audio.raw (16 kHz mono s16le) [cutoff%%]\n", argv[0]);
        return 2;
    }
    auto model = read_file(argv[1]);
    auto audio = read_file(argv[2]);
    if (!mww_init(model.data(), model.size(), argc > 3 ? atoi(argv[3]) : 97, 5)) return 1;
    const auto* s = reinterpret_cast<const int16_t*>(audio.data());
    const size_t n = audio.size() / 2;
    int detections = 0;
    for (size_t i = 0; i + 512 <= n; i += 512) {  // AFE-sized chunks, as on the board
        if (mww_feed(s + i, 512)) {
            printf("heard at %.2f s\n", i / 16000.0);
            ++detections;
        }
    }
    printf("%d detection(s), peak %d/255\n", detections, mww_take_peak());
    return 0;
}
#endif
