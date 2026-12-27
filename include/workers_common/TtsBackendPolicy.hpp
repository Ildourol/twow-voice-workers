#pragma once

#ifndef TWOW_VOICE_TTS_BACKEND_POLICY_HPP
#define TWOW_VOICE_TTS_BACKEND_POLICY_HPP

// Pure C++14 multi-backend TTS policy, cache, CLI, TTL expiry, pitch, and metadata
// helpers shared by twow-voice-tts and standalone unit tests (zero external deps).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <list>
#include <string>
#include <unordered_map>
#include <vector>

namespace twow_voice {
namespace worker {

enum class TtsBackend : std::uint8_t {
    Auto   = 0,
    Pocket = 1,
    Vits   = 2
};

inline const char* TtsBackendName(TtsBackend b) {
    switch (b) {
        case TtsBackend::Pocket: return "pocket";
        case TtsBackend::Vits:   return "vits";
        case TtsBackend::Auto:
        default:                 return "auto";
    }
}

inline bool ParseBackendArg(const std::string& raw, TtsBackend& out) {
    std::string s = raw;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
    }
    if (s == "auto")   { out = TtsBackend::Auto;   return true; }
    if (s == "pocket") { out = TtsBackend::Pocket; return true; }
    if (s == "vits" || s == "piper") { out = TtsBackend::Vits; return true; }
    return false;
}

// Deterministic backend selection from directory contents.
// Returns Auto if neither valid model layout is present.
inline TtsBackend DetectBackendFromFiles(TtsBackend requested,
                                         bool hasLmFlow,
                                         bool hasModelOnnx,
                                         bool hasTokensTxt) {
    if (requested == TtsBackend::Pocket) {
        return hasLmFlow ? TtsBackend::Pocket : TtsBackend::Auto;
    }
    if (requested == TtsBackend::Vits) {
        return (hasModelOnnx && hasTokensTxt) ? TtsBackend::Vits : TtsBackend::Auto;
    }
    if (hasLmFlow) return TtsBackend::Pocket;
    if (hasModelOnnx && hasTokensTxt) return TtsBackend::Vits;
    return TtsBackend::Auto;
}

// Splits "--opt=value" into optName="--opt", hasInline=true, inlineVal="value".
// Leaves "--opt" as optName="--opt", hasInline=false.
inline void SplitCliOption(const std::string& arg,
                           std::string& optName,
                           bool& hasInline,
                           std::string& inlineVal) {
    const std::size_t eq = arg.find('=');
    if (eq != std::string::npos && arg.size() >= 2 && arg[0] == '-' && arg[1] == '-') {
        optName = arg.substr(0, eq);
        hasInline = true;
        inlineVal = arg.substr(eq + 1);
    } else {
        optName = arg;
        hasInline = false;
        inlineVal.clear();
    }
}

// Parses "vits:<model_id>:<sid>" where model_id matches [a-zA-Z0-9_-]{1,32}
// and sid is a non-negative integer <= 65535.
inline bool ParseVitsVoiceKey(const std::string& voiceKey,
                              std::string& modelIdOut,
                              int& sidOut) {
    modelIdOut.clear();
    sidOut = 0;
    const std::string prefix = "vits:";
    if (voiceKey.size() <= prefix.size() || voiceKey.size() > 64) return false;
    if (voiceKey.compare(0, prefix.size(), prefix) != 0) return false;
    const std::size_t restStart = prefix.size();
    const std::size_t secondColon = voiceKey.find(':', restStart);
    if (secondColon == std::string::npos) return false;
    const std::string modelId = voiceKey.substr(restStart, secondColon - restStart);
    const std::string sidStr = voiceKey.substr(secondColon + 1);
    if (modelId.empty() || modelId.size() > 32) return false;
    for (std::size_t i = 0; i < modelId.size(); ++i) {
        const char c = modelId[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    if (sidStr.empty() || sidStr.size() > 5) return false;
    int sid = 0;
    for (std::size_t i = 0; i < sidStr.size(); ++i) {
        if (sidStr[i] < '0' || sidStr[i] > '9') return false;
        sid = sid * 10 + static_cast<int>(sidStr[i] - '0');
    }
    if (sid > 65535) return false;
    modelIdOut = modelId;
    sidOut = sid;
    return true;
}

// Collision-resistant cache key incorporating backend, model identity, speaker ID,
// reference clip path, language, speed bits, pitch bits, and normalized text.
inline std::string MakeVersionedPcmCacheKey(TtsBackend backend,
                                            const std::string& modelId,
                                            int sid,
                                            const std::string& refPath,
                                            const std::string& lang,
                                            float speed,
                                            float pitchSemitones,
                                            const std::string& text) {
    static_assert(sizeof(float) == sizeof(std::uint32_t), "float must be 32-bit");
    std::uint32_t speedBits = 0;
    std::uint32_t pitchBits = 0;
    std::memcpy(&speedBits, &speed, sizeof(speedBits));
    std::memcpy(&pitchBits, &pitchSemitones, sizeof(pitchBits));
    std::string key;
    key.reserve(modelId.size() + refPath.size() + lang.size() + text.size() + 64);
    key += TtsBackendName(backend);
    key.push_back('\x1f');
    key += modelId;
    key.push_back('\x1f');
    key += std::to_string(sid);
    key.push_back('\x1f');
    key += refPath;
    key.push_back('\x1f');
    key += lang;
    key.push_back('\x1f');
    key += std::to_string(speedBits);
    key.push_back('\x1f');
    key += std::to_string(pitchBits);
    key.push_back('\x1f');
    key += text;
    return key;
}

// Relative TTL check: SpeakPayload.expiryMs is a relative TTL in milliseconds
// (e.g. kDefaultUtteranceExpiryMs = 15000, host config 5000..60000), NOT Unix epoch.
// ttlMs == 0 disables expiry checking.
inline bool IsTtlExpired(std::uint32_t ttlMs, std::uint64_t elapsedMs) {
    return ttlMs > 0u && elapsedMs >= static_cast<std::uint64_t>(ttlMs);
}

// Pitch ratio clamped to [-6, +6] semitones: 2^(st/12).
inline float ComputePitchShiftRatio(float semitones) {
    if (!std::isfinite(semitones)) return 1.0f;
    if (semitones < -6.0f) semitones = -6.0f;
    if (semitones > 6.0f) semitones = 6.0f;
    return std::pow(2.0f, semitones / 12.0f);
}

// Linear-interpolation pitch resampler (when paired with synthesis at speed/shift).
inline void ApplyPitchResample(const std::vector<float>& in,
                               float shift,
                               std::vector<float>& out) {
    out.clear();
    if (in.empty()) return;
    if (!std::isfinite(shift) || shift <= 0.0f || std::fabs(shift - 1.0f) < 1e-4f) {
        out = in;
        return;
    }
    const std::size_t outLen = std::max<std::size_t>(
        1u, static_cast<std::size_t>(static_cast<double>(in.size()) / static_cast<double>(shift) + 0.5));
    out.resize(outLen);
    for (std::size_t i = 0; i < outLen; ++i) {
        const double pos = static_cast<double>(i) * static_cast<double>(shift);
        std::size_t idx = static_cast<std::size_t>(pos);
        if (idx >= in.size()) idx = in.size() - 1u;
        const double frac = pos - static_cast<double>(idx);
        const float a = in[idx];
        const float b = (idx + 1u < in.size()) ? in[idx + 1u] : a;
        out[i] = static_cast<float>(static_cast<double>(a) +
                                    (static_cast<double>(b) - static_cast<double>(a)) * frac);
    }
}

// Reusable byte-bounded LRU cache with hit/miss/eviction counters.
template <typename Key, typename Value>
class ByteLruCache {
public:
    explicit ByteLruCache(std::size_t maxBytes)
        : maxBytes_(maxBytes), bytes_(0), hits_(0), misses_(0), evictions_(0) {}

    bool Enabled() const { return maxBytes_ > 0; }
    std::size_t Bytes() const { return bytes_; }
    std::size_t MaxBytes() const { return maxBytes_; }
    std::size_t Size() const { return map_.size(); }
    std::uint64_t Hits() const { return hits_; }
    std::uint64_t Misses() const { return misses_; }
    std::uint64_t Evictions() const { return evictions_; }

    bool Get(const Key& key, Value& out) {
        typename std::unordered_map<Key, Entry>::iterator it = map_.find(key);
        if (it == map_.end()) {
            ++misses_;
            return false;
        }
        ++hits_;
        lru_.splice(lru_.begin(), lru_, it->second.it);
        out = it->second.value;
        return true;
    }

    bool Put(const Key& key, const Value& value, std::size_t entryBytes) {
        if (maxBytes_ == 0 || entryBytes == 0 || entryBytes > maxBytes_) return false;
        typename std::unordered_map<Key, Entry>::iterator existing = map_.find(key);
        if (existing != map_.end()) {
            bytes_ -= existing->second.bytes;
            lru_.erase(existing->second.it);
            map_.erase(existing);
        }
        while (bytes_ + entryBytes > maxBytes_ && !lru_.empty()) {
            const Key oldest = lru_.back();
            lru_.pop_back();
            typename std::unordered_map<Key, Entry>::iterator oit = map_.find(oldest);
            if (oit != map_.end()) {
                bytes_ -= oit->second.bytes;
                map_.erase(oit);
                ++evictions_;
            }
        }
        lru_.push_front(key);
        Entry e;
        e.value = value;
        e.bytes = entryBytes;
        e.it = lru_.begin();
        map_[key] = e;
        bytes_ += entryBytes;
        return true;
    }

private:
    struct Entry {
        Value value;
        std::size_t bytes;
        typename std::list<Key>::iterator it;
    };
    std::size_t maxBytes_;
    std::size_t bytes_;
    std::uint64_t hits_;
    std::uint64_t misses_;
    std::uint64_t evictions_;
    std::list<Key> lru_;
    std::unordered_map<Key, Entry> map_;
};

// Lightweight voice.json metadata extracted without loading ONNX weights or pulling a JSON lib.
struct VitsVoiceMetadata {
    int sampleRate = 22050;
    int speakerCount = 1;
    bool hasEspeak = false;
    std::string espeakVoice;
    float noiseScale = 0.6f;
    float noiseW = 0.65f;
    float lengthScale = 1.0f;
};

inline bool JsonFindFieldValuePos(const std::string& json,
                                  const char* key,
                                  std::size_t& outPos) {
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t pos = json.find(needle);
    while (pos != std::string::npos) {
        std::size_t i = pos + needle.size();
        while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
        if (i < json.size() && json[i] == ':') {
            ++i;
            while (i < json.size() && (json[i] == ' ' || json[i] == '\t' || json[i] == '\r' || json[i] == '\n')) ++i;
            outPos = i;
            return true;
        }
        pos = json.find(needle, pos + needle.size());
    }
    return false;
}

inline bool JsonExtractString(const std::string& json, const char* key, std::string& out) {
    std::size_t pos = 0;
    if (!JsonFindFieldValuePos(json, key, pos)) return false;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < json.size() && json[pos] != '"') {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            ++pos;
            val.push_back(json[pos]);
        } else {
            val.push_back(json[pos]);
        }
        ++pos;
    }
    if (pos >= json.size() || json[pos] != '"') return false;
    out = val;
    return true;
}

inline bool JsonExtractNumber(const std::string& json, const char* key, double& out) {
    std::size_t pos = 0;
    if (!JsonFindFieldValuePos(json, key, pos)) return false;
    std::size_t end = pos;
    while (end < json.size()) {
        const char c = json[end];
        if ((c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
            ++end;
        } else {
            break;
        }
    }
    if (end == pos) return false;
    if (end < json.size()) {
        const char d = json[end];
        if (d != ',' && d != '}' && d != ']' && d != ' ' && d != '\t' && d != '\r' && d != '\n') {
            return false;
        }
    }
    const std::string numStr = json.substr(pos, end - pos);
    char* parseEnd = nullptr;
    const double v = std::strtod(numStr.c_str(), &parseEnd);
    if (parseEnd == nullptr || parseEnd != numStr.c_str() + numStr.size() || !std::isfinite(v)) {
        return false;
    }
    out = v;
    return true;
}

inline bool ParseVoiceJsonMetadata(const std::string& json, VitsVoiceMetadata& out) {
    if (json.empty() || json.size() > 65536u) return false;
    VitsVoiceMetadata tmp;
    int seenFields = 0;
    double n = 0.0;
    if (JsonExtractNumber(json, "sample_rate", n)) {
        if (n < 8000.0 || n > 96000.0) return false;
        tmp.sampleRate = static_cast<int>(n + 0.5);
        ++seenFields;
    }
    if (JsonExtractNumber(json, "n_speakers", n)) {
        if (n < 1.0 || n > 4096.0) return false;
        tmp.speakerCount = static_cast<int>(n + 0.5);
        ++seenFields;
    }
    if (JsonExtractNumber(json, "has_espeak", n)) {
        tmp.hasEspeak = (n > 0.5);
        ++seenFields;
    }
    if (JsonExtractString(json, "voice", tmp.espeakVoice)) {
        ++seenFields;
    }
    if (JsonExtractNumber(json, "noise_scale", n) && n >= 0.0 && n <= 2.0) {
        tmp.noiseScale = static_cast<float>(n);
    }
    if (JsonExtractNumber(json, "noise_w", n) && n >= 0.0 && n <= 2.0) {
        tmp.noiseW = static_cast<float>(n);
    }
    if (JsonExtractNumber(json, "length_scale", n) && n >= 0.25 && n <= 4.0) {
        tmp.lengthScale = static_cast<float>(n);
    }
    if (seenFields == 0) return false;
    out = tmp;
    return true;
}

inline bool IsSafeVitsModelId(const std::string& modelId) {
    if (modelId.empty() || modelId.size() > 32u) return false;
    for (std::size_t i = 0; i < modelId.size(); ++i) {
        const char c = modelId[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Maps WoW race id/name + SpeakPayload sex (1=male, 2=female) to a VITS pack prefix.
inline std::string MapRaceToVitsPrefix(const std::string& race) {
    if (race.empty()) return std::string("human");
    std::string low;
    low.reserve(race.size());
    for (std::size_t i = 0; i < race.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(race[i]);
        if (c >= 'A' && c <= 'Z') {
            low.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if (c != ' ' && c != '-' && c != '_') {
            low.push_back(static_cast<char>(c));
        }
    }
    if (low == "1" || low == "human") return "human";
    if (low == "2" || low == "orc") return "orc";
    if (low == "3" || low == "dwarf") return "dwarf";
    if (low == "4" || low == "nightelf") return "nightelf";
    if (low == "5" || low == "undead" || low == "scourge" || low == "forsaken") return "undead";
    if (low == "6" || low == "tauren") return "tauren";
    if (low == "7" || low == "gnome") return "gnome";
    if (low == "8" || low == "troll") return "troll";
    if (low == "9" || low == "goblin") return "goblin";
    if (low == "10" || low == "bloodelf" || low == "highelf") return "bloodelf";
    if (low == "11" || low == "draenei") return "draenei";
    if (low == "worgen") return "worgen";
    if (low == "pandaren") return "pandaren";
    if (low == "voidelf") return "voidelf";
    if (low == "nightborne") return "nightborne";
    if (low == "vulpera") return "vulpera";
    if (low == "zandalari") return "zandalari";
    if (low == "kultiran") return "kultiran";
    if (low == "darkiron") return "darkiron";
    if (low == "dracthyr") return "dracthyr";
    if (low == "mechagnome") return "mechagnome";
    if (low == "earthen") return "earthen";
    if (low == "skyborne") return "skyborne";
    if (low == "murloc") return "murloc";
    return "human";
}

// Selects the best matching modelId present in availableIds (sorted vector).
inline std::string MapRaceSexToVitsModelId(const std::string& race,
                                           std::uint8_t sex,
                                           const std::vector<std::string>& availableIds) {
    if (availableIds.empty()) return std::string();
    const std::string prefix = MapRaceToVitsPrefix(race);
    const std::string gender = (sex == 2u) ? "female" : "male";
    const std::string altGender = (sex == 2u) ? "male" : "female";
    const std::string candidates[5] = {
        prefix + "_" + gender,
        prefix,
        prefix + "_" + altGender,
        std::string("human_") + gender,
        std::string("human_male")
    };
    for (std::size_t c = 0; c < 5u; ++c) {
        for (std::size_t i = 0; i < availableIds.size(); ++i) {
            if (availableIds[i] == candidates[c]) return availableIds[i];
        }
    }
    return availableIds[0];
}

// Deterministic FNV-1a pick so each named speaker consistently keeps the same speaker id.
inline int PickDeterministicVitsSpeakerId(const std::string& speakerName, int speakerCount) {
    if (speakerCount <= 1 || speakerName.empty()) return 0;
    std::uint32_t h = 2166136261u;
    for (std::size_t i = 0; i < speakerName.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(speakerName[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        h ^= static_cast<std::uint32_t>(c);
        h *= 16777619u;
    }
    return static_cast<int>(h % static_cast<std::uint32_t>(speakerCount));
}

} // namespace worker
} // namespace twow_voice

#endif // TWOW_VOICE_TTS_BACKEND_POLICY_HPP
