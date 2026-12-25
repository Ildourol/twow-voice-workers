# twow-voice-workers

Standalone **GPL-3.0** companion repository for
[`Ildourol/mod-twow-voice-integration`](https://github.com/Ildourol/mod-twow-voice-integration)
(GPL-2.0). It builds the two isolated local-audio subprocess workers used by the
integration module:

| Worker | Direction | Runtime | Output |
|---|---|---|---|
| `twow-voice-stt` | 16 kHz mono float32 speech -> UTF-8 text | `whisper.cpp` + optional Silero VAD pre-gate | `SttResult` transcript, confidence, flags |
| `twow-voice-tts` | UTF-8 text -> speech | `sherpa-onnx` PocketTTS + `miniaudio` reference-clip decoding | 24 kHz mono int16 PCM (`AudioPcm24k` frames) |

Both programs are native executables with their inference libraries linked statically.
They make **no network calls**, do **no model downloads**, load only explicitly supplied
local model files, and log no raw audio or transcript text. Communication with the host
happens exclusively over framed **`TWV1`** binary `stdin`/`stdout` pipes.

## License and process-isolation boundary

This repository and the workers built from it are licensed under the **GNU General
Public License, version 3 (GPL-3.0)**. See [`LICENSE`](LICENSE) and
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

- **Never link `twow-voice-tts`, `sherpa-onnx`, ONNX Runtime, `miniaudio`, or any other
  GPL-3.0 worker code into `mangosd`** or into the GPL-2.0
  `mod-twow-voice-integration` module. `twow-voice-tts` is a separate GPL-3.0 program.
- `mangosd` launches the workers as isolated OS subprocesses and exchanges bytes only
  through the documented `TWV1` pipe protocol. The host side of that boundary lives in
  `include/TwowVoice/LocalIpcProtocol.hpp`; the worker-side codecs and sanitizers live
  in `include/workers_common/WorkerIpc.hpp`.
- `twow-voice-tts` statically links Apache-2.0 `sherpa-onnx` (with MIT ONNX Runtime) and
  Unlicense/MIT-0 `miniaudio`. Keeping that binary out of the GPL-2.0 server process is
  required both for license compatibility and for process isolation.
- Workers lower their own scheduling priority (`nice(5)` on POSIX,
  `BELOW_NORMAL_PRIORITY_CLASS` on Windows) so inference does not starve the host.

## Repository layout

```text
include/TwowVoice/             Shared protocol constants (LocalIpcProtocol.hpp, VoiceProtocol.hpp)
include/workers_common/        TWV1 frame/payload codecs, sanitizers, path sandbox
src/stt/                       twow-voice-stt worker
src/tts/                       twow-voice-tts worker
src/tests/                     Standalone ipc_smoke_test.cpp (twow-voice-workers-tests)
scripts/fetch-deps.sh          Fetches pinned third-party dependencies into deps/
.github/workflows/             Linux x64 + ARM64 CI build workflow
CMakeLists.txt                 Worker and test targets
```

## Pinned dependencies

| Dependency | Revision | License | Used by |
|---|---|---|---|
| [`ggml-org/whisper.cpp`](https://github.com/ggml-org/whisper.cpp) | `c331e9ca30b539cb5104150cabd654b6d6cd011c` | MIT | `twow-voice-stt` (static, CPU-only, no server/curl/SDL2/GPU) |
| [`k2-fsa/sherpa-onnx`](https://github.com/k2-fsa/sherpa-onnx) | `5e66ba3db9e93f1b76a7ae748f15e343ecbb6786` (`v2.0.4`) | Apache-2.0 | `twow-voice-tts` (static C API/core + static ONNX Runtime, MIT) |
| [`mackron/miniaudio`](https://github.com/mackron/miniaudio) | `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` | Unlicense OR MIT-0 | `twow-voice-tts` (decoder-only single header) |

`scripts/fetch-deps.sh` checks out the exact `whisper.cpp` and `miniaudio` commits and
downloads the `v2.0.4` static Linux archive for the requested architecture from the
sherpa-onnx GitHub release. No dependency source tree is committed to this repository.
See [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for license texts and notices.

## Build on Linux

### Prerequisites

- Linux `x86_64` or `aarch64`
- CMake 3.16 or newer, a C++14-capable compiler (`g++` or `clang++`), GNU Make or Ninja
- `git`, `tar`, `bzip2`, `curl` or `wget` for `scripts/fetch-deps.sh`
- `file` and `binutils` (`ldd`, `sha256sum`) for post-build verification (installed by CI)
- Optional: `python3` for the live `--handshake-only` pipe check

On Ubuntu 24.04 (x64 or ARM64):

```bash
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  build-essential cmake git curl ca-certificates tar bzip2 file binutils python3
```

### Quick start (CI-equivalent)

```bash
git clone https://github.com/Ildourol/twow-voice-workers.git
cd twow-voice-workers

# Fetch pinned deps into ./deps for this machine's architecture.
bash scripts/fetch-deps.sh

cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DTWOW_DEPS_DIR="$PWD/deps" \
  -DTWOW_BUILD_WORKER_TESTS=ON

cmake --build build --parallel "$(nproc)" \
  --target twow-voice-stt twow-voice-tts twow-voice-workers-tests
```

The built executables are `build/twow-voice-stt`, `build/twow-voice-tts`, and
`build/twow-voice-workers-tests`.

`scripts/fetch-deps.sh` options:

```text
--deps-dir <dir>     Dependency root (default: <repo>/deps)
--arch <arch>        auto | aarch64 | x86_64 (default: auto)
--skip-sherpa        Skip sherpa-onnx static archive download/extraction
--skip-whisper       Skip whisper.cpp checkout
--skip-miniaudio     Skip miniaudio checkout
-h, --help           Show help
```

### Manual or offline dependency paths

If dependencies are already staged (for example from an internal mirror or offline
bundle), skip `fetch-deps.sh` and pass their locations to CMake:

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DTWOW_WHISPER_DIR="/opt/twow-deps/whisper.cpp" \
  -DTWOW_SHERPA_INCLUDE_DIR="/opt/twow-deps/sherpa-static/include" \
  -DTWOW_SHERPA_LIB_DIR="/opt/twow-deps/sherpa-static/lib" \
  -DTWOW_MINIAUDIO_DIR="/opt/twow-deps/miniaudio" \
  -DTWOW_BUILD_WORKER_TESTS=ON

cmake --build build --parallel "$(nproc)" \
  --target twow-voice-stt twow-voice-tts twow-voice-workers-tests
```

| CMake cache variable | Default | Purpose |
|---|---|---|
| `TWOW_DEPS_DIR` | `<repo>/deps` | Root containing the pinned dependencies |
| `TWOW_WHISPER_DIR` | `${TWOW_DEPS_DIR}/whisper.cpp` | whisper.cpp checkout (must contain `CMakeLists.txt`) |
| `TWOW_SHERPA_INCLUDE_DIR` | `${TWOW_DEPS_DIR}/sherpa-static/include` | Directory containing sherpa-onnx public headers |
| `TWOW_SHERPA_LIB_DIR` | `${TWOW_DEPS_DIR}/sherpa-static/lib` | Directory containing static `sherpa-onnx` / ONNX Runtime archives (`*.a`; shared-ABI `*_shared*` names are skipped) |
| `TWOW_SHERPA_STATIC_LIBS` | empty | Optional explicit semicolon- or space-separated archive list/names |
| `TWOW_MINIAUDIO_DIR` | `${TWOW_DEPS_DIR}/miniaudio` | Checkout containing `miniaudio.h` |
| `TWOW_BUILD_WORKER_TESTS` | `ON` | Build `twow-voice-workers-tests` and register it with CTest |

`CMakeLists.txt` forces `whisper.cpp` to build statically and CPU-only with tests,
examples, server, curl, SDL2, CUDA, Vulkan, Metal, OpenCL, and host-specific native tuning
disabled.

### Install into a prefix

```bash
cmake --install build --prefix "$PWD/dist/worker"
# Layout: dist/worker/bin/twow-voice-stt
#         dist/worker/bin/twow-voice-tts
#         dist/worker/bin/twow-voice-workers-tests   (when TWOW_BUILD_WORKER_TESTS=ON)
```

## Tests

`twow-voice-workers-tests` is a standalone, zero-external-dependency C++14 binary. Run it
directly, or through CTest after configuration:

```bash
./build/twow-voice-workers-tests
ctest --test-dir build --output-on-failure
```

It exercises the worker IPC surface without any model weights:

- little-endian byte codecs, frame encode/decode, size limits, and `EndOfJob` payloads;
- mandatory launch `Hello` validation (frame type, `jobId == 0`, 36-byte payload,
  protocol version, non-zero 32-byte nonce);
- `Speak`, `SttStart`, and `SttResult` payload round trips and malformed/oversized input
  rejection;
- UTF-8 validation, transcript normalization/truncation, spoken-text sanitization and
  bounds;
- addon-relative reference path sandboxing (absolute paths, traversal, colons/ADS,
  Windows reserved device names, control characters, length limits) and the
  `.mp3`/`.wav` reference extension allowlist.

The Linux CI workflow additionally runs a live subprocess smoke test of both compiled
workers with `--handshake-only` (described below).

## Worker CLI

Both workers use binary framed IPC on `stdin`/`stdout`; diagnostics and startup failures
go to `stderr`, and protocol errors are also emitted as `Fatal` (`'X'`) frames. They do
not accept positional arguments.

- `twow-voice-stt` accepts both `--name value` and `--name=value` for value options;
  invalid/unknown arguments emit a `Fatal` frame and exit non-zero.
- `twow-voice-tts` accepts only `--name value` (not `--name=value`); invalid/unknown
  arguments print a diagnostic to `stderr` and exit with code `2`.

### Common flags

| Flag | Behavior |
|---|---|
| `-h`, `--help` | Print usage to `stdout` and exit `0` before reading any IPC frame. |
| `--handshake-only` | Require and validate the launch `Hello` and emit `Ready` without loading model weights or scanning voice clips. The frame loop still runs; transcription/synthesis jobs fail closed, while `Quit` or `stdin` EOF exits `0`. Used by CI and deployment diagnostics. |

`--handshake-only` still requires a valid `TWV1` `Hello` frame on `stdin` (normally sent
by the host); running the binary bare in a terminal will wait for binary input. It is not
a substitute for a normal inference startup check.

### `twow-voice-stt`

```text
twow-voice-stt --model-dir <dir> [options]
```

| Flag | Default | Description |
|---|---|---|
| `--model-dir <dir>` | required (unless `--handshake-only`) | Directory containing the Whisper GGML model and, optionally, `ggml-silero-v6.2.0.bin`. Without `--model-variant`, the first readable file among `ggml-base-q8_0.bin`, `ggml-small-q8_0.bin`, and `ggml-tiny-q8_0.bin` is used. If the Silero VAD file is readable it is loaded as a pre-gate; if absent or if VAD initialization fails, the worker continues without VAD. |
| `--model-variant <variant>` | auto-detect by the priority above | Selects `ggml-<variant>.bin` inside `--model-dir`; an exact `*.bin` filename is also accepted. Examples: `base-q8_0`, `tiny-q8_0`, `small-q8_0`. |
| `--language <code>` | `en` | Default Whisper language. Must be a supported Whisper language code (case-insensitive, base tag before `-`/`_`/`,`). Per-job auto-detection requires **both** `--allow-auto-detect` and the job's `SttStart` auto-detect flag. |
| `--allow-auto-detect` | off | Opts in to host-requested per-job language auto-detection. |
| `--threads <n>` | `2` | Whisper inference threads, clamped to `1..8`. |
| `--vad-threads <n>` | `2` | Silero VAD threads, clamped to `1..4`. |
| `--handshake-only` | off | Perform `Hello`/`Ready` shutdown handshake without loading weights; STT jobs fail with `Fatal` + `EndOfJob(Error)`. |
| `--help`, `-h` | — | Show usage and exit `0`. |

The STT worker accepts `SttStart` -> `SttAudio16k`* -> `SttEnd` jobs. Audio must be
16 kHz mono float32 LE and is capped at 60 seconds (or the job's smaller `maxSeconds`).
A `SttResult` frame carries the sanitized transcript, confidence, language, and flags
(`low confidence`, `no speech`, `truncated`, `tainted by playback`); every accepted job
ends with exactly one `EndOfJob`.

### `twow-voice-tts`

```text
twow-voice-tts --model <dir> [--addon-root <dir>] [options]
```

| Flag | Default | Description |
|---|---|---|
| `--model <dir>` | required (unless `--handshake-only`) | Directory containing the seven PocketTTS ONNX/JSON files listed under [Models, weights, and voice clips](#models-weights-and-voice-clips). |
| `--addon-root <dir>` | empty | Root directory holding `voices/*.mp3` reference clips. Addon-relative reference paths are resolved and sandboxed against this root. It is needed for normal addon voice clips; without it (or if no clip matches) the worker falls back to `loona.wav`/`bria.wav` in `--model`, and fails the `Speak` job if no reference clip is available. |
| `--threads <n>` | `1` | ONNX Runtime synthesis threads, clamped to `1..2`. |
| `--cache-mb <n>` | `64` | In-process PCM cache budget in MiB, clamped to `0..512`; `0` disables the cache. |
| `--handshake-only` | off | Perform `Hello`/`Ready`/`Quit` handshake without loading ONNX or scanning clips; `Speak` jobs fail with `Fatal` + `EndOfJob(Error)`. |
| `--help`, `-h` | — | Show usage and exit `0`. |

The TTS worker accepts `Speak` jobs and streams 24 kHz mono int16 LE PCM in
`AudioPcm24k` frames (up to 8,192 samples per frame), ending every accepted job with
exactly one `EndOfJob`. Output is hard-capped at 30 seconds of PCM per utterance
(720,000 samples); exceeding the cap emits `EndOfJob(PcmCapExceeded)`. Reference clips
are restricted to `.mp3` and `.wav` and must be regular, non-symlink files under the
addon root or the explicit model-directory fallbacks.

## Models, weights, and voice clips

**Nothing in this section is bundled in git, and no worker downloads it.** The worker
processes perform zero network I/O. Obtain, verify (for example with SHA-256), and stage
the files yourself, then pass the directories via CLI flags.

A typical staging layout under the server's working directory:

```text
voice_models/
  stt/
    ggml-base-q8_0.bin              # Whisper GGML (base-q8_0 default; tiny/small optional)
    ggml-silero-v6.2.0.bin          # optional Silero VAD pre-gate
  tts/
    encoder.onnx
    decoder.int8.onnx               # fallback name: decoder.onnx
    lm_flow.int8.onnx               # fallback name: lm_flow.onnx
    lm_main.int8.onnx               # fallback name: lm_main.onnx
    text_conditioner.onnx
    vocab.json
    token_scores.json
  voices/
    *.mp3                           # optional 120 CompanionVoice reference clips
```

- **Whisper GGML weights** are separate from this repository and must be supplied in
  `--model-dir`. `base-q8_0` is the default expected file; `--model-variant tiny-q8_0`
  or `small-q8_0` select alternatives.
- **Silero VAD weights** (`ggml-silero-v6.2.0.bin`) live alongside the Whisper model and
  are optional; without them the worker transcribes without the VAD pre-gate.
- **PocketTTS ONNX weights** come from the upstream PocketTTS model exports packaged for
  sherpa-onnx. The weights are **CC BY 4.0** (gated upstream, with use-policy/consent
  terms); see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for attribution. All
  seven files above must be placed directly in the `--model` directory (not nested in an
  extra archive directory).
- **Optional 120 `.mp3` reference clips** come from
  [`Crono141/CompanionVoice`](https://github.com/Crono141/CompanionVoice) under
  **GPL-3.0**. They are not included here. Stage them under the `--addon-root` layout
  expected by the host (for example `voice_models/voices/`). Do not add non-commercial
  CC BY-NC 4.0 embeddings or unconsented real-person voices to a voice pack.

## `TWV1` pipe protocol

`include/TwowVoice/LocalIpcProtocol.hpp` and `include/workers_common/WorkerIpc.hpp` are
the source of truth. Frame layout (little-endian):

```text
uint32 magic       = 0x54575631 ("TWV1")
uint8  type        (FrameType)
uint32 jobId       0 for launch/control frames, non-zero for jobs
uint32 payloadLen  <= 1,048,576 bytes (1 MiB)
uint8  payload[payloadLen]
```

Header size is 13 bytes. Key frames:

| Type | Byte | Direction | Purpose |
|---|---|---|---|
| `Hello` | `0x01` | Host -> Worker | Mandatory first frame; `jobId=0`, 36-byte payload (`u32 protocolVersion=1` + 32-byte non-zero launch nonce). |
| `Ready` | `'R'` | Worker -> Host | 8-byte payload: protocol version `1` + capability bitmask (`CAP_LOCAL_STT_WHISPER` = `0x04` for STT, `CAP_LOCAL_TTS_POCKET` = `0x02` for TTS). |
| `SttStart` / `SttAudio16k`* / `SttEnd` | `0x10` / `0x11` / `0x12` | Host -> STT | Start job (16 kHz mono float32), append PCM, finish utterance. |
| `SttResult` | `0x13` | STT -> Host | Transcript result payload; followed by `EndOfJob`. |
| `Speak` | `'S'` | Host -> TTS | Versioned speak request (text, voice key, optional addon-relative reference path, speed, expiry). |
| `AudioPcm24k` | `'A'` | TTS -> Host | 24 kHz mono int16 LE PCM chunk. |
| `EndOfJob` | `'E'` | Worker -> Host | Mandatory 1-byte `JobEndStatus` (`0=Ok, 1=Cancelled, 2=Expired, 3=Error, 4=PcmCapExceeded`) for every accepted job. |
| `Cancel` / `Quit` | `'C'` / `'Q'` | Host -> Worker | Cancel a job (or all with `jobId=0`) / graceful shutdown. |
| `Fatal` | `'X'` | Worker -> Host | Bounded UTF-8 diagnostic; an error for an accepted job is followed by exactly one `EndOfJob(Error)`. |

Launch nonces travel only in the framed `Hello` over the inherited pipe, never in
process arguments. A missing or invalid `Hello` causes a `Fatal` diagnostic and non-zero
exit before `Ready`.

### Live `--handshake-only` check

This is the same handshake shape used by CI: send `Hello`, expect an 8-byte `Ready` with
`jobId=0`, then send `Quit` and require exit code `0`.

```bash
python3 - ./build/twow-voice-stt <<'PY'
import struct, subprocess, sys
MAGIC, HDR = 0x54575631, struct.Struct("<IBII")
p = subprocess.Popen([sys.argv[1], "--handshake-only"],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE)
hello = struct.pack("<I", 1) + bytes(range(1, 33))
p.stdin.write(HDR.pack(MAGIC, 0x01, 0, len(hello)) + hello)
p.stdin.flush()
hdr = p.stdout.read(HDR.size)
magic, typ, job_id, length = HDR.unpack(hdr)
payload = p.stdout.read(length)
assert (magic, typ, job_id, length) == (MAGIC, ord("R"), 0, 8), (magic, typ, job_id, length, payload)
p.stdin.write(HDR.pack(MAGIC, ord("Q"), 0, 0))
p.stdin.flush()
p.stdin.close()
assert p.wait(timeout=30) == 0
print("handshake OK:", struct.unpack("<II", payload))
PY
```

Use `./build/twow-voice-tts` in place of `twow-voice-stt` to check the TTS worker the same
way.

## Using the workers from `mod-twow-voice-integration`

Stage the binaries in the server's `bin` directory (or any directory) and point the
GPL-2.0 module at them. Example for a Linux server launched from `<prefix>/bin`:

```ini
TwowVoiceIntegration.ServerOffload.Enabled = 1
TwowVoiceIntegration.ServerOffload.TtsBackend = worker
TwowVoiceIntegration.ServerOffload.SttBackend = worker
TwowVoiceIntegration.ServerOffload.TtsWorkerPath = ./twow-voice-tts
TwowVoiceIntegration.ServerOffload.SttWorkerPath = ./twow-voice-stt
TwowVoiceIntegration.ServerOffload.TtsModelDir = voice_models/tts
TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot = voice_models
TwowVoiceIntegration.ServerOffload.SttModelDir = voice_models/stt
```

The host launches STT with flags including `--model-dir`, `--language`,
`--model-variant`, `--allow-auto-detect`, `--threads`, and `--vad-threads`; it launches
TTS with `--model`, `--addon-root`, `--threads`, and optionally `--cache-mb 0` when the
server-side PCM cache is active. Relative paths resolve against `mangosd`'s current
working directory, so either start `mangosd` from `<prefix>/bin` or use absolute paths in
the module configuration.

## Continuous integration

Workflow: [`.github/workflows/build-linux-workers.yml`](.github/workflows/build-linux-workers.yml)
(`Build Linux Voice Workers`). It runs on pushes to `main`, tags matching `v*` or `V*`,
pull requests, and `workflow_dispatch`.

| Runner | Matrix `arch` | Platform | Expected ELF | Artifact |
|---|---|---|---|---|
| `ubuntu-24.04-arm` | `linux-arm64` | `aarch64` | `ARM aarch64` | `twow-voice-workers-linux-arm64` |
| `ubuntu-24.04` | `linux-x64` | `x86_64` | `x86-64` | `twow-voice-workers-linux-x64` |

Each job:

1. fetches the pinned dependencies with `scripts/fetch-deps.sh --arch <platform>`;
2. configures `Release` with `TWOW_BUILD_WORKER_TESTS=ON`;
3. builds `twow-voice-stt`, `twow-voice-tts`, and `twow-voice-workers-tests`;
4. runs `./build/twow-voice-workers-tests`;
5. verifies each worker with `file` (expected architecture) and `ldd` (no unresolved
   `not found` entries);
6. runs the live `TWV1` `Hello -> Ready -> Quit` smoke test with `--handshake-only` on
   both workers;
7. stages the two worker binaries and `SHA256SUMS.txt` under
   `dist/twow-voice-workers-<arch>/`, verifies the checksums, and uploads the artifact.

## Release archives

CI stages architecture-specific release payloads named `twow-voice-workers-linux-x64`
and `twow-voice-workers-linux-arm64`. Published release archives use the matching
`.tar.gz` names (`twow-voice-workers-linux-x64.tar.gz`,
`twow-voice-workers-linux-arm64.tar.gz`) and unpack to a directory of the same name
containing the native ELF workers and `SHA256SUMS.txt`.

1. Pick the archive matching the server CPU (`uname -m`):
   - `x86_64` / `amd64` -> `twow-voice-workers-linux-x64.tar.gz`
   - `aarch64` / `arm64` -> `twow-voice-workers-linux-arm64.tar.gz`
2. Extract and verify the binaries:

   ```bash
   tar -xzf twow-voice-workers-linux-x64.tar.gz
   cd twow-voice-workers-linux-x64
   sha256sum -c SHA256SUMS.txt
   file twow-voice-stt twow-voice-tts     # expect x86-64 ELF; ARM archive expects ARM aarch64
   ldd twow-voice-stt twow-voice-tts      # expect no "not found" entries
   ```

3. Install the binaries and keep the license notices with them or with your
   documentation (copy `LICENSE`, `THIRD_PARTY_NOTICES.md`, and `README.md` from this
   source repository if the archive contains only the executables and
   `SHA256SUMS.txt`):

   ```bash
   sudo install -m 755 twow-voice-stt twow-voice-tts /opt/twow/bin/
   sudo install -Dm 644 LICENSE THIRD_PARTY_NOTICES.md README.md \
     /opt/twow/share/doc/twow-voice-workers/
   ```

   Keep `LICENSE` and `THIRD_PARTY_NOTICES.md` with any redistributed binaries.

4. Stage models and optional voice clips separately under the server working directory as
   shown in [Models, weights, and voice clips](#models-weights-and-voice-clips), then set
   the module's worker and model paths. The archives do **not** contain model weights or
   CompanionVoice clips.
5. Smoke-test the handshake with `--handshake-only` as shown above, or simply start the
   server and confirm the host logs that each worker reached `Ready`.

The Linux release binaries do not replace Windows builds. Windows x64 `.exe` workers
(`twow-voice-tts.exe`, `twow-voice-stt.exe`) are distributed separately through the
`mod-twow-voice-integration` release assets, not by this repository's Linux CI matrix.

## License

GPL-3.0. See [`LICENSE`](LICENSE) for the full license text and
[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) for third-party component licenses,
attributions, and model/weight notices.
