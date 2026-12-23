# mod-twow-voice-integration

Server-side STT/TTS orchestration, spatial bot/NPC voice routing, and voice-mode control module for **Turtle WoW 1.18.1 (build 7272)** on the `Ildourol/core` + `TortoiseBots-extended` + `mod-twow-azeroth-voices` stack.

## Features
- **3 Voice Modes (`V1|VOICE_MODE`)**:
  - **Players Only** — player-to-player proximity voice only; bots/NPCs never hear your mic.
  - **Players + Bots** — proximity voice plus bot/NPC voice replies (optionally hiding bot/NPC reply text and echoing your spoken text locally without double replies).
  - **Bots Only** — mic talks to bots/NPCs (visible chat typing, or hidden voice-only replies when enabled).
- **Live Proximity & Spatial Audio (`V1|VOICE_PREFS`)** — `.conf` provides defaults and hard safety caps; players override full-volume distance, max hear distance, bot hearing radius, stereo panning, and party spatialization live from the addon.
- **Speaking Indicators (`V1|TALKER` / `V1|SPEAKING`)** — maps spatial bot/NPC routes and legacy 2D TTS fallback to `guid` + `name` (`TwowVoiceIntegration.SpeakingIndicatorsEnabled = 1`).
- **3-Mode STT Language Selector (`V1|STT_LANG`)** — choose **Primary** (fastest single-language), **Dual** (bilingual comparison strictly between `.conf` primary and secondary languages), or **Auto** (full Whisper auto-detect), plus configurable `SttModelVariant`.
- **Preserves Existing Engines** — integrates cleanly with `mod-twow-azeroth-voices` without duplicating the LLM engine, memories, or personalities.

## Layout
```text
conf/                  mod-twow-voice-integration.conf.dist
src/                   Module C++ sources
mod-twow-voice-integration.cmake
```

## Setup
1. Place this directory under `core/modules/mod-twow-voice-integration`.
2. Ensure the companion dependencies are available for CMake:
   - `modules/shared/include/TwowVoice/` (shared protocol headers)
   - `WorkerIpc.hpp` (`-DTWOW_VOICE_WORKERS_COMMON_DIR=<path>` if outside the default layout)
   - Optional static `libopus` for 48 kHz/20 ms Opus framing
   - Server worker binaries (`twow-voice-tts.exe`, `twow-voice-stt.exe`) and models under `Server/bin/voice_models/`
3. Copy `conf/mod-twow-voice-integration.conf.dist` to `etc/modules/mod-twow-voice-integration.conf` and configure your options.
4. Rebuild `mangosd` statically via your core CMake build.
5. Install the client DLL + **TwowVoice** addon from [`mod-twow-proximity-voice` Releases](https://github.com/Ildourol/mod-twow-proximity-voice/releases).

## Key Configuration
| Key | Default | Description |
|---|---|---|
| `TwowVoiceIntegration.Enable` | `1` | Master switch for the module |
| `TwowVoiceIntegration.ServerOffload.Enabled` | `1` | Enable server-side TTS/STT offload workers |
| `TwowVoiceIntegration.ServerOffload.SttLanguage` | `en` | Primary Whisper STT language |
| `TwowVoiceIntegration.ServerOffload.SttSecondaryLanguage` | `el` | Secondary language for Dual bilingual mode |
| `TwowVoiceIntegration.ServerOffload.SttAllowAutoDetect` | `1` | Allow Dual/Auto language detection (`0` locks Primary) |
| `TwowVoiceIntegration.ServerOffload.SttModelVariant` | `base-q8_0` | Whisper GGML variant (`base-q8_0`, `small-q8_0`, `small.en`, etc.) |
| `TwowVoiceIntegration.SpatialAudioEnabled` | `1` | Enable live distance attenuation and stereo pan |
| `TwowVoiceIntegration.SpatialMinRangeYards` | `8` | Default full-volume distance (yards) |
| `TwowVoiceIntegration.SpatialMaxRangeYards` | `40` | Default max audible distance (yards) |
| `TwowVoiceIntegration.SpatialYellMaxRangeYards` | `90` | Hard cap / yell range (yards) |
| `TwowVoiceIntegration.SpeakingIndicatorsEnabled` | `1` | Emit `V1|TALKER` / `V1|SPEAKING` metadata |
| `TwowVoiceIntegration.AllowMultiVoice` | `1` | Allow overlapping bot/NPC replies |

## Precedence & Live Reload
- Server `.conf` settings are **never removed** — they provide defaults and hard safety caps.
- Addon sliders apply per-player live overrides clamped inside server caps.
- Global server config keys reload live with GM `.reload config`.

## Compatibility
- Targets **Turtle WoW 1.18.1 (build 7272)** on `Ildourol/core`, `TortoiseBots-extended`, and `mod-twow-azeroth-voices`.
- Pairs with [`mod-twow-proximity-voice`](https://github.com/Ildourol/mod-twow-proximity-voice) for encrypted UDP media transport and the client addon.
