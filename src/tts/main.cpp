// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * twow-voice-tts - isolated offline PocketTTS worker for twow-voice.
 * Copyright (C) 2026 TwowVoice contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 *
 * This worker is a GPL-3.0 isolated subprocess. It performs zero network I/O,
 * never logs spoken text, and communicates exclusively with the audio host
 * over the TWV1 framed binary stdin/stdout pipe protocol.
 */

#include <sherpa-onnx/c-api/c-api.h>
#include "workers_common/EspeakPhonemizer.hpp"
#include "workers_common/TtsBackendPolicy.hpp"
#include "workers_common/WorkerIpc.hpp"

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_DEVICE_IO
#define MA_NO_ENGINE
#define MA_NO_NODE_GRAPH
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_GENERATION
#include "miniaudio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <list>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

namespace {

namespace worker = twow_voice::worker;
namespace ipc = twow_voice::ipc;

const std::size_t kMaxReferenceSeconds = 10;
const std::size_t kRefCacheMaxEntries = 32;
const float kMinSpeed = 0.65f;
const float kMaxSpeed = 1.35f;
const char kGenerationExtra[] = "{\"max_reference_audio_len\": 10.0, \"seed\": 42}";

// ---------------------------------------------------------------- CLI helpers

void PrintUsage() {
    std::printf(
        "twow-voice-tts - isolated offline multi-backend TTS worker (VITS/Piper default, PocketTTS optional)\n"
        "\n"
        "Usage:\n"
        "  twow-voice-tts [options]\n"
        "\n"
        "Options:\n"
        "  --model <dir>         Directory containing model files (PocketTTS or VITS/Piper)\n"
        "  --backend <name>      Backend selection: vits (default), pocket, or auto\n"
        "  --espeak-data <dir>   Optional espeak-ng-data directory for Piper/VITS models\n"
        "  --addon-root <dir>    Addon root holding voices/*.mp3 reference clips (PocketTTS)\n"
        "  --threads <n>         ONNX Runtime threads (default 1, clamped 1..2)\n"
        "  --cache-mb <n>        In-process PCM cache size in MiB (default 64, 0 disables, max 512)\n"
        "  --model-cache-mb <n>  LRU model cache MiB for VITS multi-model packs (default 1024, 128..8192)\n"
        "  --handshake-only      Validate Hello, reply Ready and handle Quit without loading ONNX\n"
        "  --help                Show this help text\n"
        "\n"
        "Both '--name value' and '--name=value' forms are accepted.\n");
}

bool ParseIntStrict(const std::string& s, long& out) {
    if (s.empty() || s.size() > 12) return false;
    std::size_t i = 0;
    bool negative = false;
    if (s[0] == '+' || s[0] == '-') {
        negative = (s[0] == '-');
        i = 1;
        if (i >= s.size()) return false;
    }
    long value = 0;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        value = value * 10 + static_cast<long>(s[i] - '0');
    }
    out = negative ? -value : value;
    return true;
}

// ---------------------------------------------------------------- path helpers

std::string NormalizeDir(const std::string& input) {
    std::string s = input;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\') s[i] = '/';
    }
    while (s.size() > 1 && s[s.size() - 1] == '/') s.pop_back();
    return s;
}

std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    if (name.empty()) return dir;
    const char last = dir[dir.size() - 1];
    if (last == '/' || last == '\\') return dir + name;
    return dir + "/" + name;
}

bool LstatEntry(const std::string& path, bool& isSymlink, bool& isDir, bool& isRegular) {
    isSymlink = false;
    isDir = false;
    isRegular = false;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesA(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return false;
    isSymlink = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
    isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    isRegular = (!isDir) && (!isSymlink);
    return true;
#else
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) return false;
    isSymlink = S_ISLNK(st.st_mode);
    isDir = S_ISDIR(st.st_mode);
    isRegular = S_ISREG(st.st_mode);
    return true;
#endif
}

bool FileExistsRegular(const std::string& path) {
    if (path.empty()) return false;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool IsRealDirectory(const std::string& path) {
    if (path.empty()) return false;
    bool symlink = false;
    bool isDir = false;
    bool isRegular = false;
    if (!LstatEntry(path, symlink, isDir, isRegular)) return false;
    return isDir && !symlink;
}

// Checks every path component below root for symlinks/reparse points and requires the
// final component to be a regular non-symlink file. relPath is '/'-separated.
bool SafeRegularFileUnderRoot(const std::string& rootNorm,
                              const std::string& relPath,
                              std::string& outFullPath) {
    outFullPath.clear();
    if (rootNorm.empty() || relPath.empty()) return false;
    std::string acc = rootNorm;
    std::size_t start = 0;
    while (start <= relPath.size()) {
        std::size_t slash = relPath.find('/', start);
        if (slash == std::string::npos) slash = relPath.size();
        const std::string seg = relPath.substr(start, slash - start);
        if (seg.empty() || seg == "." || seg == "..") return false;
        if (acc.empty() || (acc[acc.size() - 1] != '/' && acc[acc.size() - 1] != '\\')) {
            acc.push_back('/');
        }
        acc += seg;
        bool isSymlink = false;
        bool isDir = false;
        bool isRegular = false;
        if (!LstatEntry(acc, isSymlink, isDir, isRegular)) return false;
        if (isSymlink) return false;
        const bool last = (slash == relPath.size());
        if (last) {
            if (!isRegular) return false;
            outFullPath = acc;
            return true;
        }
        if (!isDir) return false;
        start = slash + 1;
    }
    return false;
}

// ---------------------------------------------------------------- clip index

void ScanDirectoryClips(const std::string& dir,
                        std::unordered_map<std::string, std::string>& outByLowerName) {
    if (dir.empty()) return;
#ifdef _WIN32
    const std::string pattern = JoinPath(dir, "*");
    WIN32_FIND_DATAA fd;
    std::memset(&fd, 0, sizeof(fd));
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        // Skip symlinks and reparse points/junctions.
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        const std::string name(fd.cFileName);
        if (!worker::HasAllowedReferenceExtension(name)) continue;
        outByLowerName[worker::AsciiLower(name)] = JoinPath(dir, name);
    } while (FindNextFileA(h, &fd) != 0);
    FindClose(h);
#else
    DIR* d = opendir(dir.c_str());
    if (d == nullptr) return;
    struct dirent* ent = nullptr;
    while ((ent = readdir(d)) != nullptr) {
        const std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        if (!worker::HasAllowedReferenceExtension(name)) continue;
        const std::string full = JoinPath(dir, name);
        bool isSymlink = false;
        bool isDir = false;
        bool isRegular = false;
        if (!LstatEntry(full, isSymlink, isDir, isRegular)) continue;
        if (isSymlink || !isRegular) continue;
        outByLowerName[worker::AsciiLower(name)] = full;
    }
    closedir(d);
#endif
}

struct ClipIndex {
    std::unordered_map<std::string, std::string> rootClips;
    std::unordered_map<std::string, std::string> voiceClips;

    void Build(const std::string& addonRootNorm) {
        rootClips.clear();
        voiceClips.clear();
        if (addonRootNorm.empty()) return;
        if (!IsRealDirectory(addonRootNorm)) return;
        ScanDirectoryClips(addonRootNorm, rootClips);
        const std::string voicesDir = JoinPath(addonRootNorm, "voices");
        if (IsRealDirectory(voicesDir)) {
            ScanDirectoryClips(voicesDir, voiceClips);
        }
    }
};

bool FindVoiceClip(const ClipIndex& clips,
                   const std::string& addonRootNorm,
                   const std::string& fileName,
                   std::string& outFullPath) {
    const std::unordered_map<std::string, std::string>::const_iterator it =
        clips.voiceClips.find(worker::AsciiLower(fileName));
    if (it != clips.voiceClips.end()) {
        outFullPath = it->second;
        return true;
    }
    if (!addonRootNorm.empty()) {
        const std::string rel = std::string("voices/") + fileName;
        if (SafeRegularFileUnderRoot(addonRootNorm, rel, outFullPath)) return true;
    }
    return false;
}

// ---------------------------------------------------------------- voice catalog

struct TakePool {
    const char* const* items;
    std::size_t count;
};

TakePool AllPool(bool female) {
    static const char* const kMaleTakesAll[] = {
        "r2_human_m_a", "r2_human_m_b",
        "r3_orc_m_a", "r3_orc_m_b", "r3_orc_m_c",
        "r3_dwarf_m_a", "r3_dwarf_m_b", "r3_dwarf_m_d",
        "r2_nightelf_m_a", "r2_nightelf_m_b",
        "r2_undead_m_a",
        "r2_tauren_m_a", "r2_tauren_m_b",
        "r2_gnome_m_a", "r2_gnome_m_b",
        "r2_troll_m_a", "r2_troll_m_b",
        "r2_bloodelf_m_a", "r2_bloodelf_m_b",
        "r2_draenei_m_b"
    };
    static const char* const kFemaleTakesAll[] = {
        "r2_human_f_a", "r2_human_f_b",
        "r2_orc_f_a", "r2_orc_f_b",
        "r2_dwarf_f_b",
        "r3_nightelf_f_a", "r3_nightelf_f_b", "r3_nightelf_f_c", "r3_nightelf_f_d",
        "r2_undead_f_a", "r2_undead_f_b",
        "r2_tauren_f_b",
        "r2_gnome_f_a", "r2_gnome_f_b",
        "r2_troll_f_a", "r2_troll_f_b",
        "r2_bloodelf_f_a", "r2_bloodelf_f_b",
        "r2_draenei_f_a", "r2_draenei_f_b"
    };
    TakePool p;
    if (female) {
        p.items = kFemaleTakesAll;
        p.count = sizeof(kFemaleTakesAll) / sizeof(kFemaleTakesAll[0]);
    } else {
        p.items = kMaleTakesAll;
        p.count = sizeof(kMaleTakesAll) / sizeof(kMaleTakesAll[0]);
    }
    return p;
}

TakePool RacePool(int raceId, bool female) {
    static const char* const kHumanM[] = { "r2_human_m_a", "r2_human_m_b" };
    static const char* const kHumanF[] = { "r2_human_f_a", "r2_human_f_b" };
    static const char* const kOrcM[] = { "r3_orc_m_a", "r3_orc_m_b", "r3_orc_m_c" };
    static const char* const kOrcF[] = { "r2_orc_f_a", "r2_orc_f_b" };
    static const char* const kDwarfM[] = { "r3_dwarf_m_a", "r3_dwarf_m_b", "r3_dwarf_m_d" };
    static const char* const kDwarfF[] = { "r2_dwarf_f_b" };
    static const char* const kNightElfM[] = { "r2_nightelf_m_a", "r2_nightelf_m_b" };
    static const char* const kNightElfF[] = {
        "r3_nightelf_f_a", "r3_nightelf_f_b", "r3_nightelf_f_c", "r3_nightelf_f_d"
    };
    static const char* const kUndeadM[] = { "r2_undead_m_a" };
    static const char* const kUndeadF[] = { "r2_undead_f_a", "r2_undead_f_b" };
    static const char* const kTaurenM[] = { "r2_tauren_m_a", "r2_tauren_m_b" };
    static const char* const kTaurenF[] = { "r2_tauren_f_b" };
    static const char* const kGnomeM[] = { "r2_gnome_m_a", "r2_gnome_m_b" };
    static const char* const kGnomeF[] = { "r2_gnome_f_a", "r2_gnome_f_b" };
    static const char* const kTrollM[] = { "r2_troll_m_a", "r2_troll_m_b" };
    static const char* const kTrollF[] = { "r2_troll_f_a", "r2_troll_f_b" };
    static const char* const kGoblinM[] = {
        "r2_gnome_m_a", "r2_gnome_m_b", "r2_troll_m_a", "r2_troll_m_b"
    };
    static const char* const kGoblinF[] = {
        "r2_gnome_f_a", "r2_gnome_f_b", "r2_troll_f_a", "r2_troll_f_b"
    };
    static const char* const kBloodElfM[] = { "r2_bloodelf_m_a", "r2_bloodelf_m_b" };
    static const char* const kBloodElfF[] = { "r2_bloodelf_f_a", "r2_bloodelf_f_b" };
    static const char* const kDraeneiM[] = { "r2_draenei_m_b" };
    static const char* const kDraeneiF[] = { "r2_draenei_f_a", "r2_draenei_f_b" };

    TakePool p;
    p.items = nullptr;
    p.count = 0;
    const char* const* arr = nullptr;
    switch (raceId) {
        case 1:  arr = female ? kHumanF : kHumanM; break;
        case 2:  arr = female ? kOrcF : kOrcM; break;
        case 3:  arr = female ? kDwarfF : kDwarfM; break;
        case 4:  arr = female ? kNightElfF : kNightElfM; break;
        case 5:  arr = female ? kUndeadF : kUndeadM; break;
        case 6:  arr = female ? kTaurenF : kTaurenM; break;
        case 7:  arr = female ? kGnomeF : kGnomeM; break;
        case 8:  arr = female ? kTrollF : kTrollM; break;
        case 9:  arr = female ? kGoblinF : kGoblinM; break;
        case 10: arr = female ? kBloodElfF : kBloodElfM; break;
        case 11: arr = female ? kDraeneiF : kDraeneiM; break;
        default: break;
    }
    if (arr == nullptr) return p;
    p.items = arr;
    switch (raceId) {
        case 1:  p.count = female ? 2u : 2u; break;
        case 2:  p.count = female ? 2u : 3u; break;
        case 3:  p.count = female ? 1u : 3u; break;
        case 4:  p.count = female ? 4u : 2u; break;
        case 5:  p.count = female ? 2u : 1u; break;
        case 6:  p.count = female ? 1u : 2u; break;
        case 7:  p.count = female ? 2u : 2u; break;
        case 8:  p.count = female ? 2u : 2u; break;
        case 9:  p.count = female ? 4u : 4u; break;
        case 10: p.count = female ? 2u : 2u; break;
        case 11: p.count = female ? 2u : 1u; break;
        default: p.count = 0u; break;
    }
    return p;
}

int ParseRaceId(const std::string& rawRace) {
    const std::string race = worker::AsciiLower(worker::TrimAsciiSpaces(rawRace));
    if (race.empty()) return 0;
    std::string digits = race;
    if (digits.size() > 1 && digits[0] == 'r') digits = digits.substr(1);
    bool allDigits = !digits.empty();
    for (std::size_t i = 0; i < digits.size(); ++i) {
        if (digits[i] < '0' || digits[i] > '9') { allDigits = false; break; }
    }
    if (allDigits && digits.size() <= 2) {
        const int id = std::atoi(digits.c_str());
        if (id >= 1 && id <= 11) return id;
        return 0;
    }
    if (race == "human") return 1;
    if (race == "orc") return 2;
    if (race == "dwarf") return 3;
    if (race == "nightelf" || race == "night elf" || race == "night_elf" || race == "night-elf") return 4;
    if (race == "undead" || race == "scourge" || race == "forsaken") return 5;
    if (race == "tauren") return 6;
    if (race == "gnome") return 7;
    if (race == "troll") return 8;
    if (race == "goblin") return 9;
    if (race == "bloodelf" || race == "blood elf" || race == "blood_elf" || race == "blood-elf") return 10;
    if (race == "draenei") return 11;
    return 0;
}

bool ParseExplicitVoiceKey(const std::string& voiceKey, std::string& takeOut, int& variantOut) {
    if (voiceKey.empty() || voiceKey.size() > 64) return false;
    const std::size_t colon = voiceKey.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    takeOut = voiceKey.substr(0, colon);
    if (takeOut.empty() || takeOut.size() > 48) return false;
    for (std::size_t i = 0; i < takeOut.size(); ++i) {
        const char c = takeOut[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    const std::string rest = voiceKey.substr(colon + 1);
    if (rest.size() != 2 || rest[0] != 'v' || rest[1] < '0' || rest[1] > '2') return false;
    variantOut = static_cast<int>(rest[1] - '0');
    return true;
}

std::string ResolveReferenceClip(const worker::SpeakPayload& speak,
                                 const ClipIndex& clips,
                                 const std::string& addonRootNorm,
                                 const std::string& modelDirNorm) {
    std::string resolved;

    // 1. Explicit addon-relative reference path via the shared sandbox + symlink checks.
    if (!speak.refPath.empty() && !addonRootNorm.empty()) {
        std::string fullPath;
        std::string relPath;
        std::string err;
        if (worker::ResolveAddonPath(addonRootNorm, speak.refPath, fullPath, relPath, err) &&
            worker::HasAllowedReferenceExtension(relPath) &&
            SafeRegularFileUnderRoot(addonRootNorm, relPath, resolved)) {
            return resolved;
        }
    }

    // 2. Explicit "<take>:v<0..2>" voice key -> voices/<take>_<variant>_neutral.mp3
    if (!speak.voiceKey.empty()) {
        std::string take;
        int variant = 0;
        if (ParseExplicitVoiceKey(speak.voiceKey, take, variant)) {
            const std::string fileName = take + "_" + std::to_string(variant) + "_neutral.mp3";
            if (FindVoiceClip(clips, addonRootNorm, fileName, resolved)) return resolved;
        }
    }

    // 3. Deterministic FNV-1a race/sex pick from the 40-take neutral catalog.
    {
        std::string seed = speak.race;
        seed.push_back('|');
        seed += std::to_string(static_cast<unsigned>(speak.sex));
        seed.push_back('|');
        seed += speak.speakerName;
        const std::uint64_t h = twow_voice::Fnv1a64(seed.data(), seed.size());
        const int raceId = ParseRaceId(speak.race);
        const bool sexKnown = (speak.sex == worker::kSpeakSexMale) ||
                              (speak.sex == worker::kSpeakSexFemale);
        const bool female = sexKnown ? (speak.sex == worker::kSpeakSexFemale)
                                     : (((h >> 8) & 1u) != 0u);
        TakePool pool = (raceId > 0) ? RacePool(raceId, female) : AllPool(female);
        if (pool.items != nullptr && pool.count > 0) {
            const std::size_t first = static_cast<std::size_t>(h % pool.count);
            const std::size_t firstVar = static_cast<std::size_t>((h >> 16) % 3u);
            for (std::size_t k = 0; k < pool.count; ++k) {
                const char* take = pool.items[(first + k) % pool.count];
                for (std::size_t v = 0; v < 3; ++v) {
                    const std::size_t variant = (k == 0) ? ((firstVar + v) % 3u) : v;
                    const std::string fileName = std::string(take) + "_" +
                                                 std::to_string(variant) + "_neutral.mp3";
                    if (FindVoiceClip(clips, addonRootNorm, fileName, resolved)) return resolved;
                }
            }
        }
    }

    // 4. Model-directory neutral fallback clips.
    if (!modelDirNorm.empty()) {
        const char* const fallbacks[2] = {"loona.wav", "bria.wav"};
        for (std::size_t i = 0; i < 2; ++i) {
            const std::string candidate = JoinPath(modelDirNorm, fallbacks[i]);
            if (FileExistsRegular(candidate)) return candidate;
        }
    }
    return std::string();
}

// ---------------------------------------------------------------- reference decoding

struct RefAudio {
    std::vector<float> samples;
    int sampleRate = 0;
};

class RefCache {
public:
    std::shared_ptr<const RefAudio> Get(const std::string& path) {
        const std::unordered_map<std::string, Entry>::iterator it = map_.find(path);
        if (it == map_.end()) return std::shared_ptr<const RefAudio>();
        lru_.splice(lru_.begin(), lru_, it->second.it);
        return it->second.audio;
    }

    void Put(const std::string& path, const std::shared_ptr<const RefAudio>& audio) {
        const std::unordered_map<std::string, Entry>::iterator existing = map_.find(path);
        if (existing != map_.end()) {
            lru_.erase(existing->second.it);
            map_.erase(existing);
        }
        while (map_.size() >= kRefCacheMaxEntries && !lru_.empty()) {
            const std::string oldest = lru_.back();
            lru_.pop_back();
            map_.erase(oldest);
        }
        lru_.push_front(path);
        Entry entry;
        entry.audio = audio;
        entry.it = lru_.begin();
        map_[path] = entry;
    }

private:
    struct Entry {
        std::shared_ptr<const RefAudio> audio;
        std::list<std::string>::iterator it;
    };
    std::list<std::string> lru_;
    std::unordered_map<std::string, Entry> map_;
};

std::shared_ptr<const RefAudio> LoadDecodedReference(const std::string& path, RefCache& cache) {
    std::shared_ptr<const RefAudio> cached = cache.Get(path);
    if (cached) return cached;

    ma_decoder_config decoderConfig = ma_decoder_config_init(ma_format_f32, 1, 0);
    ma_decoder decoder;
    if (ma_decoder_init_file(path.c_str(), &decoderConfig, &decoder) != MA_SUCCESS) {
        return std::shared_ptr<const RefAudio>();
    }
    const int sampleRate = static_cast<int>(decoder.outputSampleRate);
    if (sampleRate <= 0) {
        ma_decoder_uninit(&decoder);
        return std::shared_ptr<const RefAudio>();
    }
    const std::size_t maxFrames = static_cast<std::size_t>(sampleRate) * kMaxReferenceSeconds;
    std::shared_ptr<RefAudio> ref = std::make_shared<RefAudio>();
    ref->sampleRate = sampleRate;
    ref->samples.reserve(std::min<std::size_t>(maxFrames, static_cast<std::size_t>(sampleRate) * 2u));

    float buffer[4096];
    bool ok = true;
    for (;;) {
        if (ref->samples.size() >= maxFrames) break;
        const std::size_t want = std::min<std::size_t>(
            sizeof(buffer) / sizeof(buffer[0]), maxFrames - ref->samples.size());
        ma_uint64 got = 0;
        const ma_result res = ma_decoder_read_pcm_frames(
            &decoder, buffer, static_cast<ma_uint64>(want), &got);
        if (res != MA_SUCCESS && res != MA_AT_END) {
            ok = false;
            break;
        }
        if (got == 0) break;
        const std::size_t gotCount = static_cast<std::size_t>(got);
        ref->samples.insert(ref->samples.end(), buffer, buffer + gotCount);
        if (gotCount < want) break;
    }
    ma_decoder_uninit(&decoder);
    if (!ok || ref->samples.empty()) return std::shared_ptr<const RefAudio>();

    for (std::size_t i = 0; i < ref->samples.size(); ++i) {
        if (!std::isfinite(ref->samples[i])) ref->samples[i] = 0.0f;
    }
    cache.Put(path, ref);
    return ref;
}

// ---------------------------------------------------------------- PCM cache (uses ByteLruCache)

typedef worker::ByteLruCache<std::string, std::vector<std::int16_t> > PcmCache;

// ---------------------------------------------------------------- TTS engine

bool PickModelFile(const std::string& dir,
                   const char* preferred,
                   const char* fallback,
                   std::string& outPath) {
    const std::string preferredPath = JoinPath(dir, preferred);
    if (FileExistsRegular(preferredPath)) {
        outPath = preferredPath;
        return true;
    }
    if (fallback != nullptr) {
        const std::string fallbackPath = JoinPath(dir, fallback);
        if (FileExistsRegular(fallbackPath)) {
            outPath = fallbackPath;
            return true;
        }
    }
    return false;
}

bool ReadVitsVoiceJson(const std::string& vjPath,
                       worker::VitsVoiceMetadata& outMeta,
                       std::string& err) {
    if (!FileExistsRegular(vjPath)) return true;
    std::ifstream ifs(vjPath.c_str(), std::ios::binary);
    if (!ifs) {
        err = "failed to open voice.json";
        return false;
    }
    std::string content;
    char buf[4096];
    while (content.size() < 65536u && ifs) {
        const std::size_t want = std::min<std::size_t>(sizeof(buf), 65536u - content.size());
        ifs.read(buf, static_cast<std::streamsize>(want));
        const std::streamsize got = ifs.gcount();
        if (got <= 0) break;
        content.append(buf, static_cast<std::size_t>(got));
    }
    char extra = 0;
    if (ifs && ifs.read(&extra, 1) && ifs.gcount() > 0) {
        err = "voice.json exceeds 64 KiB limit";
        return false;
    }
    if (!worker::ParseVoiceJsonMetadata(content, outMeta)) {
        err = "invalid voice.json metadata";
        return false;
    }
    return true;
}

void ScanVitsPackSubdirs(const std::string& packDir, std::vector<std::string>& outIds) {
    outIds.clear();
    if (packDir.empty()) return;
#ifdef _WIN32
    const std::string pattern = JoinPath(packDir, "*");
    WIN32_FIND_DATAA fd;
    std::memset(&fd, 0, sizeof(fd));
    HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
        const std::string name(fd.cFileName);
        if (name == "." || name == "..") continue;
        if (!worker::IsSafeVitsModelId(name)) continue;
        const std::string sub = JoinPath(packDir, name);
        if (FileExistsRegular(JoinPath(sub, "model.onnx")) &&
            FileExistsRegular(JoinPath(sub, "tokens.txt"))) {
            outIds.push_back(name);
        }
    } while (FindNextFileA(h, &fd) != 0);
    FindClose(h);
#else
    DIR* dp = ::opendir(packDir.c_str());
    if (dp == nullptr) return;
    struct dirent* ent = nullptr;
    while ((ent = ::readdir(dp)) != nullptr) {
        const std::string name(ent->d_name);
        if (name == "." || name == "..") continue;
        if (!worker::IsSafeVitsModelId(name)) continue;
        const std::string sub = JoinPath(packDir, name);
        if (!IsRealDirectory(sub)) continue;
        if (FileExistsRegular(JoinPath(sub, "model.onnx")) &&
            FileExistsRegular(JoinPath(sub, "tokens.txt"))) {
            outIds.push_back(name);
        }
    }
    ::closedir(dp);
#endif
    std::sort(outIds.begin(), outIds.end());
}

struct VitsSession {
    std::string modelId;
    std::string modelPath;
    std::string tokensPath;
    std::string lexiconPath;
    worker::VitsVoiceMetadata meta;
    bool useEspeakPhonemizer = false;
    const SherpaOnnxOfflineTts* tts = nullptr;

    VitsSession() {}
    VitsSession(const VitsSession&) = delete;
    VitsSession& operator=(const VitsSession&) = delete;

    ~VitsSession() {
        if (tts != nullptr) {
            SherpaOnnxDestroyOfflineTts(tts);
            tts = nullptr;
        }
    }
};

typedef worker::ByteLruCache<std::string, std::shared_ptr<VitsSession> > VitsSessionCache;
const std::size_t kVitsSessionEstBytes = 192u * 1024u * 1024u;

struct TtsEngine {
    worker::TtsBackend backend = worker::TtsBackend::Pocket;
    bool isVitsPack = false;
    int workerThreads = 1;
    std::string packRootDir;
    std::vector<std::string> packModelIds;
    std::unique_ptr<VitsSessionCache> vitsCache;
    std::shared_ptr<VitsSession> singleVitsSession;
    std::string modelId;
    std::string lmFlowPath;
    std::string lmMainPath;
    std::string encoderPath;
    std::string decoderPath;
    std::string textConditionerPath;
    std::string vocabJsonPath;
    std::string tokenScoresJsonPath;
    std::string vitsModelPath;
    std::string vitsTokensPath;
    std::string vitsLexiconPath;
    worker::VitsVoiceMetadata vitsMeta;
    worker::EspeakPhonemizer phonemizer;
    bool useEspeakPhonemizer = false;
    const SherpaOnnxOfflineTts* tts = nullptr;

    TtsEngine() {}
    TtsEngine(const TtsEngine&) = delete;
    TtsEngine& operator=(const TtsEngine&) = delete;

    ~TtsEngine() {
        singleVitsSession.reset();
        vitsCache.reset();
        if (tts != nullptr) {
            SherpaOnnxDestroyOfflineTts(tts);
            tts = nullptr;
        }
    }

    std::shared_ptr<VitsSession> LoadVitsSessionFromDir(const std::string& dir,
                                                        const std::string& id,
                                                        std::string& err) {
        std::shared_ptr<VitsSession> sess(new VitsSession());
        sess->modelId = id;
        sess->modelPath = JoinPath(dir, "model.onnx");
        sess->tokensPath = JoinPath(dir, "tokens.txt");
        if (!ReadVitsVoiceJson(JoinPath(dir, "voice.json"), sess->meta, err)) {
            return std::shared_ptr<VitsSession>();
        }
        const std::string lexiconCandidate = JoinPath(dir, "lexicon.txt");
        const bool hasLexicon = FileExistsRegular(lexiconCandidate);
        if (hasLexicon) {
            sess->lexiconPath = lexiconCandidate;
            sess->useEspeakPhonemizer = false;
        } else {
            if (!phonemizer.IsReady()) {
                err = "VITS/Piper phonemizer unavailable";
                return std::shared_ptr<VitsSession>();
            }
            sess->lexiconPath.clear();
            sess->useEspeakPhonemizer = true;
        }
        SherpaOnnxOfflineTtsConfig config;
        std::memset(&config, 0, sizeof(config));
        config.model.vits.model = sess->modelPath.c_str();
        config.model.vits.tokens = sess->tokensPath.c_str();
        config.model.vits.lexicon = hasLexicon ? sess->lexiconPath.c_str() : nullptr;
        config.model.vits.noise_scale = sess->meta.noiseScale;
        config.model.vits.noise_scale_w = sess->meta.noiseW;
        config.model.vits.length_scale = sess->meta.lengthScale;
        config.model.num_threads = workerThreads;
        config.model.provider = "cpu";
        config.max_num_sentences = 1;
        config.silence_scale = 0.2f;
        sess->tts = SherpaOnnxCreateOfflineTts(&config);
        if (sess->tts == nullptr) {
            err = "failed to initialize VITS/Piper TTS engine for model: " + id;
            return std::shared_ptr<VitsSession>();
        }
        return sess;
    }

    std::shared_ptr<VitsSession> GetOrLoadPackSession(const std::string& id, std::string& err) {
        if (!isVitsPack || !vitsCache) {
            return singleVitsSession;
        }
        std::shared_ptr<VitsSession> cached;
        if (vitsCache->Get(id, cached) && cached && cached->tts != nullptr) {
            return cached;
        }
        const std::string dir = JoinPath(packRootDir, id);
        if (!IsRealDirectory(dir)) {
            err = "VITS model directory not found: " + id;
            return std::shared_ptr<VitsSession>();
        }
        std::shared_ptr<VitsSession> loaded = LoadVitsSessionFromDir(dir, id, err);
        if (loaded) {
            vitsCache->Put(id, loaded, kVitsSessionEstBytes);
        }
        return loaded;
    }

    bool HasPackModel(const std::string& id) const {
        for (std::size_t i = 0; i < packModelIds.size(); ++i) {
            if (packModelIds[i] == id) return true;
        }
        return false;
    }

    bool Initialize(const std::string& modelDir,
                    worker::TtsBackend requestedBackend,
                    const std::string& espeakDataDir,
                    int threads,
                    int modelCacheMb,
                    std::string& err) {
        err.clear();
        workerThreads = threads;
        if (modelDir.empty()) {
            err = "model directory is not configured";
            return false;
        }
        if (!IsRealDirectory(modelDir)) {
            err = "model directory not found";
            return false;
        }
        const std::size_t lastSlash = modelDir.find_last_of("/\\");
        modelId = (lastSlash == std::string::npos) ? modelDir : modelDir.substr(lastSlash + 1);

        const bool hasLmFlow = PickModelFile(modelDir, "lm_flow.int8.onnx", "lm_flow.onnx", lmFlowPath);
        const bool hasVitsModel = FileExistsRegular(JoinPath(modelDir, "model.onnx"));
        const bool hasVitsTokens = FileExistsRegular(JoinPath(modelDir, "tokens.txt"));
        const worker::TtsBackend resolved = worker::DetectBackendFromFiles(
            requestedBackend, hasLmFlow, hasVitsModel, hasVitsTokens);

        if (resolved == worker::TtsBackend::Vits) {
            backend = worker::TtsBackend::Vits;
            isVitsPack = false;
            if (!ReadVitsVoiceJson(JoinPath(modelDir, "voice.json"), vitsMeta, err)) {
                return false;
            }
            const bool hasLexicon = FileExistsRegular(JoinPath(modelDir, "lexicon.txt"));
            if (!hasLexicon) {
                std::string phErr;
                if (!phonemizer.Initialize(espeakDataDir, vitsMeta.espeakVoice, phErr)) {
                    err = std::string("VITS/Piper phonemizer unavailable: ") + phErr;
                    return false;
                }
            }
            singleVitsSession = LoadVitsSessionFromDir(modelDir, modelId, err);
            if (!singleVitsSession) return false;
            vitsModelPath = singleVitsSession->modelPath;
            vitsTokensPath = singleVitsSession->tokensPath;
            vitsLexiconPath = singleVitsSession->lexiconPath;
            useEspeakPhonemizer = singleVitsSession->useEspeakPhonemizer;
            return true;
        }

        // Check if modelDir is a VITS multi-model pack folder (e.g. spoken-players-en/).
        if ((requestedBackend == worker::TtsBackend::Vits ||
             requestedBackend == worker::TtsBackend::Auto) &&
            !hasLmFlow && !hasVitsModel) {
            ScanVitsPackSubdirs(modelDir, packModelIds);
            if (!packModelIds.empty()) {
                backend = worker::TtsBackend::Vits;
                isVitsPack = true;
                packRootDir = modelDir;
                std::string phErr;
                if (!phonemizer.Initialize(espeakDataDir, "en-us", phErr)) {
                    err = std::string("VITS/Piper pack phonemizer unavailable: ") + phErr;
                    return false;
                }
                std::size_t budgetMb = static_cast<std::size_t>(modelCacheMb < 192 ? 192 : modelCacheMb);
                vitsCache.reset(new VitsSessionCache(budgetMb * 1024u * 1024u));
                const std::string warmId = worker::MapRaceSexToVitsModelId("1", 1u, packModelIds);
                std::shared_ptr<VitsSession> warm = GetOrLoadPackSession(warmId, err);
                if (!warm) return false;
                modelId = warmId;
                return true;
            }
        }

        if (resolved != worker::TtsBackend::Pocket) {
            err = "missing recognized model layout (PocketTTS lm_flow*.onnx, VITS model.onnx+tokens.txt, or VITS pack subdirs)";
            return false;
        }

        backend = worker::TtsBackend::Pocket;
        if (!PickModelFile(modelDir, "lm_main.int8.onnx", "lm_main.onnx", lmMainPath)) {
            err = "missing model file: lm_main.int8.onnx or lm_main.onnx";
            return false;
        }
        if (!PickModelFile(modelDir, "decoder.int8.onnx", "decoder.onnx", decoderPath)) {
            err = "missing model file: decoder.int8.onnx or decoder.onnx";
            return false;
        }

        const char* const requiredNames[4] = {
            "encoder.onnx", "text_conditioner.onnx", "vocab.json", "token_scores.json"
        };
        std::string* const requiredPaths[4] = {
            &encoderPath, &textConditionerPath, &vocabJsonPath, &tokenScoresJsonPath
        };
        for (std::size_t i = 0; i < 4; ++i) {
            const std::string path = JoinPath(modelDir, requiredNames[i]);
            if (!FileExistsRegular(path)) {
                err = std::string("missing model file: ") + requiredNames[i];
                return false;
            }
            *requiredPaths[i] = path;
        }

        SherpaOnnxOfflineTtsConfig config;
        std::memset(&config, 0, sizeof(config));
        config.model.pocket.lm_flow = lmFlowPath.c_str();
        config.model.pocket.lm_main = lmMainPath.c_str();
        config.model.pocket.encoder = encoderPath.c_str();
        config.model.pocket.decoder = decoderPath.c_str();
        config.model.pocket.text_conditioner = textConditionerPath.c_str();
        config.model.pocket.vocab_json = vocabJsonPath.c_str();
        config.model.pocket.token_scores_json = tokenScoresJsonPath.c_str();
        config.model.pocket.voice_embedding_cache_capacity = 16;
        config.model.num_threads = threads;
        config.model.provider = "cpu";
        config.max_num_sentences = 2;
        config.silence_scale = 0.2f;

        tts = SherpaOnnxCreateOfflineTts(&config);
        if (tts == nullptr) {
            err = "failed to initialize PocketTTS engine";
            return false;
        }
        return true;
    }
};

// ---------------------------------------------------------------- audio helpers

struct AudioGuard {
    const SherpaOnnxGeneratedAudio* audio;
    explicit AudioGuard(const SherpaOnnxGeneratedAudio* a) : audio(a) {}
    ~AudioGuard() {
        if (audio != nullptr) SherpaOnnxDestroyOfflineTtsGeneratedAudio(audio);
    }
    AudioGuard(const AudioGuard&) = delete;
    AudioGuard& operator=(const AudioGuard&) = delete;
};

enum class ResampleStatus {
    Ok,
    CapExceeded,
    Invalid
};

ResampleStatus ResampleTo24kMonoInt16(const float* samples,
                                      std::size_t sampleCount,
                                      int sourceSampleRate,
                                      std::size_t maxOutSamples,
                                      std::vector<std::int16_t>& out) {
    out.clear();
    if (samples == nullptr || sampleCount == 0 || sourceSampleRate <= 0) {
        return ResampleStatus::Invalid;
    }
    const double step = static_cast<double>(sourceSampleRate) / 24000.0;
    const double exactOut = static_cast<double>(sampleCount) / step;
    if (!std::isfinite(exactOut) || exactOut <= 0.0) return ResampleStatus::Invalid;
    if (exactOut >= static_cast<double>(maxOutSamples) + 0.5) return ResampleStatus::CapExceeded;
    std::size_t outCount = static_cast<std::size_t>(exactOut + 0.5);
    if (outCount == 0) outCount = 1;
    if (outCount > maxOutSamples) return ResampleStatus::CapExceeded;

    out.resize(outCount);
    const bool sameRate = (sourceSampleRate == 24000);
    for (std::size_t i = 0; i < outCount; ++i) {
        float v = 0.0f;
        if (sameRate) {
            v = samples[i];
        } else {
            const double pos = static_cast<double>(i) * step;
            std::size_t idx = static_cast<std::size_t>(pos);
            if (idx >= sampleCount) idx = sampleCount - 1;
            const double frac = pos - static_cast<double>(idx);
            const float a = samples[idx];
            const float b = (idx + 1 < sampleCount) ? samples[idx + 1] : a;
            v = static_cast<float>(static_cast<double>(a) +
                                   (static_cast<double>(b) - static_cast<double>(a)) * frac);
        }
        if (!std::isfinite(v)) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        const float scaled = v * 32767.0f;
        std::int32_t s = static_cast<std::int32_t>(
            scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
        if (s > 32767) s = 32767;
        else if (s < -32768) s = -32768;
        out[i] = static_cast<std::int16_t>(s);
    }
    return ResampleStatus::Ok;
}

// ---------------------------------------------------------------- frame emission

worker::WorkerFrame MakeFatalFrame(std::uint32_t jobId, const std::string& reason) {
    worker::WorkerFrame f;
    f.type = ipc::FrameType::Fatal;
    f.jobId = jobId;
    f.payload = worker::EncodeErrorMessage(reason);
    return f;
}

worker::WorkerFrame MakeEndFrame(std::uint32_t jobId, ipc::JobEndStatus status) {
    worker::WorkerFrame f;
    f.type = ipc::FrameType::EndOfJob;
    f.jobId = jobId;
    f.payload = worker::EncodeEndPayload(status);
    return f;
}

bool FailJob(worker::IFrameSink& sink, std::uint32_t jobId, const std::string& reason) {
    if (!sink.Emit(MakeFatalFrame(jobId, reason))) return false;
    return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::Error));
}

bool EmitPcmChunks(worker::IFrameSink& sink,
                   std::uint32_t jobId,
                   const std::vector<std::int16_t>& pcm) {
    const std::size_t chunkSamples = static_cast<std::size_t>(worker::kPcmChunkSamples);
    for (std::size_t off = 0; off < pcm.size(); off += chunkSamples) {
        const std::size_t count = std::min<std::size_t>(chunkSamples, pcm.size() - off);
        worker::WorkerFrame frame;
        frame.type = ipc::FrameType::AudioPcm24k;
        frame.jobId = jobId;
        frame.payload.resize(count * sizeof(std::int16_t));
        std::memcpy(frame.payload.data(), pcm.data() + off, count * sizeof(std::int16_t));
        if (!sink.Emit(frame)) return false;
    }
    return true;
}

// ---------------------------------------------------------------- speak handling

bool HandleSpeak(const worker::WorkerFrame& frame,
                 TtsEngine* engine,
                 const ClipIndex& clips,
                 const std::string& addonRootNorm,
                 const std::string& modelDirNorm,
                 RefCache& refCache,
                 PcmCache& pcmCache,
                 worker::IFrameSink& sink) {
    const std::uint32_t jobId = frame.jobId;

    worker::SpeakPayload speak;
    std::string err;
    const std::uint8_t* payloadPtr = frame.payload.empty() ? nullptr : frame.payload.data();
    if (!worker::DecodeSpeakPayload(payloadPtr, frame.payload.size(), speak, &err)) {
        return FailJob(sink, jobId,
                       err.empty() ? "invalid speak payload" : ("invalid speak payload: " + err));
    }

    std::string text;
    if (!worker::SanitizeSpokenText(speak.text, text, err)) {
        return FailJob(sink, jobId,
                       err.empty() ? "spoken text rejected" : ("spoken text rejected: " + err));
    }

    if (engine == nullptr || (engine->backend != worker::TtsBackend::Vits && engine->tts == nullptr)) {
        return FailJob(sink, jobId, "TTS engine is not loaded");
    }

    const std::chrono::steady_clock::time_point jobStart = std::chrono::steady_clock::now();
    const bool isVits = (engine->backend == worker::TtsBackend::Vits);
    std::string refPath;
    std::string resolvedModelId = engine->modelId;
    std::shared_ptr<VitsSession> vitsSession;
    int vitsSid = 0;
    if (isVits) {
        if (!speak.voiceKey.empty()) {
            std::string parsedModelId;
            if (!worker::ParseVitsVoiceKey(speak.voiceKey, parsedModelId, vitsSid)) {
                return FailJob(sink, jobId, "invalid VITS voiceKey (expected vits:<model_id>:<sid>)");
            }
            if (engine->isVitsPack) {
                if (!engine->HasPackModel(parsedModelId)) {
                    return FailJob(sink, jobId, "VITS voiceKey modelId not found in pack");
                }
                std::string loadErr;
                vitsSession = engine->GetOrLoadPackSession(parsedModelId, loadErr);
                if (!vitsSession) {
                    return FailJob(sink, jobId, loadErr.empty() ? "failed to load VITS model" : loadErr);
                }
            } else {
                if (parsedModelId != engine->modelId) {
                    return FailJob(sink, jobId, "VITS voiceKey modelId does not match loaded model");
                }
                vitsSession = engine->singleVitsSession;
            }
            if (!vitsSession || vitsSid < 0 || vitsSid >= vitsSession->meta.speakerCount) {
                return FailJob(sink, jobId, "VITS speaker id out of range");
            }
            resolvedModelId = vitsSession->modelId;
        } else if (engine->isVitsPack) {
            const std::string pickedId = worker::MapRaceSexToVitsModelId(
                speak.race, speak.sex, engine->packModelIds);
            std::string loadErr;
            vitsSession = engine->GetOrLoadPackSession(pickedId, loadErr);
            if (!vitsSession) {
                return FailJob(sink, jobId, loadErr.empty() ? "failed to load VITS model" : loadErr);
            }
            resolvedModelId = vitsSession->modelId;
            vitsSid = worker::PickDeterministicVitsSpeakerId(
                speak.speakerName, vitsSession->meta.speakerCount);
        } else {
            vitsSession = engine->singleVitsSession;
            if (!vitsSession) {
                return FailJob(sink, jobId, "VITS session is not loaded");
            }
            resolvedModelId = vitsSession->modelId;
        }
    } else {
        refPath = ResolveReferenceClip(speak, clips, addonRootNorm, modelDirNorm);
        if (refPath.empty()) {
            return FailJob(sink, jobId, "no reference voice clip available");
        }
    }

    const std::uint64_t preElapsedMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - jobStart).count());
    if (worker::IsTtlExpired(speak.expiryMs, preElapsedMs)) {
        return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::Expired));
    }

    float speed = speak.speed;
    if (!std::isfinite(speed)) speed = 1.0f;
    if (speed < kMinSpeed) speed = kMinSpeed;
    if (speed > kMaxSpeed) speed = kMaxSpeed;

    const bool cacheEligible = pcmCache.Enabled() &&
        ((speak.flags & worker::kSpeakFlagNonPiiCacheEligible) != 0) &&
        ((speak.flags & worker::kSpeakFlagNoCache) == 0);

    std::string cacheKey;
    std::vector<std::int16_t> pcm;
    if (cacheEligible) {
        cacheKey = worker::MakeVersionedPcmCacheKey(
            engine->backend, resolvedModelId, vitsSid, refPath, speak.lang, speed, 0.0f, text);
        if (pcmCache.Get(cacheKey, pcm)) {
            if (!EmitPcmChunks(sink, jobId, pcm)) return false;
            return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::Ok));
        }
    }

    SherpaOnnxGenerationConfig genConfig;
    std::memset(&genConfig, 0, sizeof(genConfig));
    genConfig.silence_scale = 0.2f;
    genConfig.speed = speed;
    genConfig.sid = vitsSid;

    std::shared_ptr<const RefAudio> ref;
    std::vector<std::int32_t> phonemeCps;
    std::vector<std::int32_t> phonemeLens;
    if (!isVits) {
        ref = LoadDecodedReference(refPath, refCache);
        if (!ref || ref->samples.empty() || ref->sampleRate <= 0) {
            return FailJob(sink, jobId, "failed to decode reference audio");
        }
        genConfig.reference_audio = ref->samples.data();
        genConfig.reference_audio_len = static_cast<std::int32_t>(ref->samples.size());
        genConfig.reference_sample_rate = ref->sampleRate;
        genConfig.reference_text = nullptr;
        genConfig.extra = kGenerationExtra;
    } else if (vitsSession->useEspeakPhonemizer) {
        std::string phErr;
        if (!engine->phonemizer.SetVoice(vitsSession->meta.espeakVoice, phErr)) {
            return FailJob(sink, jobId,
                           phErr.empty() ? "espeak-ng voice selection failed" : phErr);
        }
        if (!engine->phonemizer.PhonemizeToSherpa(text, phonemeCps, phonemeLens, phErr)) {
            return FailJob(sink, jobId,
                           phErr.empty() ? "espeak-ng phonemization failed" : phErr);
        }
        genConfig.phoneme_codepoints = phonemeCps.data();
        genConfig.phoneme_codepoints_lens = phonemeLens.data();
        genConfig.phoneme_codepoints_num_sentences = static_cast<std::int32_t>(phonemeLens.size());
    }

    const SherpaOnnxOfflineTts* const activeTts = isVits ? vitsSession->tts : engine->tts;
    const SherpaOnnxGeneratedAudio* audio = SherpaOnnxOfflineTtsGenerateWithConfig(
        activeTts, text.c_str(), &genConfig, nullptr, nullptr);
    if (audio == nullptr) {
        return FailJob(sink, jobId, "TTS generation failed");
    }
    const AudioGuard audioGuard(audio);
    if (audio->samples == nullptr || audio->n <= 0 || audio->sample_rate <= 0) {
        return FailJob(sink, jobId, "TTS generation produced no audio");
    }

    const ResampleStatus rs = ResampleTo24kMonoInt16(
        audio->samples,
        static_cast<std::size_t>(audio->n),
        audio->sample_rate,
        static_cast<std::size_t>(ipc::kMaxTtsPcmSamplesPerUtterance),
        pcm);
    if (rs == ResampleStatus::CapExceeded) {
        return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::PcmCapExceeded));
    }
    if (rs != ResampleStatus::Ok || pcm.empty()) {
        return FailJob(sink, jobId, "failed to resample generated audio");
    }

    if (cacheEligible) {
        pcmCache.Put(cacheKey, pcm, pcm.size() * sizeof(std::int16_t));
    }
    const std::uint64_t emitElapsedMs = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - jobStart).count());
    if (worker::IsTtlExpired(speak.expiryMs, emitElapsedMs)) {
        return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::Expired));
    }
    if (!EmitPcmChunks(sink, jobId, pcm)) return false;
    return sink.Emit(MakeEndFrame(jobId, ipc::JobEndStatus::Ok));
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    std::string modelDir;
    std::string addonRoot;
    std::string espeakDataDir;
    worker::TtsBackend requestedBackend = worker::TtsBackend::Vits;
    int threads = 1;
    int cacheMb = 64;
    int modelCacheMb = 1024;
    bool handshakeOnly = false;

    for (int i = 1; i < argc; ++i) {
        const std::string rawArg = (argv[i] != nullptr) ? std::string(argv[i]) : std::string();
        std::string arg;
        bool hasInline = false;
        std::string inlineVal;
        worker::SplitCliOption(rawArg, arg, hasInline, inlineVal);

        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        if (arg == "--handshake-only") {
            if (hasInline) {
                std::fprintf(stderr, "twow-voice-tts: --handshake-only takes no value\n");
                return 2;
            }
            handshakeOnly = true;
            continue;
        }
        if (arg == "--model" || arg == "--backend" || arg == "--espeak-data" ||
            arg == "--addon-root" || arg == "--threads" || arg == "--cache-mb" ||
            arg == "--model-cache-mb") {
            std::string value;
            if (hasInline) {
                value = inlineVal;
            } else {
                if (i + 1 >= argc || argv[i + 1] == nullptr) {
                    std::fprintf(stderr, "twow-voice-tts: missing value for %s\n", arg.c_str());
                    return 2;
                }
                value = std::string(argv[++i]);
            }
            if (arg == "--model") {
                modelDir = value;
            } else if (arg == "--backend") {
                if (!worker::ParseBackendArg(value, requestedBackend)) {
                    std::fprintf(stderr, "twow-voice-tts: invalid --backend value (use pocket|vits|auto)\n");
                    return 2;
                }
            } else if (arg == "--espeak-data") {
                espeakDataDir = value;
            } else if (arg == "--addon-root") {
                addonRoot = value;
            } else if (arg == "--threads") {
                long parsed = 0;
                if (!ParseIntStrict(value, parsed)) {
                    std::fprintf(stderr, "twow-voice-tts: invalid --threads value\n");
                    return 2;
                }
                if (parsed < 1) parsed = 1;
                if (parsed > 2) parsed = 2;
                threads = static_cast<int>(parsed);
            } else if (arg == "--model-cache-mb") {
                long parsed = 0;
                if (!ParseIntStrict(value, parsed)) {
                    std::fprintf(stderr, "twow-voice-tts: invalid --model-cache-mb value\n");
                    return 2;
                }
                if (parsed < 128) parsed = 128;
                if (parsed > 8192) parsed = 8192;
                modelCacheMb = static_cast<int>(parsed);
            } else {
                long parsed = 0;
                if (!ParseIntStrict(value, parsed)) {
                    std::fprintf(stderr, "twow-voice-tts: invalid --cache-mb value\n");
                    return 2;
                }
                if (parsed < 0) parsed = 0;
                if (parsed > 512) parsed = 512;
                cacheMb = static_cast<int>(parsed);
            }
            continue;
        }
        std::fprintf(stderr, "twow-voice-tts: unknown argument\n");
        return 2;
    }

    worker::ApplyBelowNormalProcessPriority();
    worker::PipeFrameSink sink(stdout);

    std::uint8_t nonce[ipc::kLaunchNonceBytes] = {0};
    std::string helloErr;
    if (!worker::ReadAndValidateLaunchHello(stdin, nonce, helloErr, nullptr)) {
        const std::string reason = helloErr.empty() ? "invalid launch Hello" : helloErr;
        sink.Emit(MakeFatalFrame(0, reason));
        return 1;
    }
    (void)nonce;

    const std::string addonRootNorm = addonRoot.empty() ? std::string() : NormalizeDir(addonRoot);
    const std::string modelDirNorm = modelDir.empty() ? std::string() : NormalizeDir(modelDir);

    TtsEngine engine;
    ClipIndex clips;
    if (!handshakeOnly) {
        std::string initErr;
        if (!engine.Initialize(modelDirNorm, requestedBackend, espeakDataDir, threads, modelCacheMb, initErr)) {
            sink.Emit(MakeFatalFrame(0, initErr.empty() ? "TTS engine initialization failed" : initErr));
            return 1;
        }
        if (engine.backend == worker::TtsBackend::Pocket) {
            clips.Build(addonRootNorm);
        }
    }

    const std::uint32_t caps =
        ((handshakeOnly && requestedBackend != worker::TtsBackend::Pocket) ||
         (!handshakeOnly && engine.backend == worker::TtsBackend::Vits))
            ? static_cast<std::uint32_t>(twow_voice::CAP_LOCAL_TTS_VITS)
            : static_cast<std::uint32_t>(twow_voice::CAP_LOCAL_TTS_POCKET);
    std::vector<std::uint8_t> readyPayload;
    worker::AppendU32LE(readyPayload, 1u);
    worker::AppendU32LE(readyPayload, caps);
    worker::WorkerFrame readyFrame;
    readyFrame.type = ipc::FrameType::Ready;
    readyFrame.jobId = 0;
    readyFrame.payload.swap(readyPayload);
    if (!sink.Emit(readyFrame)) return 1;

    const std::size_t cacheBytes = static_cast<std::size_t>(cacheMb) * 1024u * 1024u;
    PcmCache pcmCache(cacheBytes);
    RefCache refCache;
    TtsEngine* const enginePtr = handshakeOnly ? nullptr : &engine;

    for (;;) {
        worker::WorkerFrame frame;
        bool eof = false;
        std::string readErr;
        if (!worker::ReadFrame(stdin, frame, eof, readErr)) {
            if (eof) return 0;
            worker::WorkerFrame fatal = MakeFatalFrame(
                0, readErr.empty() ? "failed to read worker frame" : readErr);
            sink.Emit(fatal);
            return 1;
        }
        if (frame.type == ipc::FrameType::Quit) {
            return 0;
        }
        if (frame.type == ipc::FrameType::Cancel) {
            // Single-threaded worker: no in-flight job can outlive a completed frame exchange.
            continue;
        }
        if (frame.type == ipc::FrameType::Speak) {
            if (!HandleSpeak(frame, enginePtr, clips, addonRootNorm, modelDirNorm,
                             refCache, pcmCache, sink)) {
                return 1;
            }
            continue;
        }
        sink.Emit(MakeFatalFrame(frame.jobId, "unexpected worker frame type"));
        return 1;
    }
}
