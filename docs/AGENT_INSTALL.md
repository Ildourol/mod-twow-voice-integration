# Agent Installation Runbook — `mod-twow-voice-integration`

Deterministic, safety-gated installation procedure for AI coding agents deploying **`mod-twow-voice-integration`** on **Turtle WoW 1.18.1 (build 7272)** (`Ildourol/core` stack).

---

## 1. Mission Rules & Target Truth

- **Primary target:** Turtle WoW 1.18.1 (build 7272) on `Ildourol/core` (vMaNGOS). Never assume WotLK 12340, CoA64, or Vanilla 1.12.1 5875 compatibility without evidence.
- **Primary TTS — Piper/VITS (external download, no weights bundled):** See [`docs/EXTERNAL_VITS_VOICES.md`](EXTERNAL_VITS_VOICES.md) for the exact `https://huggingface.co/sahnetee/spoken-players` guide (**do NOT bundle weights in GitHub releases**), open-license `rhasspy/piper-voices` alternatives for other languages, `-DTWOW_ENABLE_ESPEAK_NG=ON` build instructions (Ubuntu 24.04 ARM64 & Windows 11), and the ready-to-paste agent prompt. **PocketTTS is kept in code as an optional fallback only — do NOT download PocketTTS weights (~644 MB) unless the user explicitly asks.**
- **Preserve existing engines:** Never duplicate or replace `mod-twow-azeroth-voices` (LLM engine, memories, personalities) or `TortoiseBots-extended` gameplay ownership.
- **Evidence discipline:** Label every claim as **observed**, **inferred**, **proposed**, **implemented**, **statically checked**, or **runtime verified**. Cite file paths, commands, exit codes, and missing evidence.
- **Zero secrets:** Never write, echo, commit, or request literal API keys in `.conf`, git, logs, fixtures, or client packages.

---

## 2. Hard Safety Gates (MUST STOP and Ask Operator First)

You **MUST** pause and obtain explicit operator approval before executing ANY of the following:

1. **Gate 1 — Builds & Core Edits:** Running CMake configure/compile/link commands, launching `mangosd`, or editing any tracked file in `Ildourol/core` (or another sibling repository outside task scope). Present exact command, target, out-of-tree build directory, and risk summary.
2. **Gate 2 — Model Downloads & Licenses:** Passing `-AcceptModelLicenses` / `--accept-model-licenses` or downloading model weights. Upstream terms differ per artifact:
   - PocketTTS ONNX weights: **gated `CC-BY-4.0`** (attribution required; designed voices only, no real-person voice cloning).
   - Silero VAD GGML weights: **UNVERIFIED** in pinned snapshot — confirm before bundling/redistributing.
   - OpenAI Whisper GGML weights: MIT claimed — verify redistribution terms.
   - Voice clips: **NO `CC-BY-NC-4.0` clips permitted.**
3. **Gate 3 — Live Database Mutations:** Applying SQL to any live MariaDB/MySQL instance. Require a verified backup first. **NEVER** run `mod-twow-proximity-voice/sql/manual_rollback/001_twow_voice_rollback.sql.manual` automatically and **NEVER** place rollback SQL in `data/sql/` or auto-update directories.
4. **Gate 4 — Overwriting Existing `.conf`:** Modifying or replacing an already-existing `mod-twow-voice-integration.conf`. Only copy `.conf.dist` when the destination file does not exist (and inspect diff if merging).
5. **Gate 5 — GPL-3.0 / GPL-2.0 Boundary:** **NEVER** copy, include, or link `twow-voice-tts` (GPL-3.0) or `CompanionVoice` sources into GPL-2.0 `src/` or `Ildourol/core` (`mangosd`). `twow-voice-tts` **must remain an isolated OS subprocess** communicating exclusively over the `TWV1` binary pipe protocol (`WorkerIpc.hpp`).
6. **Gate 6 — Cloud Audio & API Keys:** Changing `TwowVoiceIntegration.Preset = cloud`, `ServerOffload.TtsBackend = cloud`, `ServerOffload.SttBackend = cloud`, raising `DailySpendCapUsd > 0.0`, or setting verified billing rates. Keys must remain **server-side environment variables only** (`env:TWOW_VOICE_OPENAI_AUDIO_API_KEY`).

---

## 3. Phase A — Read-Only Preflight Discovery

Run these read-only checks first (no approval required):

1. **OS & architecture:** Confirm target platform and CPU architecture (Windows x64 vs. Linux `aarch64` / `x86_64`). On Linux, use `--download-workers` for the SHA-256-verified V1.0 release tarballs (`linux-arm64` / `linux-x64`) or `--fetch-workers-src` for [`Ildourol/twow-voice-workers`](https://github.com/Ildourol/twow-voice-workers) — see [`docs/LINUX_WORKERS.md`](LINUX_WORKERS.md).
2. **Core path & module placement:** Locate `<core>` and confirm `<core>/modules/mod-twow-voice-integration` exists. Check `git status` and current commit SHA without mutating anything.
3. **Sibling modules:** Check `<core>/modules/` for:
   - `mod-twow-proximity-voice`
   - `mod-twow-azeroth-voices` or `mod-azeroth-voices`
   - `TortoiseBots-extended`
   - If Linux + `-DMODULES=dynamic` + Azeroth Voices present: verify `<core>/modules/shared/include/TwowVoice/ServerAudioBus.hpp` exists so AV enables `AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1`.
4. **Run the dry-run preflight script:**
   - **Windows:**
     ```powershell
     .\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -CheckWorkers
     ```
   - **Linux:**
     ```bash
     ./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>"
     ```
5. **Inspect existing `.conf` (read-only):**
   - Windows: `<server_root>\modules\mod-twow-voice-integration.conf`
   - Linux: `<prefix>/etc/modules/mod-twow-voice-integration.conf`
   Record whether it exists; never print secret values.
6. **Inspect database state (read-only, only if credentials already authorized):**
   Check if `twow_voice_schema_migrations` exists and whether row `migration_id = '001_twow_voice_init'` is present with expected checksum `f3a5f6088d1b1606e84743f5c1978eaf98b81fc031ac170e70bdc424d46d4060`.
7. **Check `libopus`:** Verify `deps/opus/CMakeLists.txt`, `repositories/dependencies/opus/CMakeLists.txt`, `../shared/deps/opus/CMakeLists.txt`, or Linux `pkg-config --exists opus`.
8. **Check workers & `voice_models/`:**
   - Windows: `<Server\bin>\twow-voice-tts.exe`, `twow-voice-stt.exe`, `voice_models\voices\*.mp3` (expect 120), `voice_models\tts\` (7 ONNX/JSON files), `voice_models\stt\` (`ggml-*.bin` + `ggml-silero-v6.2.0.bin`).
   - Check `mangosd` launch CWD (startup script / service unit) against `.conf` relative paths.

Report the complete preflight summary and list every gate triggered in Phase B.

---

## 4. Phase B — Permission-Gated Actions

Execute **only** the steps explicitly approved by the operator:

1. **Fetch `libopus` (if missing):**
   - Windows: `.\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -FetchOpus`
   - Linux: `sudo apt-get install libopus-dev` **or** `./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>" --fetch-opus`
   - Verify detached HEAD equals `02ba31e11009478dfde4a0604f2e56a8cefd7548` when cloned from source.
2. **Build `mangosd` out-of-tree (Gate 1):**
   - Windows: `cmake -S "<core>" -B "<out-of-tree-build>" -A x64 -DMODULES=static -DCMAKE_INSTALL_PREFIX="<Server\bin>"` then `cmake --build "<out-of-tree-build>" --config RelWithDebInfo --target mangosd`
   - Linux: `cmake -S "<core>" -B "<out-of-tree-build>" -DMODULES=static -DCMAKE_INSTALL_PREFIX="<prefix>"` then `cmake --build "<out-of-tree-build>" --target mangosd -j$(nproc)`
3. **Create `.conf` (only if absent; Gate 4 if existing):**
   - Windows: `.\tools\Install-VoiceIntegration.ps1 -CoreRoot "<core>" -ServerDir "<Server\bin>" -CopyConf`
   - Linux: `./tools/install-voice-integration.sh --core-root "<core>" --prefix "<prefix>" --copy-conf`
   - Keep `CloudFallbackEnabled = 0`, `DailySpendCapUsd = 0.0`, `AudioApiKey = env:TWOW_VOICE_OPENAI_AUDIO_API_KEY` unless Gate 6 is explicitly approved.
4. **Backup & apply SQL (Gate 3):**
   - Run `mysqldump --single-transaction` first and verify non-empty backup file.
   - Apply `mod-twow-proximity-voice/data/sql/characters/001_twow_voice_init.sql` (the single canonical schema file; additive `CREATE TABLE IF NOT EXISTS`, auto-discovered when `Database.AutoUpdate.Enabled = 1`).
   - Verify `twow_voice_schema_migrations` row exists with matching SHA-256.
   - Confirm `sql/manual_rollback/001_twow_voice_rollback.sql.manual` (or any renamed `.sql` copy) is **not** inside `data/sql/`.
5. **Provision V2.0 Piper/VITS workers & external English models (Gate 2):**
   - **Recommended standard:** Use `twow-voice-workers` **`V2.0`** (Linux ARM64 / Linux x64 / Windows x64) with `libespeak-ng1` + `espeak-ng-data` on Linux (or `libespeak-ng.dll` + `espeak-ng-data\` on Windows).
   - Verify or download the **144 English Piper/VITS files + 2 STT files (Whisper + Silero)** using [`tools/install_english_piper.py`](../tools/install_english_piper.py) — offline verify by default, `--download-after-rights-confirmed` only after operator reviews upstream terms (`sahnetee/spoken-players` carries `license: other`; never bundle weights in Git or releases).
   - Follow [`docs/EXTERNAL_VITS_VOICES.md`](EXTERNAL_VITS_VOICES.md) for the full Piper/VITS setup. **Do NOT download PocketTTS weights (~644 MB) or the 120 MP3 clips** unless the operator explicitly requests legacy PocketTTS fallback (`V1.0`).
   - On Windows, verify VC++ 2015–2022 Redistributable (x64) is installed if DLL load fails.

---

## 5. Phase C — Verification Checklist

| Check | Expected Result | Status Class |
|---|---|---|
| Preflight script re-run | `0 failure(s)` | statically checked |
| `deps/include/TwowVoice/` | All 7 required headers present | statically checked |
| `WorkerIpc.hpp` | Found at expected path or `-DTWOW_VOICE_WORKERS_COMMON_DIR` | statically checked |
| `libopus` | Found (system `pkg-config` or pinned `02ba31e1...` checkout) | statically checked |
| Active `.conf` | Present; no literal API keys; `AudioApiKey = env:...` | statically checked |
| `characters` DB | All 5 `twow_voice_*` tables + matching checksum in `twow_voice_schema_migrations` | runtime verified |
| Worker layout (if `worker` backend) | Both binaries + 120 `voices/*.mp3` + 7 `tts/` files + Whisper + Silero `.bin` | statically checked |
| `mangosd` CWD vs `.conf` paths | Either CWD is `Server\bin\`/`<prefix>/bin/` or all paths are absolute | statically checked |
| Startup log (after operator starts `mangosd`) | Module enabled; no missing binary/model errors; UDP `9442` bound | runtime verified |

---

## 6. Failure-Mode Matrix

| Failure Mode | Evidence | Safe Remediation |
|---|---|---|
| `WorkerIpc.hpp not found` | CMake `FATAL_ERROR` | Stop; verify `deps/include/workers_common/WorkerIpc.hpp` or pass `-DTWOW_VOICE_WORKERS_COMMON_DIR=<path>`. |
| `libopus` clone destination non-empty | `-FetchOpus` / `--fetch-opus` refuses | Do NOT delete automatically; inspect directory and ask operator. |
| Model SHA-256 mismatch | Downloader removes `.part`, exits `1` | Stop and report expected vs. actual hash; never bypass hash verification. |
| Existing `.conf` already present | Script skips `-CopyConf` / `--copy-conf` | Diff `.conf` vs `.conf.dist` and propose minimal manual merge; never overwrite. |
| Missing `vcruntime140.dll` / `msvcp140.dll` | Worker exit code `-1073741515` (`0xC0000135`) | Ask operator to install Microsoft VC++ 2015–2022 Redistributable (x64). |
| Relative path lookup failure | Debug log: `TTS worker binary not found` / `TTS voices addon root not found` | Check `mangosd` CWD; adjust launch dir or use absolute paths in `.conf`. |
| Linux missing `.exe` execution | `twow-voice-tts.exe` cannot run on Linux | Do NOT use Wine as a silent hack; follow [`docs/LINUX_WORKERS.md`](LINUX_WORKERS.md) (`off` / `cloud` / native ELF build). |
| Dynamic Linux build: AV lacks voice bus | `AZEROTH_VOICES_HAS_TWOW_VOICE_BUS` unset | Recommend `-DMODULES=static` or ask before placing `ServerAudioBus.hpp` + `VoiceModePolicy.hpp` under `core/modules/shared/include/TwowVoice/`. |
| Gate 5 violation attempt | Proposal touches `src/` with GPL-3.0 code | **Hard stop.** Reject immediately; keep GPL-3.0 in isolated subprocess only. |

---

## 7. Handoff Report Template

When finishing, report concisely:
1. **Observed state** (OS, core path, sibling modules, existing `.conf`, DB ledger, `libopus`, workers/models).
2. **Actions executed** (only approved commands, with exit codes).
3. **Actions pending operator approval** (exact commands + safety gate number).
4. **Verification results** (clearly distinguishing `statically checked` vs. `runtime verified`).
5. **Rollback steps** (revert `.conf`, remove out-of-tree build artifacts; never drop DB tables without explicit operator approval).
