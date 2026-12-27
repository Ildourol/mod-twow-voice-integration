# External Voices Guide — Piper / VITS (`sahnetee/spoken-players`)

**Important:** Neither this module nor `twow-voice-workers` bundles **any** voice model weights in Git or GitHub releases.  
Users download the voice files themselves directly from the upstream source below and keep them outside Git.

---

## 1. Where to Download the Voices

- **Spoken Players Piper/VITS Voices (primary link requested for this setup):**  
  `https://huggingface.co/sahnetee/spoken-players`  
  *(Verified catalog revision: `4d3d475137039e03424a6fe91c36310396b6290a`)*
  - **English (`en`, repo root):** **48** model folders (`23` races × M/F + `leaders` + `murloc`), **305** speakers, **~3.45 GiB** (`3,699,200,084` bytes total for 144 files).
  - **Spanish (`es/`, optional):** **18** model folders (`9` races × M/F), **109** speakers, **~1.29 GiB**.
  - **Reference manifests & SHA-256 hashes:** `https://github.com/f-rolf/spoken-players-voicepack` (`engine/dist/voices-info/` and `engine/dist/voices-info-es/`).
- **Open-license alternative for other languages (French, German, Greek, Italian, etc.):**  
  `https://huggingface.co/rhasspy/piper-voices`  
  *(Each language needs its own matching Piper `.onnx` model — English models cannot speak Greek/French/German properly. Always check each voice card's license before redistributing.)*

> **License / Redistribution Notice:**  
> `sahnetee/spoken-players` is tagged **`license: other`** on Hugging Face with no `LICENSE` file or explicit redistribution terms. Do **NOT** commit, upload, or bundle those weight files into your GitHub repo or GitHub releases. Point users to the upstream Hugging Face URL above so they download them directly for their own server.

---

## 2. How the System Works (Linux ARM64 & Windows 11)

- Our pinned `sherpa-onnx v2.0.4` ignores `vits.data_dir` (`espeak-ng-data`) since v2.0.0.
- `twow-voice-tts` (GPL-3.0 isolated subprocess inside `twow-voice-workers`) includes a direct headless `libespeak-ng` C API bridge (`EspeakPhonemizer.hpp`) that sends Unicode IPA phoneme codepoints into `SherpaOnnxGenerationConfig`.
- **Zero shell calls, zero audio hardware needed, and strictly isolated from GPL-2.0 `mangosd` over `TWV1` stdin/stdout pipes.**
- **Automatic race & gender switching (multi-model pack mode):** When `TtsModelDir` points to a pack folder containing subfolders (like `spoken-players-en/human_male`, `orc_male`, `dwarf_male`, `bloodelf_female`, etc.), `twow-voice-tts` automatically:
  1. Lazy-loads each race/gender model on first use (~1.5 s cold load).
  2. Keeps hot models in a bounded LRU RAM cache (`--model-cache-mb`, default **`1024` MiB** ≈ 5 hot models — safe on Oracle Cloud **4 OCPU / 24 GB RAM** ARM64 servers).
  3. Switches `espeak-ng` accents automatically per model (`en-us`, `en-gb-scotland`, `en-gb-x-rp`, `en-029`, `es`).
  4. Picks a consistent speaker ID per character name so NPCs and players keep their voice.
  5. Synthesizes **~12–14× faster than real-time** on 1 CPU thread once warm (measured locally on Windows x64: `0.14–0.21 s` for `1.8–2.6 s` of speech).

---

## 3. Step-by-Step Installation

### Step A — Install or Build `twow-voice-workers` V2.0 with `espeak-ng`

**Recommended (prebuilt V2.0 release):** Download the matching archive from [`Ildourol/twow-voice-workers` V2.0](https://github.com/Ildourol/twow-voice-workers/releases/tag/V2.0) (Linux ARM64, Linux x64, or Windows x64). On Ubuntu 24.04 Minimal ARM64/x64, install runtime dependencies first:
```bash
sudo apt-get update && sudo apt-get install -y --no-install-recommends libespeak-ng1 espeak-ng-data
```
*(No PocketTTS weights or 120 MP3 clips are needed. Do **not** use the legacy `V1.0` archive for Piper/VITS.)*

**Or build from source:**

#### Oracle Cloud Ubuntu 24.04 Minimal ARM64 (Primary Server)
```bash
sudo apt-get update
sudo apt-get install -y --no-install-recommends \
  git cmake ninja-build g++ libespeak-ng-dev espeak-ng-data

# Fetch pinned deps (whisper.cpp, miniaudio, sherpa-onnx v2.0.4 linux-aarch64 static)
/opt/twow-voice/src/twow-voice-workers/scripts/fetch-deps.sh

# Configure & build with espeak-ng enabled for Piper/VITS
cmake -S /opt/twow-voice/src/twow-voice-workers -B /opt/twow-voice/build-workers -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DGGML_OPENMP=OFF \
  -DTWOW_ENABLE_ESPEAK_NG=ON \
  -DTWOW_DEPS_DIR=/opt/twow-voice/src/twow-voice-workers/deps \
  -DTWOW_BUILD_WORKER_TESTS=ON

cmake --build /opt/twow-voice/build-workers --parallel 3 \
  --target twow-voice-stt twow-voice-tts twow-voice-workers-tests

# Run offline tests
/opt/twow-voice/build-workers/twow-voice-workers-tests

# Copy worker binaries next to mangosd
cp /opt/twow-voice/build-workers/twow-voice-tts /opt/twow-voice/server/
cp /opt/twow-voice/build-workers/twow-voice-stt /opt/twow-voice/server/
```
*(Ubuntu 24.04 keeps `espeak-ng-data` at `/usr/share/espeak-ng-data`.)*

#### Windows 11 (`x86_64`)
1. Download `sherpa-onnx-v2.0.4-win-x64-static-MD-Release-lib.tar.bz2`, `c-api.h` (`v2.0.4`), `whisper.cpp` (pinned commit), `miniaudio` (pinned commit), and `espeak-ng` (`1.52.0` MSI + `speak_lib.h` + import `.lib`).
2. Configure with `-DTWOW_ENABLE_ESPEAK_NG=ON`, `-DESPEAK_NG_INCLUDE_DIR=<include>`, `-DESPEAK_NG_LIBRARY=<espeak-ng.lib>`, and pass the 16 `.lib` filenames via `-DTWOW_SHERPA_STATIC_LIBS=...`.
3. Copy `twow-voice-tts.exe`, `twow-voice-stt.exe`, `libespeak-ng.dll`, and the `espeak-ng-data\` folder next to `mangosd.exe`.

---

### Step B — Download Spoken Players English Voices (Outside Git)

Expected folder layout under your server directory:
```text
<server>/
  mangosd (or mangosd.exe)
  twow-voice-tts (or twow-voice-tts.exe)
  twow-voice-stt (or twow-voice-stt.exe)
  espeak-ng-data/                     # on Windows copy from eSpeak NG; on Ubuntu use /usr/share/espeak-ng-data
  voice_models/
    stt/
      ggml-base-q8_0.bin              # Whisper STT model
      ggml-silero-v6.2.0.bin          # Optional VAD pre-gate
    vits/
      spoken-players-en/              # Downloaded directly from Hugging Face (NOT in Git!)
        bloodelf_female/
          model.onnx
          tokens.txt
          voice.json
        human_male/
        orc_male/
        dwarf_male/
        leaders/
        murloc/
        ... (48 English model folders total, ~3.45 GiB)
```

Using the included SHA-256-pinned installer [`tools/install_english_piper.py`](../tools/install_english_piper.py) (verifies existing files offline by default; requires explicit `--download-after-rights-confirmed` to fetch **English only**, skipping `es/*`):
```bash
# Offline verification only (zero network):
python3 tools/install_english_piper.py <server>

# Download & SHA-256 verify all 144 English Piper files + 2 STT files (only after reviewing upstream terms):
python3 tools/install_english_piper.py <server> --download-after-rights-confirmed
```
Alternatively, with `huggingface_hub`:
```bash
pip install -U huggingface_hub
python3 - <<'PY'
from huggingface_hub import snapshot_download
snapshot_download(
    repo_id="sahnetee/spoken-players",
    revision="4d3d475137039e03424a6fe91c36310396b6290a",
    local_dir="voice_models/vits/spoken-players-en",
    ignore_patterns=["es/*", "README.md", ".gitattributes"],
)
PY
```
*(To also grab Spanish, remove `"es/*"` from `ignore_patterns`, or download `es/*` into `voice_models/vits/spoken-players-es`.)*

---

### Step C — Configure `mod-twow-voice-integration.conf`

Edit `<server>/modules/mod-twow-voice-integration.conf`:

**Linux Ubuntu 24.04 ARM64:**
```ini
TwowVoiceIntegration.ServerOffload.TtsBackend = worker
TwowVoiceIntegration.ServerOffload.TtsWorkerPath = ./twow-voice-tts
TwowVoiceIntegration.ServerOffload.TtsBackendMode = vits
TwowVoiceIntegration.ServerOffload.TtsModelDir = voice_models/vits/spoken-players-en
TwowVoiceIntegration.ServerOffload.TtsEspeakDataDir = /usr/share/espeak-ng-data
TwowVoiceIntegration.ServerOffload.TtsVitsVoiceOverride =
TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot = voice_models
```

**Windows 11 x64:**
```ini
TwowVoiceIntegration.ServerOffload.TtsBackend = worker
TwowVoiceIntegration.ServerOffload.TtsWorkerPath = twow-voice-tts.exe
TwowVoiceIntegration.ServerOffload.TtsBackendMode = vits
TwowVoiceIntegration.ServerOffload.TtsModelDir = voice_models/vits/spoken-players-en
TwowVoiceIntegration.ServerOffload.TtsEspeakDataDir = espeak-ng-data
TwowVoiceIntegration.ServerOffload.TtsVitsVoiceOverride =
TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot = voice_models
```

- **Pin one specific voice (optional):** Set `TtsVitsVoiceOverride = vits:leaders:2` (format `vits:<model_id>:<speaker_id>`). Leave empty for automatic race/gender switching across all 48 folders.
- **Single-model folder mode:** Point `TtsModelDir` at one folder (e.g. `voice_models/vits/spoken-players-en/orc_male`) to load only that folder.
- **Using a different language (e.g. Greek, French, German):** Place that language's Piper `.onnx` + `tokens.txt` + `voice.json` (with `"voice": "el"` / `"fr"` / `"de"`) from `https://huggingface.co/rhasspy/piper-voices` into its own folder under `voice_models/vits/` and point `TtsModelDir` at it.
- **Rollback / Optional PocketTTS Fallback (NOT installed by default):** PocketTTS code stays inside `twow-voice-workers` as a zero-overhead fallback (`--backend pocket`), but **do NOT download PocketTTS weights (~644 MB)** unless you specifically need it. If you ever do stage PocketTTS files in `voice_models/tts/`, switch with `TtsBackendMode = pocket` and `TtsModelDir = voice_models/tts`.

---

### Step D — Verify After Installing
1. Run `twow-voice-workers-tests` (must exit `0` with all checks passing).
2. Confirm `twow-voice-tts --help` lists `--backend`, `--espeak-data`, and `--model-cache-mb`.
3. Start `mangosd` and check logs for:
   `[mod-twow-voice-integration] initialized: enabled=1 ... offload=1`
4. Log in with `TwowVoice` client addon and speak near NPCs/bots of different races (Human, Orc, Dwarf, Blood Elf) — each race loads its matching folder automatically on first speech line.

---

## 4. Ready-to-Paste Agent Installation Prompt

> **Copy this prompt for an installing agent:**
>
> "Do NOT commit, bundle, or upload any voice weights to GitHub. Check free disk space first (need ≥5 GB for English Spoken Players voices). Install `libespeak-ng-dev` and `espeak-ng-data` on Ubuntu 24.04 ARM64 (or unpack `espeak-ng` 1.52.0 on Windows 11). Build `twow-voice-workers` with `-DTWOW_ENABLE_ESPEAK_NG=ON -DGGML_OPENMP=OFF -DTWOW_BUILD_WORKER_TESTS=ON`, run `twow-voice-workers-tests`, and install `twow-voice-tts` and `twow-voice-stt` next to `mangosd`. Download only the English models from `https://huggingface.co/sahnetee/spoken-players` pinned at revision `4d3d475137039e03424a6fe91c36310396b6290a` (ignore `es/*`) into `<server>/voice_models/vits/spoken-players-en/` strictly outside Git, verifying byte sizes and SHA-256 hashes against the manifest. Configure `mod-twow-voice-integration.conf` with `TtsBackendMode = vits`, `TtsModelDir = voice_models/vits/spoken-players-en`, `TtsEspeakDataDir = /usr/share/espeak-ng-data` (Linux) or `espeak-ng-data` (Windows), and empty `TtsVitsVoiceOverride` for automatic race/gender switching. Keep any existing PocketTTS backup untouched as rollback, verify startup logs, and run one test synthesis check before reporting complete."
