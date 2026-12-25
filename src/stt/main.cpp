// twow-voice-stt - isolated local speech-to-text worker (whisper.cpp + optional Silero VAD)
// Copyright (C) 2026 TwowVoice contributors
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.
//
// C++14-clean. No networking, no model downloads, no raw audio or transcript logging.
// Communicates exclusively over TWV1 binary framed stdin/stdout pipes.

#include <whisper.h>
#include "workers_common/WorkerIpc.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <fcntl.h>
#  include <io.h>
#endif

namespace {

using twow_voice::ipc::FrameType;
using twow_voice::ipc::JobEndStatus;

static constexpr std::size_t kMaxModelDirBytes = 1024;
static constexpr float kLowConfidenceThreshold = 0.5f;
static constexpr std::size_t kMinInferenceSamples = 160; // 10 ms at 16 kHz
static constexpr const char* kVadModelFileName = "ggml-silero-v6.2.0.bin";

struct CliOptions {
    std::string modelDir;
    std::string language = "en";
    std::string modelFilename; // resolved from --model-variant when set
    bool allowAutoDetect = false;
    bool handshakeOnly = false;
    int threads = 2;
    int vadThreads = 2;
};

struct ActiveSttJob {
    bool active = false;
    std::uint32_t jobId = 0;
    std::uint16_t flags = 0;
    std::string lang;
    std::size_t maxSamples = 0;
    bool truncated = false;
    std::vector<float> audio;
};

struct LanguageChoice {
    bool autoDetect = false;
    std::string language;
};

struct InferenceDeps {
    whisper_context* ctx = nullptr;
    whisper_vad_context* vad = nullptr;
    int threads = 2;
    std::string cliLang;
    bool cliAllowAuto = false;
};

struct WhisperContextHolder {
    whisper_context* ptr = nullptr;
    ~WhisperContextHolder() {
        if (ptr != nullptr) whisper_free(ptr);
    }
    WhisperContextHolder() = default;
    WhisperContextHolder(const WhisperContextHolder&) = delete;
    WhisperContextHolder& operator=(const WhisperContextHolder&) = delete;
};

struct VadContextHolder {
    whisper_vad_context* ptr = nullptr;
    ~VadContextHolder() {
        if (ptr != nullptr) whisper_vad_free(ptr);
    }
    VadContextHolder() = default;
    VadContextHolder(const VadContextHolder&) = delete;
    VadContextHolder& operator=(const VadContextHolder&) = delete;
};

void PrintUsage(std::FILE* out) {
    std::fputs(
        "twow-voice-stt - isolated local speech-to-text worker (whisper.cpp)\n"
        "Usage: twow-voice-stt --model-dir <dir> [options]\n"
        "Options:\n"
        "  --model-dir <dir>          Directory containing whisper GGML model files (required)\n"
        "  --language <code>          Default language code (default: en)\n"
        "  --model-variant <variant>  Model file ggml-<variant>.bin or exact <name>.bin\n"
        "  --allow-auto-detect        Allow per-job Whisper language auto-detection\n"
        "  --threads <n>              Whisper inference threads, clamped 1..8 (default: 2)\n"
        "  --vad-threads <n>          Silero VAD threads, clamped 1..4 (default: 2)\n"
        "  --handshake-only           Validate Hello/Ready/Quit without loading weights\n"
        "  --help                     Show this help and exit\n",
        out);
}

bool EndsWithIgnoreCase(const std::string& s, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    if (s.size() < n) return false;
    const std::string tail = twow_voice::worker::AsciiLower(s.substr(s.size() - n));
    return tail == twow_voice::worker::AsciiLower(std::string(suffix));
}

std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    const char last = dir[dir.size() - 1];
    if (last == '/' || last == '\\') return dir + name;
    return dir + "/" + name;
}

bool IsReadableFile(const std::string& path) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) return false;
    char probe = 0;
    const std::size_t n = std::fread(&probe, 1, 1, f);
    (void)n;
    const bool ok = (std::ferror(f) == 0);
    std::fclose(f);
    return ok;
}

bool ParseClampedInt(const std::string& s, int lo, int hi, int& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || end == nullptr || *end != '\0') return false;
    if (v < static_cast<long>(lo)) out = lo;
    else if (v > static_cast<long>(hi)) out = hi;
    else out = static_cast<int>(v);
    return true;
}

bool ValidateLanguageArg(const std::string& raw, std::string& out, std::string& err) {
    const std::string s = twow_voice::worker::AsciiLower(twow_voice::worker::TrimAsciiSpaces(raw));
    if (s.empty() || s.size() > 16) {
        err = "--language must be 1..16 characters";
        return false;
    }
    if (s.front() == '-' || s.back() == '-') {
        err = "--language must not start or end with '-'";
        return false;
    }
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
        if (!ok) {
            err = "--language contains invalid characters";
            return false;
        }
    }
    out = s;
    return true;
}

bool ValidateModelVariant(const std::string& raw, std::string& filenameOut, std::string& err) {
    const std::string v = twow_voice::worker::TrimAsciiSpaces(raw);
    if (v.empty() || v.size() > 128) {
        err = "--model-variant must be 1..128 characters";
        return false;
    }
    if (v.find("..") != std::string::npos) {
        err = "--model-variant must not contain '..'";
        return false;
    }
    if (v[0] == '.') {
        err = "--model-variant must not start with '.'";
        return false;
    }
    for (std::size_t i = 0; i < v.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(v[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            err = "--model-variant contains invalid characters";
            return false;
        }
    }
    if (EndsWithIgnoreCase(v, ".bin")) {
        filenameOut = v;
    } else {
        filenameOut = "ggml-" + v + ".bin";
    }
    return true;
}

bool ParseCli(int argc, char** argv, CliOptions& opts, std::string& err) {
    err.clear();
    for (int i = 1; i < argc; ++i) {
        const char* rawArg = argv[i];
        const std::string arg = (rawArg != nullptr) ? std::string(rawArg) : std::string();
        std::string name = arg;
        std::string inlineValue;
        bool hasInline = false;
        if (arg.size() > 2 && arg[0] == '-' && arg[1] == '-') {
            const std::size_t eq = arg.find('=');
            if (eq != std::string::npos) {
                name = arg.substr(0, eq);
                inlineValue = arg.substr(eq + 1);
                hasInline = true;
            }
        }

        if (name == "--allow-auto-detect" || name == "--handshake-only") {
            if (hasInline) {
                err = name + " does not take a value";
                return false;
            }
            if (name == "--allow-auto-detect") opts.allowAutoDetect = true;
            else opts.handshakeOnly = true;
            continue;
        }

        auto takeValue = [&](std::string& out) -> bool {
            if (hasInline) {
                out = inlineValue;
                return true;
            }
            if (i + 1 >= argc) {
                err = name + " requires a value";
                return false;
            }
            const char* next = argv[++i];
            out = (next != nullptr) ? std::string(next) : std::string();
            return true;
        };

        if (name == "--model-dir") {
            std::string value;
            if (!takeValue(value)) return false;
            if (value.empty() || value.size() > kMaxModelDirBytes ||
                twow_voice::worker::HasDisallowedPathChars(value)) {
                err = "--model-dir path is invalid";
                return false;
            }
            opts.modelDir = value;
        } else if (name == "--language") {
            std::string value;
            if (!takeValue(value)) return false;
            if (!ValidateLanguageArg(value, opts.language, err)) return false;
        } else if (name == "--model-variant") {
            std::string value;
            if (!takeValue(value)) return false;
            if (!ValidateModelVariant(value, opts.modelFilename, err)) return false;
        } else if (name == "--threads") {
            std::string value;
            if (!takeValue(value)) return false;
            if (!ParseClampedInt(value, 1, 8, opts.threads)) {
                err = "--threads requires an integer";
                return false;
            }
        } else if (name == "--vad-threads") {
            std::string value;
            if (!takeValue(value)) return false;
            if (!ParseClampedInt(value, 1, 4, opts.vadThreads)) {
                err = "--vad-threads requires an integer";
                return false;
            }
        } else {
            err = "unknown or unexpected argument: " + name;
            return false;
        }
    }

    if (!opts.handshakeOnly && opts.modelDir.empty()) {
        err = "--model-dir is required";
        return false;
    }
    return true;
}

std::string NormalizeLanguageBase(const std::string& raw) {
    std::string c = twow_voice::worker::AsciiLower(twow_voice::worker::TrimAsciiSpaces(raw));
    const std::size_t comma = c.find(',');
    if (comma != std::string::npos) c = c.substr(0, comma);
    const std::size_t dash = c.find('-');
    if (dash != std::string::npos) c = c.substr(0, dash);
    const std::size_t underscore = c.find('_');
    if (underscore != std::string::npos) c = c.substr(0, underscore);
    return c;
}

LanguageChoice ResolveJobLanguage(const std::string& requested,
                                  std::uint16_t startFlags,
                                  const std::string& cliLang,
                                  bool cliAllowAuto) {
    LanguageChoice out;
    out.autoDetect = false;

    std::string fallback = cliLang;
    if (fallback.empty() || fallback == "auto") {
        fallback = cliAllowAuto ? std::string("auto") : std::string("en");
    }

    const std::string req = twow_voice::worker::AsciiLower(twow_voice::worker::TrimAsciiSpaces(requested));
    const bool jobAllowsAuto =
        ((startFlags & twow_voice::worker::kSttStartFlagAllowAutoDetect) != 0) && cliAllowAuto;

    if (req.empty()) {
        if (fallback == "auto") {
            out.autoDetect = true;
            out.language = "auto";
        } else {
            out.language = fallback;
        }
        return out;
    }
    if (req == "auto") {
        if (jobAllowsAuto) {
            out.autoDetect = true;
            out.language = "auto";
        } else {
            out.language = (fallback == "auto") ? std::string("en") : fallback;
        }
        return out;
    }
    if (jobAllowsAuto && req.find(',') != std::string::npos) {
        out.autoDetect = true;
        out.language = "auto";
        return out;
    }

    const std::string first = NormalizeLanguageBase(req);
    if (!first.empty() && whisper_lang_id(first.c_str()) >= 0) {
        out.language = first;
        return out;
    }

    if (fallback == "auto") {
        out.autoDetect = true;
        out.language = "auto";
    } else {
        out.language = fallback;
    }
    return out;
}

std::string DefaultResultLanguage(const LanguageChoice& lc, const std::string& cliLang) {
    if (!lc.autoDetect && !lc.language.empty() && lc.language != "auto") return lc.language;
    const std::string fallback = NormalizeLanguageBase(cliLang);
    if (!fallback.empty() && fallback != "auto" && whisper_lang_id(fallback.c_str()) >= 0) return fallback;
    return "en";
}

bool EmitFatal(twow_voice::worker::IFrameSink& sink, std::uint32_t jobId, const std::string& message) {
    twow_voice::worker::WorkerFrame frame;
    frame.type = FrameType::Fatal;
    frame.jobId = jobId;
    frame.payload = twow_voice::worker::EncodeErrorMessage(message);
    return sink.Emit(frame);
}

bool EmitEndOfJob(twow_voice::worker::IFrameSink& sink, std::uint32_t jobId, JobEndStatus status) {
    twow_voice::worker::WorkerFrame frame;
    frame.type = FrameType::EndOfJob;
    frame.jobId = jobId;
    frame.payload = twow_voice::worker::EncodeEndPayload(status);
    return sink.Emit(frame);
}

// Reports an error for an already-accepted job: Fatal followed by exactly one EndOfJob(Error).
// Returns false only when the output sink itself failed.
bool ReportJobError(twow_voice::worker::IFrameSink& sink, std::uint32_t jobId, const std::string& message) {
    if (!EmitFatal(sink, jobId, message)) return false;
    return EmitEndOfJob(sink, jobId, JobEndStatus::Error);
}

bool EmitReady(twow_voice::worker::IFrameSink& sink) {
    std::vector<std::uint8_t> payload;
    payload.reserve(sizeof(twow_voice::ipc::ReadyPayload));
    twow_voice::worker::AppendU32LE(payload, 1u);
    twow_voice::worker::AppendU32LE(
        payload, static_cast<std::uint32_t>(twow_voice::CAP_LOCAL_STT_WHISPER));
    if (payload.size() != sizeof(twow_voice::ipc::ReadyPayload)) return false;
    twow_voice::worker::WorkerFrame frame;
    frame.type = FrameType::Ready;
    frame.jobId = 0;
    frame.payload.swap(payload);
    return sink.Emit(frame);
}

bool ResolveModelPath(const CliOptions& opts, std::string& outPath, std::string& err) {
    outPath.clear();
    if (!opts.modelFilename.empty()) {
        const std::string candidate = JoinPath(opts.modelDir, opts.modelFilename);
        if (IsReadableFile(candidate)) {
            outPath = candidate;
            return true;
        }
        err = "configured whisper model file not found: " + opts.modelFilename;
        return false;
    }
    static const char* const kCandidates[] = {
        "ggml-base-q8_0.bin",
        "ggml-small-q8_0.bin",
        "ggml-tiny-q8_0.bin"
    };
    for (std::size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); ++i) {
        const std::string candidate = JoinPath(opts.modelDir, kCandidates[i]);
        if (IsReadableFile(candidate)) {
            outPath = candidate;
            return true;
        }
    }
    err = "no whisper model file found in --model-dir (expected ggml-base-q8_0.bin, "
          "ggml-small-q8_0.bin or ggml-tiny-q8_0.bin)";
    return false;
}

// Processes an accepted utterance and emits SttResult + EndOfJob(Ok), or Fatal + EndOfJob(Error).
// Returns false only when the output sink failed.
bool ProcessUtterance(ActiveSttJob& job, const InferenceDeps& deps, twow_voice::worker::IFrameSink& sink) {
    const LanguageChoice lc =
        ResolveJobLanguage(job.lang, job.flags, deps.cliLang, deps.cliAllowAuto);
    const std::string baseLang = DefaultResultLanguage(lc, deps.cliLang);
    const bool audioTruncated = job.truncated;

    auto emitNoSpeech = [&]() -> bool {
        twow_voice::worker::SttResultPayload res;
        res.version = twow_voice::worker::kWorkerPayloadVersion;
        std::uint8_t flags = twow_voice::worker::kSttResultFlagNoSpeech;
        if (audioTruncated) flags = static_cast<std::uint8_t>(flags | twow_voice::worker::kSttResultFlagTruncated);
        res.flags = flags;
        res.confidence = 0.0f;
        res.lang = baseLang;
        res.text.clear();

        std::vector<std::uint8_t> bytes;
        std::string encErr;
        if (!twow_voice::worker::EncodeSttResultPayload(res, bytes, &encErr)) {
            return ReportJobError(sink, job.jobId, "failed to encode STT result");
        }
        twow_voice::worker::WorkerFrame frame;
        frame.type = FrameType::SttResult;
        frame.jobId = job.jobId;
        frame.payload.swap(bytes);
        if (!sink.Emit(frame)) return false;
        return EmitEndOfJob(sink, job.jobId, JobEndStatus::Ok);
    };

    if (job.audio.size() < kMinInferenceSamples) {
        return emitNoSpeech();
    }

    if (deps.vad != nullptr) {
        whisper_vad_reset_state(deps.vad);
        const bool hasSpeech = whisper_vad_detect_speech(
            deps.vad, job.audio.data(), static_cast<int>(job.audio.size()));
        if (!hasSpeech) return emitNoSpeech();
    }

    if (deps.ctx == nullptr) {
        return ReportJobError(sink, job.jobId, "whisper model is not loaded");
    }

    whisper_full_params wparams = whisper_full_default_params(WHISPER_SAMPLING_GREEDY);
    wparams.strategy = WHISPER_SAMPLING_GREEDY;
    wparams.n_threads = deps.threads;
    wparams.translate = false;
    wparams.no_context = true;
    wparams.no_timestamps = true;
    wparams.single_segment = false;
    wparams.print_special = false;
    wparams.print_progress = false;
    wparams.print_realtime = false;
    wparams.print_timestamps = false;
    wparams.vad = false;
    wparams.detect_language = lc.autoDetect;
    wparams.language = lc.autoDetect ? "auto" : lc.language.c_str();

    const int nSamples = static_cast<int>(job.audio.size());
    const int rc = whisper_full(deps.ctx, wparams, job.audio.data(), nSamples);
    if (rc != 0) {
        return ReportJobError(sink, job.jobId, "whisper_full failed");
    }

    std::string resultLang = baseLang;
    const int langId = whisper_full_lang_id(deps.ctx);
    if (langId >= 0) {
        const char* langStr = whisper_lang_str(langId);
        if (langStr != nullptr) {
            const std::string candidate(langStr);
            if (!candidate.empty() && candidate.size() <= 16 &&
                twow_voice::worker::ValidateUtf8(candidate)) {
                resultLang = candidate;
            }
        }
    }

    std::string rawText;
    const int nSegments = whisper_full_n_segments(deps.ctx);
    float confSum = 0.0f;
    int confCount = 0;
    for (int i = 0; i < nSegments; ++i) {
        const char* segText = whisper_full_get_segment_text(deps.ctx, i);
        if (segText != nullptr) rawText.append(segText);
        float noSpeech = whisper_full_get_segment_no_speech_prob(deps.ctx, i);
        if (!std::isfinite(noSpeech)) noSpeech = 1.0f;
        noSpeech = std::max(0.0f, std::min(1.0f, noSpeech));
        confSum += 1.0f - noSpeech;
        ++confCount;
    }
    float confidence = 0.0f;
    if (confCount > 0) {
        confidence = confSum / static_cast<float>(confCount);
        if (!std::isfinite(confidence)) confidence = 0.0f;
        confidence = std::max(0.0f, std::min(1.0f, confidence));
    }

    std::string cleanText;
    bool textTruncated = false;
    std::string sanitizeErr;
    if (!twow_voice::worker::SanitizeTranscriptText(rawText, cleanText, textTruncated, sanitizeErr)) {
        return ReportJobError(sink, job.jobId, "transcript sanitization failed");
    }

    const bool noSpeech = cleanText.empty();
    std::uint8_t flags = 0;
    if (noSpeech) flags = static_cast<std::uint8_t>(flags | twow_voice::worker::kSttResultFlagNoSpeech);
    if (audioTruncated || textTruncated) {
        flags = static_cast<std::uint8_t>(flags | twow_voice::worker::kSttResultFlagTruncated);
    }
    if (!noSpeech && confidence < kLowConfidenceThreshold) {
        flags = static_cast<std::uint8_t>(flags | twow_voice::worker::kSttResultFlagLowConfidence);
    }

    twow_voice::worker::SttResultPayload res;
    res.version = twow_voice::worker::kWorkerPayloadVersion;
    res.flags = flags;
    res.confidence = confidence;
    res.lang = resultLang;
    res.text = cleanText;

    std::vector<std::uint8_t> bytes;
    std::string encErr;
    if (!twow_voice::worker::EncodeSttResultPayload(res, bytes, &encErr)) {
        return ReportJobError(sink, job.jobId, "failed to encode STT result");
    }
    twow_voice::worker::WorkerFrame frame;
    frame.type = FrameType::SttResult;
    frame.jobId = job.jobId;
    frame.payload.swap(bytes);
    if (!sink.Emit(frame)) return false;
    return EmitEndOfJob(sink, job.jobId, JobEndStatus::Ok);
}

} // namespace

int main(int argc, char** argv) {
    // 1. Binary stdin/stdout before any frame I/O (Windows text-mode translation must be disabled).
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    twow_voice::worker::ApplyBelowNormalProcessPriority();

    // 2. Early --help / -h handling (exits 0 without touching the IPC handshake).
    for (int i = 1; i < argc; ++i) {
        if (argv[i] == nullptr) continue;
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            PrintUsage(stdout);
            return 0;
        }
    }

    twow_voice::worker::PipeFrameSink sink(stdout);

    auto failStartup = [&](const std::string& message) -> int {
        std::fprintf(stderr, "twow-voice-stt: %s\n", message.c_str());
        EmitFatal(sink, 0, message);
        return 1;
    };

    CliOptions opts;
    std::string cliErr;
    if (!ParseCli(argc, argv, opts, cliErr)) {
        return failStartup(cliErr.empty() ? "invalid command line" : cliErr);
    }

    // 3. Mandatory first Host -> Worker Hello frame (nonce carried only over the inherited pipe).
    std::uint8_t nonce[twow_voice::ipc::kLaunchNonceBytes];
    std::memset(nonce, 0, sizeof(nonce));
    std::string helloErr;
    bool helloEof = false;
    if (!twow_voice::worker::ReadAndValidateLaunchHello(stdin, nonce, helloErr, &helloEof)) {
        return failStartup(helloErr.empty() ? "invalid launch Hello frame" : helloErr);
    }
    std::memset(nonce, 0, sizeof(nonce));

    WhisperContextHolder whisperCtx;
    VadContextHolder vadCtx;

    if (!opts.handshakeOnly) {
        if (opts.language != "auto") {
            const std::string baseLang = NormalizeLanguageBase(opts.language);
            if (baseLang.empty() || whisper_lang_id(baseLang.c_str()) < 0) {
                return failStartup("unsupported --language code");
            }
            opts.language = baseLang;
        }

        std::string modelPath;
        std::string modelErr;
        if (!ResolveModelPath(opts, modelPath, modelErr)) {
            return failStartup(modelErr.empty() ? "whisper model file not found" : modelErr);
        }

        whisper_context_params cparams = whisper_context_default_params();
        cparams.use_gpu = false;
        cparams.flash_attn = false;
        whisperCtx.ptr = whisper_init_from_file_with_params(modelPath.c_str(), cparams);
        if (whisperCtx.ptr == nullptr) {
            return failStartup("failed to initialize whisper model");
        }

        const std::string vadPath = JoinPath(opts.modelDir, kVadModelFileName);
        if (IsReadableFile(vadPath)) {
            whisper_vad_context_params vparams = whisper_vad_default_context_params();
            vparams.n_threads = opts.vadThreads;
            vparams.use_gpu = false;
            vadCtx.ptr = whisper_vad_init_from_file_with_params(vadPath.c_str(), vparams);
            // Optional: continue without VAD if initialization fails.
        }
    }

    // 4. Ready (8-byte LE ReadyPayload: protocolVersion=1, capabilities=CAP_LOCAL_STT_WHISPER).
    if (!EmitReady(sink)) {
        return 1;
    }

    InferenceDeps deps;
    deps.ctx = whisperCtx.ptr;
    deps.vad = vadCtx.ptr;
    deps.threads = opts.threads;
    deps.cliLang = opts.language;
    deps.cliAllowAuto = opts.allowAutoDetect;

    ActiveSttJob job;
    bool running = true;
    bool sinkOk = true;
    int exitCode = 0;

    while (running && sinkOk) {
        twow_voice::worker::WorkerFrame frame;
        bool eof = false;
        std::string readErr;
        if (!twow_voice::worker::ReadFrame(stdin, frame, eof, readErr)) {
            if (eof) break;
            EmitFatal(sink, 0, readErr.empty() ? "failed to read worker frame" : readErr);
            exitCode = 1;
            break;
        }

        switch (frame.type) {
        case FrameType::Quit: {
            if (job.active) {
                if (!EmitEndOfJob(sink, job.jobId, JobEndStatus::Cancelled)) {
                    sinkOk = false;
                    break;
                }
                job = ActiveSttJob();
            }
            running = false;
            break;
        }
        case FrameType::Cancel: {
            if (job.active && (frame.jobId == 0 || frame.jobId == job.jobId)) {
                if (!EmitEndOfJob(sink, job.jobId, JobEndStatus::Cancelled)) {
                    sinkOk = false;
                    break;
                }
                job = ActiveSttJob();
            }
            break;
        }
        case FrameType::SttStart: {
            if (job.active) {
                // Superseded accepted job must still receive exactly one EndOfJob.
                if (!EmitEndOfJob(sink, job.jobId, JobEndStatus::Cancelled)) {
                    sinkOk = false;
                    break;
                }
                job = ActiveSttJob();
            }

            twow_voice::worker::SttStartPayload sp;
            std::string decErr;
            if (!twow_voice::worker::DecodeSttStartPayload(
                    frame.payload.empty() ? nullptr : frame.payload.data(),
                    frame.payload.size(), sp, &decErr)) {
                if (!EmitFatal(sink, frame.jobId,
                               decErr.empty() ? "invalid SttStart payload" : decErr)) {
                    sinkOk = false;
                }
                break;
            }
            if (frame.jobId == 0) {
                if (!EmitFatal(sink, 0, "SttStart jobId must be non-zero")) sinkOk = false;
                break;
            }
            if (sp.sampleRate != twow_voice::kSttSampleRateHz) {
                if (!EmitFatal(sink, frame.jobId, "SttStart sampleRate must be 16000 Hz")) sinkOk = false;
                break;
            }
            if (!(sp.maxSeconds >= 0.0f)) {
                if (!EmitFatal(sink, frame.jobId, "SttStart maxSeconds must be non-negative")) sinkOk = false;
                break;
            }
            const double cappedSeconds = std::min<double>(
                static_cast<double>(sp.maxSeconds),
                static_cast<double>(twow_voice::kHardMaxUtteranceSeconds));
            const std::size_t maxSamples = static_cast<std::size_t>(
                cappedSeconds * static_cast<double>(twow_voice::kSttSampleRateHz));

            job = ActiveSttJob();
            job.active = true;
            job.jobId = frame.jobId;
            job.flags = sp.flags;
            job.lang = sp.lang;
            job.maxSamples = maxSamples;
            job.truncated = false;
            job.audio.reserve(std::min<std::size_t>(maxSamples, 160000u));
            break;
        }
        case FrameType::SttAudio16k: {
            if (!job.active || frame.jobId != job.jobId) break;
            if ((frame.payload.size() % sizeof(float)) != 0) {
                sinkOk = ReportJobError(sink, job.jobId,
                                        "SttAudio16k payload length is not a multiple of 4 bytes");
                job = ActiveSttJob();
                break;
            }
            const std::size_t sampleCount = frame.payload.size() / sizeof(float);
            const std::uint8_t* data = frame.payload.data();
            for (std::size_t i = 0; i < sampleCount; ++i) {
                const std::uint32_t bits =
                    static_cast<std::uint32_t>(data[i * 4]) |
                    (static_cast<std::uint32_t>(data[i * 4 + 1]) << 8) |
                    (static_cast<std::uint32_t>(data[i * 4 + 2]) << 16) |
                    (static_cast<std::uint32_t>(data[i * 4 + 3]) << 24);
                float sample = 0.0f;
                std::memcpy(&sample, &bits, sizeof(sample));
                if (!std::isfinite(sample)) sample = 0.0f;
                if (job.audio.size() >= job.maxSamples) {
                    job.truncated = true;
                    break;
                }
                job.audio.push_back(sample);
            }
            break;
        }
        case FrameType::SttEnd: {
            if (!job.active || frame.jobId != job.jobId) break;
            if (!frame.payload.empty()) {
                sinkOk = ReportJobError(sink, job.jobId, "SttEnd payload must be empty");
                job = ActiveSttJob();
                break;
            }
            if (opts.handshakeOnly) {
                sinkOk = ReportJobError(sink, job.jobId, "STT model is not loaded (handshake-only mode)");
                job = ActiveSttJob();
                break;
            }
            const bool ok = ProcessUtterance(job, deps, sink);
            job = ActiveSttJob();
            if (!ok) sinkOk = false;
            break;
        }
        default: {
            if (!EmitFatal(sink, frame.jobId, "unsupported frame type for STT worker")) {
                sinkOk = false;
            }
            break;
        }
        }
    }

    if (!sinkOk) exitCode = 1;
    return exitCode;
}
