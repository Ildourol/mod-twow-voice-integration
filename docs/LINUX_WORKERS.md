# Linux Server Workers Guide (`mod-twow-voice-integration`)

> **Important:** `TwowVoice-Server-Workers-V1.0.zip` ships **Windows x64 binaries only** (`twow-voice-tts.exe` and `twow-voice-stt.exe`). Linux servers cannot run those `.exe` binaries natively.

This guide explains:
1. Your immediate fallback options on Linux right now (zero worker build required).
2. What is required to build native Linux x64 ELF `twow-voice-stt` and `twow-voice-tts` binaries while preserving the GPL-2.0 / GPL-3.0 isolation boundary.

---

## 1. Immediate Options on Linux (No Native Worker Build Required)

### Option A — Proximity Voice Only (`off` backends, $0 cost)
Players still get full player-to-player encrypted UDP proximity voice (`mod-twow-proximity-voice` / `9442` UDP), spatial indicators, and Azeroth Voices text replies:

```ini
TwowVoiceIntegration.ServerOffload.Enabled = 1
TwowVoiceIntegration.ServerOffload.TtsBackend = off
TwowVoiceIntegration.ServerOffload.SttBackend = off
```

*(If you do not need server offload at all, set `TwowVoiceIntegration.ServerOffload.Enabled = 0`.)*

### Option B — Opt-In OpenAI-Compatible Cloud Audio (`cloud` backends)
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

## 2. Building Native Linux x64 ELF Workers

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

### Build Overview (Separate Worker Source Tree)

The worker source tree (`twow-voice-stt` and `twow-voice-tts` CMake targets) lives in the companion workspace (`client/twow-voice-client/workers/`), kept outside this GPL-2.0 module repo so GPL-3.0 TTS worker code never mixes with `src/` or `core`.

High-level Linux build requirements:
1. Build prerequisites: `cmake` 3.16+, `g++` or `clang++` (x86_64, C++14+), `libpthread`, `libdl`, `libm`.
2. **`twow-voice-stt`:** Clone `whisper.cpp` at commit `c331e9ca30b539cb5104150cabd654b6d6cd011c` and configure static CPU-only with all network/server/example/SDL2/GPU flags disabled (`WHISPER_CURL=OFF`).
3. **`twow-voice-tts`:** Provide static Linux x64 archives for `sherpa-onnx` (pinned `5e66ba3db9e93f1b76a7ae748f15e343ecbb6786`) and ONNX Runtime via `-DTWOW_SHERPA_LIB_DIR=<dir>` or `-DTWOW_SHERPA_STATIC_LIBS="lib1;lib2;..."`, plus header-only `miniaudio` (`877ea4a7c2601c7b0f2a44e83dfac42e6470fea6`).
4. Configure and build **out-of-tree**:
   ```bash
   cmake -S <workers-src> -B <build-out>/workers \
     -DCMAKE_BUILD_TYPE=Release \
     -DTWOW_SHERPA_LIB_DIR="<static-sherpa-onnxruntime-dir>" \
     -DTWOW_BUILD_WORKER_TESTS=ON
   cmake --build <build-out>/workers --target twow-voice-stt twow-voice-tts -j$(nproc)
   ```
5. Copy the resulting ELF binaries into `<prefix>/bin/` and mark executable:
   ```bash
   chmod +x <prefix>/bin/twow-voice-tts <prefix>/bin/twow-voice-stt
   ```

> **Note:** On Linux, runtime RSS and latency for native ELF workers built against `sherpa-onnx` v2.0.4 / `whisper.cpp` `c331e9ca...` have **not** been pre-packaged or CI-tested in V1.0. Verify with `twow-voice-workers-tests` first if you build them.

### Voice Clips & Model Weights on Linux

The model weights and reference voice clips are platform-independent:
1. Extract `voice_models/voices/` (120 GPL-3.0 designed `.mp3` clips + `VOICE_PACK_LICENSE.txt`) from `TwowVoice-Server-Workers-V1.0.zip` into `<prefix>/bin/voice_models/voices/` (ignore the `.exe` files).
2. Download and SHA-256-verify model weights using the Linux script:
   ```bash
   ./tools/install-voice-integration.sh \
     --prefix "<prefix>" \
     --download-models \
     --include-tts \
     --accept-model-licenses
   ```
3. Extract the PocketTTS `.tar.bz2` archive(s) so all 7 required ONNX/JSON files sit directly in `<prefix>/bin/voice_models/tts/`:
   ```bash
   cd <prefix>/bin/voice_models/tts
   tar -xjf sherpa-onnx-pocket-tts-int8-2026-01-26.tar.bz2
   tar -xjf sherpa-onnx-pocket-tts-2026-01-26.tar.bz2
   ```

---

## 3. Linux `.conf` Values for Native Workers

Update `<prefix>/etc/modules/mod-twow-voice-integration.conf`:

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
