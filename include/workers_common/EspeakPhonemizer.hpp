// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#ifndef TWOW_VOICE_ESPEAK_PHONEMIZER_HPP
#define TWOW_VOICE_ESPEAK_PHONEMIZER_HPP

// Pure C++14 UTF-8 / IPA phoneme buffer helpers + optional GPL-3.0 libespeak-ng
// direct C API bridge (enabled only in twow-voice-tts with -DTWOW_ENABLE_ESPEAK_NG=ON).
//
// Zero shell execution, zero audio device I/O, zero network I/O.
// Supplies SherpaOnnxGenerationConfig.{phoneme_codepoints, phoneme_codepoints_lens,
// phoneme_codepoints_num_sentences} required by sherpa-onnx v2.0.4 (which ignores
// vits.data_dir since v2.0.0).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#ifdef TWOW_USE_ESPEAK_NG
#  include <espeak-ng/speak_lib.h>
#endif

namespace twow_voice {
namespace worker {

// Strict voice allowlist for espeak-ng voice names (e.g. "en-us", "en-gb-scotland", "es").
inline bool IsSafeEspeakVoice(const std::string& voice) {
    if (voice.empty() || voice.size() > 32u) return false;
    for (std::size_t i = 0; i < voice.size(); ++i) {
        const char c = voice[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_';
        if (!ok) return false;
    }
    return true;
}

// Strict UTF-8 decoder to Unicode codepoints (rejects overlongs, surrogates, invalid bytes).
inline bool Utf8ToCodepoints(const std::string& utf8, std::vector<std::int32_t>& out) {
    out.clear();
    out.reserve(utf8.size());
    std::size_t i = 0;
    while (i < utf8.size()) {
        const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
        std::uint32_t cp = 0;
        std::size_t len = 0;
        if (b0 < 0x80u) {
            cp = b0;
            len = 1u;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            cp = b0 & 0x1Fu;
            len = 2u;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            cp = b0 & 0x0Fu;
            len = 3u;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            cp = b0 & 0x07u;
            len = 4u;
        } else {
            return false;
        }
        if (i + len > utf8.size()) return false;
        for (std::size_t k = 1u; k < len; ++k) {
            const unsigned char bk = static_cast<unsigned char>(utf8[i + k]);
            if ((bk & 0xC0u) != 0x80u) return false;
            cp = (cp << 6) | (bk & 0x3Fu);
        }
        if ((len == 2u && cp < 0x80u) ||
            (len == 3u && cp < 0x800u) ||
            (len == 4u && cp < 0x10000u) ||
            cp > 0x10FFFFu ||
            (cp >= 0xD800u && cp <= 0xDFFFu)) {
            return false;
        }
        out.push_back(static_cast<std::int32_t>(cp));
        i += len;
    }
    return true;
}

// Splits text into short natural sentences for Piper/VITS pacing (keeps punctuation).
inline std::vector<std::string> SplitSentencesUtf8(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r' || c == '\n') {
            std::size_t s = 0;
            while (s < cur.size() && cur[s] == ' ') ++s;
            std::size_t e = cur.size();
            while (e > s && cur[e - 1u] == ' ') --e;
            if (e > s) out.push_back(cur.substr(s, e - s));
            cur.clear();
            continue;
        }
        cur.push_back(c);
        if (c == '.' || c == '!' || c == '?') {
            const bool atEnd = (i + 1u == text.size()) || (text[i + 1u] == ' ') ||
                               (text[i + 1u] == '\n') || (text[i + 1u] == '\r');
            if (atEnd) {
                std::size_t s = 0;
                while (s < cur.size() && cur[s] == ' ') ++s;
                std::size_t e = cur.size();
                while (e > s && cur[e - 1u] == ' ') --e;
                if (e > s) out.push_back(cur.substr(s, e - s));
                cur.clear();
            }
        }
    }
    std::size_t s = 0;
    while (s < cur.size() && cur[s] == ' ') ++s;
    std::size_t e = cur.size();
    while (e > s && cur[e - 1u] == ' ') --e;
    if (e > s) out.push_back(cur.substr(s, e - s));
    return out;
}

// Flattens per-sentence IPA UTF-8 strings into SherpaOnnxGenerationConfig buffers.
// Returns false if no non-empty valid sentence was produced.
inline bool BuildEspeakPhonemeBuffer(const std::vector<std::string>& ipaSentences,
                                     std::vector<std::int32_t>& outCodepoints,
                                     std::vector<std::int32_t>& outLens) {
    outCodepoints.clear();
    outLens.clear();
    std::vector<std::int32_t> cp;
    for (std::size_t i = 0; i < ipaSentences.size(); ++i) {
        if (ipaSentences[i].empty()) continue;
        if (!Utf8ToCodepoints(ipaSentences[i], cp) || cp.empty()) continue;
        outCodepoints.insert(outCodepoints.end(), cp.begin(), cp.end());
        outLens.push_back(static_cast<std::int32_t>(cp.size()));
    }
    return !outLens.empty() && !outCodepoints.empty();
}

// Headless GPL-3.0 libespeak-ng bridge (no audio output, no shell calls).
// Safe to call sequentially inside the single-threaded twow-voice-tts worker.
class EspeakPhonemizer {
public:
    EspeakPhonemizer() : ready_(false) {}

    bool Initialize(const std::string& dataDir, const std::string& voiceName, std::string& err) {
        err.clear();
        ready_ = false;
        const std::string voice = voiceName.empty() ? std::string("en-us") : voiceName;
        if (!IsSafeEspeakVoice(voice)) {
            err = "invalid espeak-ng voice name";
            return false;
        }
#ifdef TWOW_USE_ESPEAK_NG
        const char* dataPath = dataDir.empty() ? nullptr : dataDir.c_str();
        // AUDIO_OUTPUT_SYNCHRONOUS performs zero hardware audio I/O; DONT_EXIT lets us emit TWV1 Fatal.
        const int sr = espeak_Initialize(AUDIO_OUTPUT_SYNCHRONOUS, 0, dataPath, espeakINITIALIZE_DONT_EXIT);
        if (sr <= 0) {
            err = "espeak_Initialize failed (check --espeak-data path or espeak-ng-data install)";
            return false;
        }
        if (espeak_SetVoiceByName(voice.c_str()) != EE_OK) {
            err = "espeak_SetVoiceByName failed for voice: " + voice;
            return false;
        }
        voice_ = voice;
        ready_ = true;
        return true;
#else
        (void)dataDir;
        err = "twow-voice-tts was built without -DTWOW_ENABLE_ESPEAK_NG=ON";
        return false;
#endif
    }

    bool IsReady() const { return ready_; }

    bool SetVoice(const std::string& voiceName, std::string& err) {
        err.clear();
        if (!ready_) {
            err = "espeak-ng phonemizer is not initialized";
            return false;
        }
        const std::string voice = voiceName.empty() ? std::string("en-us") : voiceName;
        if (!IsSafeEspeakVoice(voice)) {
            err = "invalid espeak-ng voice name";
            return false;
        }
        if (voice_ == voice) {
            return true;
        }
#ifdef TWOW_USE_ESPEAK_NG
        if (espeak_SetVoiceByName(voice.c_str()) != EE_OK) {
            err = "espeak_SetVoiceByName failed for voice: " + voice;
            return false;
        }
        voice_ = voice;
        return true;
#else
        err = "twow-voice-tts was built without -DTWOW_ENABLE_ESPEAK_NG=ON";
        return false;
#endif
    }

    bool PhonemizeToSherpa(const std::string& text,
                           std::vector<std::int32_t>& outCodepoints,
                           std::vector<std::int32_t>& outLens,
                           std::string& err) const {
        err.clear();
        outCodepoints.clear();
        outLens.clear();
        if (!ready_) {
            err = "espeak-ng phonemizer is not initialized";
            return false;
        }
#ifdef TWOW_USE_ESPEAK_NG
        const std::vector<std::string> sentences = SplitSentencesUtf8(text);
        if (sentences.empty()) {
            err = "no speakable sentences";
            return false;
        }
        std::vector<std::string> ipaList;
        ipaList.reserve(sentences.size());
        for (std::size_t i = 0; i < sentences.size(); ++i) {
            const void* ptr = sentences[i].c_str();
            std::string sentenceIpa;
            // espeakCHARS_UTF8=1, phonemeMode=0x02 (IPA with stress markers matching Piper tokens)
            while (ptr != nullptr) {
                const char* ph = espeak_TextToPhonemes(&ptr, espeakCHARS_UTF8, 0x02);
                if (ph == nullptr) break;
                if (!sentenceIpa.empty()) sentenceIpa.push_back(' ');
                sentenceIpa += ph;
            }
            if (!sentenceIpa.empty()) {
                ipaList.push_back(sentenceIpa);
            }
        }
        if (!BuildEspeakPhonemeBuffer(ipaList, outCodepoints, outLens)) {
            err = "espeak-ng produced no valid phoneme codepoints";
            return false;
        }
        return true;
#else
        (void)text;
        err = "twow-voice-tts was built without -DTWOW_ENABLE_ESPEAK_NG=ON";
        return false;
#endif
    }

private:
    bool ready_;
    std::string voice_;
};

} // namespace worker
} // namespace twow_voice

#endif // TWOW_VOICE_ESPEAK_PHONEMIZER_HPP
