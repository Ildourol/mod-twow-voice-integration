# Installing `mod-twow-voice-integration`

Step-by-step installation guide for server operators running **Turtle WoW 1.18.1 (build 7272)** on the `Ildourol/core` (vMaNGOS) stack.

> **Players do NOT need the server worker bundle or any model weights.** Players only need `TwowVoice-Client-V1.0.zip` (~0.6 MB) from [`mod-twow-proximity-voice` Releases](https://github.com/Ildourol/mod-twow-proximity-voice/releases/tag/V1.0).

---

## 1. Deployment Modes (Standalone vs. Paired)

| Setup | Modules Installed | Notes |
|---|---|---|
| **Standalone** | `mod-twow-voice-integration` | Runs its own embedded UDP media relay (`9442`) and TCP ticket exchange (`9444`) via `StandaloneOffloadServer`. |
| **Paired (Recommended)** | `mod-twow-proximity-voice` + `mod-twow-voice-integration` + `mod-twow-azeroth-voices` + `TortoiseBots-extended` | Shares the proximity relay (`EmbeddedRelay = 1`, UDP `9442`), `TicketBindPort`, player voice modes, and Azeroth Voices LLM/NPC conversation engine without duplicating it. |

### Linux `-DMODULES=dynamic` Note for Azeroth Voices

When building with **`-DMODULES=static`** (recommended), modules share headers cleanly inside the `modules` target. When building with **`-DMODULES=dynamic`** on Linux alongside `mod-twow-azeroth-voices` (or `mod-azeroth-voices`), ensure the shared bus headers exist at:

```text
<core>/modules/shared/include/TwowVoice/ServerAudioBus.hpp
<core>/modules/shared/include/TwowVoice/VoiceModePolicy.hpp
```

Otherwise Azeroth Voices will not see `ServerAudioBus.hpp` and will not enable `AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1`.

---

## 2. Prerequisites

### Windows (x64)
- Git, CMake 3.16+, Visual Studio 2022 (MSVC x64 C++14/17 toolchain)
- Existing `Ildourol/core` build prerequisites (MariaDB/MySQL client libs, OpenSSL, Boost, etc.)
- **Microsoft Visual C++ 2015–2022 Redistributable (x64)** (required by the prebuilt `twow-voice-tts.exe` / `twow-voice-stt.exe` if `vcruntime140.dll` or `msvcp140.dll` is missing)

### Linux (`aarch64`; x64 source builds follow the same steps for `x86_64`)
- `git`, `cmake`, `g++` or `clang++`, `pkg-config`, `curl`, `tar`, `bzip2`, `python3` or `jq`, `sha256sum`
- OpenSSL development headers (`libssl-dev` / `openssl-devel`) — used by `OpenSslCloudAudioTransport` and crypto primitives
- Optional: `libopus-dev` (or clone pinned `xiph/opus` via `--fetch-opus`)
- For native Linux TTS/STT workers, use `./tools/install-voice-integration.sh --prefix <prefix> --download-workers` (prebuilt `linux-arm64` / `linux-x64` tarballs + 120 `.mp3` clips) or `--fetch-workers-src` to build [`Ildourol/twow-voice-workers`](https://github.com/Ildourol/twow-voice-workers). See [`docs/LINUX_WORKERS.md`](LINUX_WORKERS.md).

---

## 3. Clone & Check Dependencies

1. Clone this repository into your core's `modules/` directory:

   ```bash
   cd <core>/modules
   git clone https://github.com/Ildourol/mod-twow-voice-integration.git
   ```

2. Verify the companion headers are present (either vendored inside `deps/include/` or in `<core>/modules/shared/`):
   - `TwowVoice/AddonFrameCodec.hpp`
   - `TwowVoice/LocalIpcProtocol.hpp`
   - `TwowVoice/RelayControlProtocol.hpp`
   - `TwowVoice/ServerAudioBus.hpp`
   - `TwowVoice/VoiceConfig.hpp`
   - `TwowVoice/VoiceModePolicy.hpp`
   - `TwowVoice/VoiceProtocol.hpp`
   - `WorkerIpc.hpp` (under `deps/include/workers_common/`, `../shared/workers_common/`, or passed via `-DTWOW_VOICE_WORKERS_COMMON_DIR=<path>`)

---

## 4. Provide `libopus` (BSD-3-Clause)

Static `libopus` (BSD-3-Clause, license-compatible with GPL-2.0 modules) enables 48 kHz / 20 ms Opus framing for server-offloaded audio (`TWOW_VOICE_HAS_OPUS=1`).

Choose **one** option:

- **Windows (recommended):** Run the setup script with `-FetchOpus` to clone `https://github.com/xiph/opus.git` at pinned commit `02ba31e11009478dfde4a0604f2e56a8cefd7548` into `deps/opus/`:
  ```powershell
  .\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -FetchOpus
  ```
- **Linux (system package):**
  ```bash
  sudo apt-get install libopus-dev
  ```
- **Linux (pinned source checkout):**
  ```bash
  ./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>" --fetch-opus
  ```
- **Custom location:** Pass `-DTWOW_VOICE_OPUS_DIR=<path>` to CMake (pointing to the folder containing `opus`'s `CMakeLists.txt`).

---

## 5. Run the Dry-Run Preflight Script

Both helper scripts are **read-only / dry-run by default**:

- **Windows (PowerShell 5.1+):**
  ```powershell
  .\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -CheckWorkers
  ```
- **Linux (Bash):**
  ```bash
  ./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>"
  ```

Resolve any `[FAIL]` items before building.

---

## 6. Configure & Build `mangosd` (Out-of-Tree)

Always use an **out-of-tree** build directory outside `<core>/`.

### Windows (PowerShell)
```powershell
cmake -S "<core>" -B "<build-dir>" -A x64 -DMODULES=static -DCMAKE_INSTALL_PREFIX="<Server\bin>"
cmake --build "<build-dir>" --config RelWithDebInfo --target mangosd
```

### Linux (Bash)
```bash
cmake -S "<core>" -B "<build-dir>" -DMODULES=static -DCMAKE_INSTALL_PREFIX="<prefix>"
cmake --build "<build-dir>" --target mangosd -j$(nproc)
```

> Do not edit or raise `core`'s global `CMAKE_CXX_STANDARD` (14). This module sets `cxx_std_14` as its minimum feature requirement only.

---

## 7. Install & Edit `.conf`

| OS | Active Config Path |
|---|---|
| **Windows** | `<server_root>\modules\mod-twow-voice-integration.conf` (next to `mangosd.exe`'s `modules/` directory) |
| **Linux** | `<prefix>/etc/modules/mod-twow-voice-integration.conf` |

Copy without overwriting an existing config:

- **Windows:** `.\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -CopyConf`
- **Linux:** `./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>" --copy-conf`

### Key Safe Defaults in `mod-twow-voice-integration.conf.dist`

| Key | Default | Notes |
|---|---|---|
| `TwowVoiceIntegration.Enable` | `1` | Master module switch |
| `TwowVoiceIntegration.Preset` | `hybrid` | Local STT/TTS workers; no cloud audio |
| `TwowVoiceIntegration.CloudFallbackEnabled` | `0` | Forced `0` server-side (no silent paid fallback) |
| `TwowVoiceIntegration.DailySpendCapUsd` | `0.0` | Fail-closed: `0.0` blocks all cloud audio calls |
| `TwowVoiceIntegration.AudioApiKey` | `env:TWOW_VOICE_OPENAI_AUDIO_API_KEY` | Environment variable name ONLY; literal keys are rejected |
| `TwowVoiceIntegration.ServerOffload.Enabled` | `1` | Enables server-side TTS/STT Opus offload |
| `TwowVoiceIntegration.ServerOffload.TtsBackend` | `worker` | `worker` \| `cloud` \| `off` |
| `TwowVoiceIntegration.ServerOffload.SttBackend` | `worker` | `worker` \| `cloud` \| `off` |
| `TwowVoiceIntegration.ServerOffload.TtsWorkerPath` | `twow-voice-tts.exe` | Linux: set `./twow-voice-tts` or absolute path |
| `TwowVoiceIntegration.ServerOffload.SttWorkerPath` | `twow-voice-stt.exe` | Linux: set `./twow-voice-stt` or absolute path |
| `TwowVoiceIntegration.ServerOffload.TtsModelDir` | `voice_models/tts` | Holds the 7 PocketTTS ONNX/JSON files |
| `TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot` | `voice_models` | Parent folder containing `voices/*.mp3` |
| `TwowVoiceIntegration.ServerOffload.SttModelDir` | `voice_models/stt` | Holds Whisper GGML + Silero VAD `.bin` files |
| `TwowVoiceIntegration.ServerOffload.SttModelVariant` | `base-q8_0` | `base-q8_0`, `tiny-q8_0`, `small-q8_0`, etc. |

Never put API keys or secrets in `.conf`, git, logs, or client packages.

---

## 8. Apply the `characters` Database Migration

The additive migration creates five InnoDB tables (`CREATE TABLE IF NOT EXISTS`, safe opt-in defaults, zero destructive statements):
- `twow_voice_schema_migrations` (records SHA-256 ledger row for `001_twow_voice_init`)
- `twow_voice_account_prefs` (`cloud_audio_opt_in = 0`, `cloud_llm_opt_in = 0`, `voice_enabled = 0`)
- `twow_voice_mutes`
- `twow_voice_bans`
- `twow_voice_speaker_profiles`

**Always back up your database first:**

```bash
mysqldump -u <user> -p --single-transaction <characters_db> > characters_backup_before_twow_voice.sql
mysql -u <user> -p <characters_db> < ../mod-twow-proximity-voice/data/sql/characters/001_twow_voice_init.sql
```

> **CRITICAL:** **Never** copy `mod-twow-proximity-voice/sql/manual_rollback/001_twow_voice_rollback.sql.manual` (or rename it to `.sql`) into `data/sql/` or any auto-update directory. Rollback SQL is destructive and for explicit operator emergencies only.

*(The single canonical schema file is owned by sibling `mod-twow-proximity-voice/data/sql/characters/001_twow_voice_init.sql` — auto-discovered when `Database.AutoUpdate.Enabled = 1`; manual rollback lives at `mod-twow-proximity-voice/sql/manual_rollback/001_twow_voice_rollback.sql.manual`.)*

---

## 9. Server Workers & Model Weights

### Windows: Extract `TwowVoice-Server-Workers-V1.0.zip`

Download `TwowVoice-Server-Workers-V1.0.zip` from [`mod-twow-voice-integration` V1.0 Releases](https://github.com/Ildourol/mod-twow-voice-integration/releases/tag/V1.0):
- **Size:** `13,619,236` bytes (`12.99 MB`)
- **SHA-256:** `65ac621086c3e5b6c41c02a5680ef0550fc1c9e30046545ba2fafdab94cc5bd8`

Extract **directly into `Server\bin\`** (same folder as `mangosd.exe`). You should have:

```text
Server\bin\
  mangosd.exe
  twow-voice-tts.exe           (GPL-3.0 isolated subprocess)
  twow-voice-stt.exe           (MIT isolated subprocess)
  voice_models\
    voices\*.mp3               (120 GPL-3.0 designed neutral voice clips)
    tts\
    stt\
```

If Windows reports a missing `vcruntime140.dll` or `msvcp140.dll`, install the **Microsoft Visual C++ 2015–2022 Redistributable (x64)**.

### Linux: Native ELF Workers

`TwowVoice-Server-Workers-V1.0.zip` ships Windows x64 `.exe` binaries only. See [`docs/LINUX_WORKERS.md`](LINUX_WORKERS.md) for using `off` / `cloud` fallbacks, or building native Linux `aarch64` ELF `twow-voice-stt` / `twow-voice-tts` from the companion worker source tree `client/twow-voice-client/workers/` (not bundled in this repository). (You may still extract `voice_models/voices/*.mp3` and `VOICE_PACK_LICENSE.txt` from the zip for use with a native Linux `twow-voice-tts` build.)

### Download & SHA-256-Verify Model Weights

Model weights are **not** bundled in git or in the worker zip due to upstream licensing/gating (PocketTTS `CC-BY-4.0`, Silero VAD unverified weight terms, Whisper weights). Review `tools/MODEL_PACK_MANIFEST.json` before opting in.

- **Windows (preview first, then opt-in download):**
  ```powershell
  .\tools\Get-VoiceModels.ps1 -ManifestPath .\tools\MODEL_PACK_MANIFEST.json -ModelRoot "<Server\bin>\voice_models" -IncludeTts -DryRun
  .\tools\Get-VoiceModels.ps1 -ManifestPath .\tools\MODEL_PACK_MANIFEST.json -ModelRoot "<Server\bin>\voice_models" -IncludeTts -Download -AcceptModelLicenses
  ```
  (Or via `.\tools\Install-VoiceIntegration.ps1 -ServerDir "<Server\bin>" -DownloadModels -IncludeTts -AcceptModelLicenses`.)

- **Linux:**
  ```bash
  ./tools/install-voice-integration.sh --prefix "<prefix>" --download-models --include-tts --accept-model-licenses
  ```

Optional STT variants: pass `-SttModel tiny-q8_0` (smaller/faster) or `-SttModel small-q8_0` (larger, higher accuracy, higher RAM), and match `TwowVoiceIntegration.ServerOffload.SttModelVariant` in `.conf`.

### Extract the 7 PocketTTS Model Files

After downloading the `.tar.bz2` archive(s) into `voice_models/tts/`, extract them so the **7 required files sit directly inside `voice_models/tts/`** (not inside a nested subfolder):

```bash
cd <Server/bin>/voice_models/tts
tar -xjf sherpa-onnx-pocket-tts-int8-2026-01-26.tar.bz2
tar -xjf sherpa-onnx-pocket-tts-2026-01-26.tar.bz2
```

Required files inside `voice_models/tts/`:
1. `lm_main.int8.onnx` (or `lm_main.onnx`) — from int8 archive
2. `text_conditioner.onnx` — from int8 archive
3. `vocab.json` — from int8 archive
4. `token_scores.json` — from int8 archive
5. `encoder.onnx` — from int8 archive
6. `lm_flow.onnx` (from full archive, higher quality) or `lm_flow.int8.onnx` (from int8 archive)
7. `decoder.onnx` (from full archive, higher quality) or `decoder.int8.onnx` (from int8 archive)

(`tar -xjf` is built into Windows 10/11 and standard Linux distros. You can delete the `.tar.bz2` archives after extracting to save disk space.)

### IMPORTANT: `mangosd` Working Directory (CWD)

All relative offload paths resolve relative to **`mangosd`'s current working directory** — **not** relative to the `.conf` file:

- `TwowVoiceIntegration.ServerOffload.TtsWorkerPath = twow-voice-tts.exe`
- `TwowVoiceIntegration.ServerOffload.SttWorkerPath = twow-voice-stt.exe`
- `TwowVoiceIntegration.ServerOffload.TtsModelDir = voice_models/tts`
- `TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot = voice_models`
- `TwowVoiceIntegration.ServerOffload.SttModelDir = voice_models/stt`

Either:
- **Launch `mangosd` with its working directory set to `Server\bin\` (or `<prefix>/bin/`)**, **or**
- Set **absolute paths** for all five keys in `mod-twow-voice-integration.conf`.

---

## 10. Client Installation (For Players)

Share [`mod-twow-proximity-voice` V1.0](https://github.com/Ildourol/mod-twow-proximity-voice/releases/tag/V1.0) with players:
- **File:** `TwowVoice-Client-V1.0.zip` (~0.6 MB)
- **SHA-256:** `051A00DC4C0047B65D3773C618CD272EAFAC3E95942DBDFB16203AD0FEDD30E8`

Client steps:
1. Copy `twow-voice-bridge.dll` into the WoW 1.18.1 root directory.
2. Add `twow-voice-bridge.dll` on its own line in `dlls.txt` (do not overwrite existing lines).
3. Copy `Interface/AddOns/TwowVoice` into `Interface/AddOns/`.
4. Launch WoW and type `/twv` (or click the minimap mic icon).

---

## 11. Ports & Firewall

| Port | Protocol | Component | Purpose |
|---|---|---|---|
| `9442` | **UDP** | `EmbeddedRelayServer` / `StandaloneOffloadServer` | Encrypted voice media relay (HMAC-SHA256 authenticated packets) |
| `9444` | **TCP** | `StandaloneOffloadServer` | Default standalone ticket-exchange claim port (loopback/private recommended unless tunneled) |
| `9443` | **TCP** | `mod-twow-proximity-voice` (Option A only) | External `twow-voice-relay` control plane (not used when `EmbeddedRelay = 1`) |

When pairing with `mod-twow-proximity-voice`, set `ProximityVoice.TicketBindPort` to a non-zero port (matching your server firewall/tunnel rules) when `ServerOffload.Enabled = 1`.

---

## 12. Verification & Troubleshooting

Run the preflight script again with `-CheckWorkers` (Windows) or `--prefix` (Linux) and verify zero `[FAIL]` entries.

| Symptom | Likely Cause | Fix |
|---|---|---|
| `WorkerIpc.hpp not found` during CMake | Module outside expected layout | Restore `deps/include/workers_common/WorkerIpc.hpp` or pass `-DTWOW_VOICE_WORKERS_COMMON_DIR=<path>` |
| `TwowVoice shared headers not found` | Missing `deps/include/TwowVoice/` | Restore all 7 headers in `deps/include/TwowVoice/` (or `../shared/include/TwowVoice/`) |
| `TTS worker binary not found` / `TTS voices addon root not found` | `mangosd` launched from wrong CWD | Launch `mangosd` from `Server\bin\` (or `<prefix>/bin/`), or set absolute paths in `.conf` |
| Missing `vcruntime140.dll` / `msvcp140.dll` | Missing VC++ runtime on Windows | Install Microsoft VC++ 2015–2022 Redistributable (x64) |
| No TTS audio on first line | Missing one of the 7 files in `voice_models/tts/` | Flatten extracted `.tar.bz2` contents so all 7 files sit directly in `voice_models/tts/` |
| `Get-VoiceModels.ps1` refuses download | Missing `-AcceptModelLicenses` or SHA-256 mismatch | Review licenses first; verify manifest integrity; delete corrupted `.part`/file and re-run |
| Cloud TTS/STT fails silently / refused | Fail-closed defaults | Set `AudioApiKey = env:...`, `DailySpendCapUsd > 0`, verified rates, model names, and per-account opt-in |
| Dynamic Linux build: AV has no voice bus | Missing `core/modules/shared/include/TwowVoice/ServerAudioBus.hpp` | Place `ServerAudioBus.hpp` & `VoiceModePolicy.hpp` there or use `-DMODULES=static` |
| Workers missing on Linux | Downloaded Windows zip | See [`docs/LINUX_WORKERS.md`](LINUX_WORKERS.md) |
