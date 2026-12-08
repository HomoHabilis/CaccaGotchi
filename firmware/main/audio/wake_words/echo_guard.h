// CaccaGotchi: which of the pet's own sentences could wake it up.
//
// The board has no echo cancellation (the ES8311 gives no playback
// reference), so the microphone hears everything the pet says. Our wake word
// stays on while the pet speaks, so the owner can interrupt it by voice, but a
// detection is ignored while the pet is saying something that sounds like the
// wake word: the server sends each sentence's text (tts sentence_start) before
// its audio, so the firmware knows in advance. The model also fires on
// "Ciao Cacca" and "CaccaGotchi" alone, so any "cacc..." word (cacca,
// cacche, caccona...) counts.
#ifndef CACCAGOTCHI_ECHO_GUARD_H
#define CACCAGOTCHI_ECHO_GUARD_H

#include <cstddef>
#include <cstring>

namespace caccagotchi {

inline bool SentenceSoundsLikeWakeWord(const char* text) {
    if (text == nullptr) return false;
    // ASCII-only lowercase copy is enough: the words we look for are ASCII.
    static const char* const kRisky[] = {"cacc", "gotchi", "gocci", "gochi", "kaka"};
    const size_t n = strlen(text);
    for (const char* word : kRisky) {
        const size_t m = strlen(word);
        for (size_t i = 0; i + m <= n; ++i) {
            size_t j = 0;
            for (; j < m; ++j) {
                char c = text[i + j];
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                if (c != word[j]) break;
            }
            if (j == m) return true;
        }
    }
    return false;
}

}  // namespace caccagotchi

#endif  // CACCAGOTCHI_ECHO_GUARD_H
