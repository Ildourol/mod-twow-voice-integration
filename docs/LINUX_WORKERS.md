# Linux Server Workers Guide (`mod-twow-voice-integration`)

> **Important:** `TwowVoice-Server-Workers-V1.0.zip` ships **Windows x64 `.exe` binaries only** (`twow-voice-tts.exe` and `twow-voice-stt.exe`). Linux servers (including `aarch64` / ARM64 hosts) cannot run those `.exe` binaries natively. Native Linux `aarch64` ELF workers require the companion worker source tree `client/twow-voice-client/workers/`, which is **not bundled** in `mod-twow-voice-integration` (or `mod-twow-proximity-voice`).

This guide explains:
1. Your immediate fallback options on Linux right now (no native worker build required).
2. What is required to build native Linux `aarch64` ELF `twow-voice-stt` and `twow-voice-tts` binaries from the companion worker source tree while preserving the GPL-2.0 / GPL-3.0 isolation boundary.

---

## 1. Immediate Options on Linux (No Native Worker Build Required)

### Option A - Proximity Voice Only (`off` backends, $0 cost)
Players still get full player-to-player encrypted UDP proximity voice (`mod-twow-proximity-voice` / `9442` UDP), spatial indicators, and Azeroth Voices text replies:

```ini
TwowVoiceIntegration.ServerOffload.Enabled = 1
TwowVoiceIntegration.ServerOffload.TtsBackend = off
TwowVoiceIntegration.ServerOffload.SttBackend = off
```

*(If you do not need server offload at all, set `TwowVoiceIntegration.ServerOffload.Enabled = 0`.)*

### Option B - Opt-In OpenAI-Compatible Cloud Audio (`cloud` backends)
On Linux/macOS server builds, `CloudAudioAdapter` compiles with the POSIX **OpenSSL HTTPS/TLS transport** (`OpenSslCloudAudioTransport`, strict `https://`, TLS 1.2+, fail-closed on policy/cap/consent/key checks).

To use cloud STT/TTS:
1. Export your API key in the server process environment only (never in `.conf` or git):
   ```bash
   export TWOW_VOICE_OPENAI_AUDIO_API_KEY="sk-..."
   ```
2. Configure `mod-twow-voice-integration.conf` explicitly:
   ```ini
   TwowVoiceIntegration.Preset = cloud
   TwowVoiceIntegration.ServerOffload.TtsBackend = cloud
   TwowVoiceIntegration.ServerOffload.SttBackend = cloud
   TwowVoiceIntegration.AudioApiKey = env:TWOW_VOICE_OPENAI_AUDIO_API_KEY
   TwowVoiceIntegration.DailySpendCapUsd = <positive-cap>
   TwowVoiceIntegration.SttModel = <verified-model-id>
   TwowVoiceIntegration.TtsModel = <verified-model-id>
   TwowVoiceIntegration.TtsVoice = <verified-voice-id>
   TwowVoiceIntegration.SttRatePerMinuteUsd = <verified-rate>
   TwowVoiceIntegration.TtsRatePer1kCharsUsd = <verified-rate>
   ```
3. Per-account opt-in (`CloudAudioOptInRequired = 1`) remains enforced server-side in `twow_voice_account_prefs`. Leaving `DailySpendCapUsd = 0.0`, model IDs empty, or rates at `0.0` fails closed with zero network egress.

---

## 2. Building Native Linux `aarch64` ELF Workers

### Worker Source Tree Is Not Bundled Here

The `twow-voice-stt` and `twow-voice-tts` CMake targets live in the companion workspace source tree `client/twow-voice-client/workers/`. That tree is **not included** in this repository (`mod-twow-voice-integration`) or in `mod-twow-proximity-voice`; it is kept outside this GPL-2.0 module repo so GPL-3.0 TTS worker code never mixes with `src/` or `core`.

If `client/twow-voice-client/workers/` is not available on your host, native worker builds are blocked: use the `off` or `cloud` fallback options in Section 1 and keep `voice_models/` staged for a future build.

### License & Process Isolation Rule (Non-Negotiable)

| Binary | Upstream Runtime | Binary License | Process Model |
|---|---|---|---|
| `twow-voice-stt` | `whisper.cpp` (MIT) + Silero VAD | **MIT** | Isolated OS subprocess via `TWV1` binary stdin/stdout pipes (`nice(5)` on POSIX) |
| `twow-voice-tts` | `sherpa-onnx` (Apache-2.0) + ONNX Runtime (MIT) + `miniaudio` (Unlicense/MIT-0) | **GPL-3.0** | Isolated OS subprocess via `TWV1` binary stdin/stdout pipes (`nice(5)` on POSIX) |

- **Never** link `twow-voice-tts` (GPL-3.0) or `CompanionVoice` code into GPL-2.0 `mangosd`.
- Both workers communicate exclusively over the framed `TWV1` binary protocol (`WorkerIpc.hpp`, C++14-clean), perform zero network calls, log no raw audio or transcript text, and exit cleanly when `stdin` closes.
- On POSIX, `ServerAudioPipeline` lowers worker priority via `nice(5)`.

### Pinned Upstream Dependencies (from `tools/MODEL_PACK_MANIFEST.json`)

| Dependency | Repository | Branch | Pinned Commit SHA | License | Target | Linkage / Policy |
|---|---|---|---|---|---|---|
| `whisper.cpp` | `https://github.com/ggml-org/whisper.cpp.git` | `master` | `c331e9ca30b539cb5104150cabd654b6d6cd011c` | MIT | `twow-voice-stt` | Static; `BUILD_SHARED_LIBS=OFF`, `WHISPER_BUILD_TESTS=OFF`, `WHISPER_BUILD_EXAMPLES=OFF`, `WHISPER_BUILD_SERVER=OFF`, `WHISPER_CURL=OFF`, `WHISPER_SDL2=OFF`, GPU backends off |
| `sherpa-onnx` | `https://github.com/k2-fsa/sherpa-onnx.git` | `master` | `5e66ba3db9e93f1b76a7ae748f15e343ecbb6786` (`v2.0.4`) | Apache-2.0 | `twow-voice-tts` | Static `sherpa-onnx` C API/core + static ONNX Runtime (MIT) |
| `miniaudio` | `https://github.com/mackron/miniaudio.git` | `master` | `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` | Unlicense OR MIT-0 | `twow-voice-tts` | Static single-header, decoder only (`MA_NO_DEVICE_IO`, `MA_NO_ENGINE`, `MA_NO_NODE_GRAPH`, `MA_NO_RESOURCE_MANAGER`, `MA_NO_GENERATION`) |
| `pocket-tts` | `https://github.com/kyutai-labs/pocket-tts.git` | `main` | `796abfa0037a4172e9334566b3cfbf6df8eec240` | MIT (code only; weights `CC-BY-4.0`) | reference only | Python runtime is NOT used or bundled |

### Build Overview (`aarch64` Host, Separate Worker Source Tree)

High-level Linux `aarch64` build requirements:
1. Build prerequisites on the `aarch64` host: `cmake` 3.16+, `g++` or `clang++` (native `aarch64`, C++14+), `libpthread`, `libdl`, `libm`; optional `libopenblas-dev` for faster CPU inference in `whisper.cpp`.
2. Fetch the pinned upstream dependencies outside `core/` (e.g. into `$DEPS`), checking out exact commits:
   - `whisper.cpp` at `c331e9ca30b539cb5104150cabd654b6d6cd011c`, built static CPU-only with all network/server/example/SDL2/GPU flags disabled (`WHISPER_CURL=OFF`).
   - `sherpa-onnx` at `5e66ba3db9e93f1b76a7ae748f15e343ecbb6786` (`v2.0.4`), built static (`BUILD_SHARED_LIBS=OFF`) for `aarch64` together with static ONNX Runtime, or stage verified static `linux-aarch64` archives in a directory passed via `-DTWOW_SHERPA_LIB_DIR=<dir>` (or `-DTWOW_SHERPA_STATIC_LIBS="lib1.a;lib2.a;..."`).
   - `miniaudio` at `877ea4a7c2601c7b0f2a44e83dfac42e6470fea6` (header-only, decoder only).
3. From the companion worker source tree `client/twow-voice-client/workers/`, configure and build **out-of-tree**:
   ```bash
   WORKERS_SRC="<path-to>/client/twow-voice-client/workers"
   cmake -S "$WORKERS_SRC" -B "<build-out>/workers" \
     -DCMAKE_BUILD_TYPE=Release \
     -DTWOW_SHERPA_LIB_DIR="<static-sherpa-onnxruntime-dir>" \
     -DTWOW_BUILD_WORKER_TESTS=ON
   cmake --build "<build-out>/workers" --target twow-voice-stt twow-voice-tts -j$(nproc)
   ```
4. Copy the resulting ELF binaries into `<prefix>/bin/`, mark executable, and verify architecture:
   ```bash
   chmod +x <prefix>/bin/twow-voice-tts <prefix>/bin/twow-voice-stt
   file <prefix>/bin/twow-voice-stt <prefix>/bin/twow-voice-tts
   # Expect: ELF 64-bit LSB ... ARM aarch64
   ldd <prefix>/bin/twow-voice-stt <prefix>/bin/twow-voice-tts
   # Expect: zero "not found" entries
   ```

> **Note:** On Linux `aarch64`, runtime RSS and latency for native ELF workers built against `sherpa-onnx` v2.0.4 / `whisper.cpp` `c331e9ca...` have **not** been pre-packaged or CI-tested in V1.0. Verify with `twow-voice-workers-tests` (if built) before enabling workers in production.

### Voice Clips & Model Weights on Linux

The model weights and reference voice clips are platform-independent:
1. Extract `voice_models/voices/` (120 GPL-3.0 designed `.mp3` clips + `VOICE_PACK_LICENSE.txt`) from `TwowVoice-Server-Workers-V1.0.zip` into `<prefix>/bin/voice_models/voices/` (ignore the Windows `.exe` files).
2. Download and SHA-256-verify model weights using the Linux script:
   ```bash
   ./tools/install-voice-integration.sh \
     --prefix "<prefix>" \
     --download-models \
     --include-tts \
     --accept-model-licenses
   ```
3. Extract the PocketTTS `.tar.bz2` archive(s) so all 7 required ONNX/JSON files sit directly in `<prefix>/bin/voice_models/tts/` (check wrapper depth first with `tar -tjf ... | head`):
   ```bash
   cd <prefix>/bin/voice_models/tts
   tar -xjf sherpa-onnx-pocket-tts-int8-2026-01-26.tar.bz2 --strip-components=1
   tar -xjf sherpa-onnx-pocket-tts-2026-01-26.tar.bz2 --strip-components=1 --skip-old-files
   ```

---

## 3. Linux `.conf` Values for Native Workers

Update `<prefix>/etc/modules/mod-twow-voice-integration.conf` (the shipped `.conf.dist` defaults to Windows `.exe` worker filenames, so replace them explicitly for Linux):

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

> **CWD Reminder:** Relative paths resolve against `mangosd`'s current working directory. Launch `mangosd` from `<prefix>/bin/`, **or** replace all five paths with absolute paths (e.g. `/opt/twow/bin/twow-voice-tts`).

---

## 4. Linux `-DMODULES=dynamic` Reminder

If compiling `Ildourol/core` with `-DMODULES=dynamic` alongside `mod-twow-azeroth-voices` (or `mod-azeroth-voices`), ensure `<core>/modules/shared/include/TwowVoice/ServerAudioBus.hpp` (and `VoiceModePolicy.hpp`) exist so Azeroth Voices enables `AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1`. Prefer `-DMODULES=static` when possible.
