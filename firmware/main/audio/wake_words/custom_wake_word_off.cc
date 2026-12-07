// CaccaGotchi: built instead of custom_wake_word.cc when our own wake word
// (CONFIG_CACCAGOTCHI_MICRO_WAKE_WORD) is on. Our builds pack no MultiNet
// model, so the MultiNet detector never starts; leaving it out drops the
// unused MultiNet library (~40 KB) from the app.
#include "custom_wake_word.h"

CustomWakeWord::CustomWakeWord() = default;
CustomWakeWord::~CustomWakeWord() = default;

bool CustomWakeWord::Initialize(AudioCodec*, srmodel_list_t*) { return false; }
void CustomWakeWord::Feed(const std::vector<int16_t>&) {}
void CustomWakeWord::FeedMono(const int16_t*, size_t) {}
void CustomWakeWord::OnWakeWordDetected(std::function<void(const std::string&)> callback) {
    wake_word_detected_callback_ = std::move(callback);
}
void CustomWakeWord::Start() {}
void CustomWakeWord::Stop() {}
size_t CustomWakeWord::GetFeedSize() { return 0; }
void CustomWakeWord::EncodeWakeWordData() {}
bool CustomWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    opus.clear();
    return false;
}
std::vector<std::string> CustomWakeWord::GetWakeWords() const { return {}; }
