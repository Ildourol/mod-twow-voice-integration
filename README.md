# mod-twow-voice-integration

Server-side STT/TTS orchestration, spatial bot/NPC voice routing, and voice-mode control module for **Turtle WoW 1.18.1 (build 7272)** on the `Ildourol/core` + `TortoiseBots-extended` + `mod-twow-azeroth-voices` stack.

## Features
- **3 Voice Modes (`V1|VOICE_MODE`)**:
  - **Players Only** — player-to-player proximity voice only; bots/NPCs never hear your mic.
  - **Players + Bots** — proximity voice plus bot/NPC voice replies (optionally hiding bot/NPC reply text and echoing your spoken text locally without double replies).
  - **Bots Only** — mic talks to bots/NPCs (visible chat typing, or hidden voice-only replies when enabled).
- **Speaking Indicators (`V1|TALKER` / `V1|SPEAKING`)** — maps spatial bot/NPC routes and legacy 2D TTS fallback to `guid` + `name` (`TwowVoiceIntegration.SpeakingIndicatorsEnabled = 1`).
- **3-Mode STT Language Selector (`V1|STT_LANG`)** — choose **Primary** (fastest single-language), **Pair** (bilingual comparison between `.conf` primary and secondary languages), or **Auto** (full Whisper auto-detect), plus configurable `SttModelVariant`.
- **Live Proximity & Spatial Audio (`V1|VOICE_PREFS`)** — `.conf` provides defaults and hard safety caps; players adjust live overrides inside those caps from the addon.
- **Preserves Existing Engines** — integrates with `mod-twow-azeroth-voices` without duplicating the LLM engine, memories, or personalities.

## Releases
- **Server workers + 120 voices**: [`mod-twow-voice-integration` V1.0](https://github.com/Ildourol/mod-twow-voice-integration/releases/tag/V1.0)
  - Windows x64: `TwowVoice-Server-Workers-V1.0.zip` (`twow-voice-tts.exe`, `twow-voice-stt.exe`, 120 `.mp3` clips)
  - Linux ARM64: `TwowVoice-Server-Workers-V1.0-linux-arm64.tar.gz` (SHA-256: `705a8a225053f12a6c7ba6a08507e5536205023bda4149d35b8602d2abca3abc`)
  - Linux x64: `TwowVoice-Server-Workers-V1.0-linux-x64.tar.gz` (SHA-256: `c4683a7227b61baf690ae8e345a98109a6acbb747db6f63ea8b3863c7cd9d098`)
- **Standalone GPL-3.0 worker source repo (build for any Linux arch)**: [`Ildourol/twow-voice-workers`](https://github.com/Ildourol/twow-voice-workers) (`V1.0` / `4a06b98d680946de3d3659b30e58cf1039aef807`)
- **Client DLL + AddOn** (`TwowVoice-Client-V1.0.zip`): [`mod-twow-proximity-voice` V1.0](https://github.com/Ildourol/mod-twow-proximity-voice/releases/tag/V1.0)

## Quick Start
1. Place this repository at `core/modules/mod-twow-voice-integration` (shared headers are vendored under `deps/include/` as a fallback when outside a multi-repo workspace).
2. Provide `libopus` (BSD-3-Clause, pinned commit `02ba31e11009478dfde4a0604f2e56a8cefd7548`) via one of:
   - `tools/Install-VoiceIntegration.ps1 -FetchOpus` (Windows) or `tools/install-voice-integration.sh --fetch-opus` (Linux),
   - `-DTWOW_VOICE_OPUS_DIR=<path>` or system `libopus-dev` (`pkg-config`), or
   - `-DTWOW_VOICE_ALLOW_NO_OPUS=ON` (stub-only build; disables server-side Opus TTS/STT offload).
3. Configure `core` with **`-DMODULES=static`** and rebuild `mangosd` (explicit header overrides `-DTWOW_VOICE_SHARED_INC_DIR=<path>` and `-DTWOW_VOICE_WORKERS_COMMON_DIR=<path>` are also supported).
4. Apply the single canonical schema file **`mod-twow-proximity-voice/data/sql/characters/001_twow_voice_init.sql`** to your `characters` database (additive `CREATE TABLE IF NOT EXISTS`; auto-discovered by `core` when `Database.AutoUpdate.Enabled = 1`; manual rollback lives at `mod-twow-proximity-voice/sql/manual_rollback/001_twow_voice_rollback.sql.manual` and is operator-approved only).
5. Copy `conf/mod-twow-voice-integration.conf.dist` to your runtime config path:
   - **Windows**: `<server_root>/modules/mod-twow-voice-integration.conf`
   - **Linux**: `<prefix>/etc/modules/mod-twow-voice-integration.conf`
6. Server workers depend on your OS:
   - **Windows x64:** extract `TwowVoice-Server-Workers-V1.0.zip` into the server `bin` folder (`twow-voice-tts.exe` / `twow-voice-stt.exe`).
   - **Linux (`aarch64` / `x86_64`):** run `./tools/install-voice-integration.sh --prefix <prefix> --download-workers` to download and SHA-256 verify the prebuilt ELF binaries + 120 `.mp3` clips (or pass `--fetch-workers-src` to clone and build [`Ildourol/twow-voice-workers`](https://github.com/Ildourol/twow-voice-workers) from source outside `core/`). See [docs/LINUX_WORKERS.md](docs/LINUX_WORKERS.md) (also covers `off` / `cloud` options).
   - **Clients:** install `TwowVoice-Client-V1.0.zip`.

## Documentation & Tooling
- [docs/INSTALL.md](docs/INSTALL.md) — full operator installation guide
- [docs/AGENT_INSTALL.md](docs/AGENT_INSTALL.md) — automated/agent-assisted setup guide
- [docs/LINUX_WORKERS.md](docs/LINUX_WORKERS.md) — Linux worker deployment notes
- [tools/Install-VoiceIntegration.ps1](tools/Install-VoiceIntegration.ps1) — Windows setup helper
- [tools/install-voice-integration.sh](tools/install-voice-integration.sh) — Linux setup helper

## Key Configuration
| Key | Default | Description |
|---|---|---|
| `TwowVoiceIntegration.Enable` | `1` | Master switch for the module |
| `TwowVoiceIntegration.AllowBotVoice` | `1` | Allow bot/NPC voice modes (`0` locks to Players Only) |
| `TwowVoiceIntegration.BotsHearRadius` | `40` | Bot/NPC STT hearing radius in yards (`1.0..40.0`) |
| `TwowVoiceIntegration.DailySpendCapUsd` | `0.0` | Daily cloud audio cap (fail closed at `0.0`) |
| `TwowVoiceIntegration.AudioApiKey` | `env:TWOW_VOICE_OPENAI_AUDIO_API_KEY` | Env-var reference only (literal keys rejected) |
| `TwowVoiceIntegration.ServerOffload.Enabled` | `1` | Enable server-side TTS/STT Opus offload |
| `TwowVoiceIntegration.ServerOffload.TtsBackend` | `worker` | `worker` \| `cloud` \| `off` |
| `TwowVoiceIntegration.ServerOffload.SttBackend` | `worker` | `worker` \| `cloud` \| `off` |
| `TwowVoiceIntegration.ServerOffload.SttLanguage` | `en` | Primary Whisper STT language |
| `TwowVoiceIntegration.ServerOffload.SttSecondaryLanguage` | `el` | Secondary language for bilingual `pair` mode |
| `TwowVoiceIntegration.ServerOffload.SttAllowAutoDetect` | `1` | Allow `pair`/`auto` detection (`0` locks primary) |
| `TwowVoiceIntegration.ServerOffload.SttModelVariant` | `base-q8_0` | Whisper GGML variant (`base-q8_0`, `small-q8_0`, `small.en`, etc.) |
| `TwowVoiceIntegration.ServerOffload.AllowMultiVoice` | `1` | Allow overlapping per-listener TTS voices |
| `TwowVoiceIntegration.SpatialAudioEnabled` | `1` | Enable distance attenuation and relative-bearing stereo pan |
| `TwowVoiceIntegration.SpatialMinRangeYards` | `8` | Full-volume distance (yards) |
| `TwowVoiceIntegration.SpatialMaxRangeYards` | `40` | Max audible distance (yards, clamped `8..100`) |
| `TwowVoiceIntegration.SpatialYellMaxRangeYards` | `90` | Yell hearing range (yards, clamped `40..200`) |
| `TwowVoiceIntegration.SpeakingIndicatorsEnabled` | `1` | Emit `V1|TALKER` / `V1|SPEAKING` metadata |

## License & Process Isolation
- This module is licensed under the **GNU General Public License v2 or later (`GPL-2.0-or-later`)** (see [LICENSE](LICENSE)), matching `Ildourol/core`. It is compiled into `mangosd` and links only license-compatible dependencies (including BSD-3-Clause `libopus` — see `deps/opus/COPYING` and `deps/opus/LICENSE_PLEASE_READ.txt` — Windows system libraries, and OpenSSL/Threads on Linux).
- GPL-3.0 TTS synthesis (`twow-voice-tts`) and GPL-3.0 STT (`twow-voice-stt`) run exclusively as isolated subprocesses over local framed IPC pipes — **zero GPL-3.0 code is linked into `mangosd`**.
