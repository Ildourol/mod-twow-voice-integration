#!/usr/bin/env bash
# Dry-run-default preflight, optional dependency setup, and verification script
# for mod-twow-voice-integration on Linux / POSIX.
#
# Default behavior (no mutating flags) is strictly READ-ONLY.
# NEVER compiles, NEVER executes SQL, and NEVER overwrites an existing .conf file.

set -euo pipefail

OPUS_REPO_URL="https://github.com/xiph/opus.git"
OPUS_PINNED_COMMIT="02ba31e11009478dfde4a0604f2e56a8cefd7548"
SERVER_WORKERS_RELEASE_URL="https://github.com/Ildourol/mod-twow-voice-integration/releases/tag/V1.0"
WORKERS_REPO_URL="https://github.com/Ildourol/twow-voice-workers.git"
WORKERS_PINNED_COMMIT="4a06b98d680946de3d3659b30e58cf1039aef807"
LINUX_WORKERS_ARM64_ARCHIVE="TwowVoice-Server-Workers-V1.0-linux-arm64.tar.gz"
LINUX_WORKERS_ARM64_URL="https://github.com/Ildourol/mod-twow-voice-integration/releases/download/V1.0/${LINUX_WORKERS_ARM64_ARCHIVE}"
LINUX_WORKERS_ARM64_SHA256="705a8a225053f12a6c7ba6a08507e5536205023bda4149d35b8602d2abca3abc"
LINUX_WORKERS_X64_ARCHIVE="TwowVoice-Server-Workers-V1.0-linux-x64.tar.gz"
LINUX_WORKERS_X64_URL="https://github.com/Ildourol/mod-twow-voice-integration/releases/download/V1.0/${LINUX_WORKERS_X64_ARCHIVE}"
LINUX_WORKERS_X64_SHA256="c4683a7227b61baf690ae8e345a98109a6acbb747db6f63ea8b3863c7cd9d098"
CLIENT_RELEASE_URL="https://github.com/Ildourol/mod-twow-proximity-voice/releases/tag/V1.0"

REQUIRED_TWOW_HEADERS=(
  "AddonFrameCodec.hpp"
  "LocalIpcProtocol.hpp"
  "RelayControlProtocol.hpp"
  "ServerAudioBus.hpp"
  "VoiceConfig.hpp"
  "VoiceModePolicy.hpp"
  "VoiceProtocol.hpp"
)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
MODULE_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

CORE_ROOT=""
PREFIX=""
WORKERS_DIR=""
FETCH_OPUS=0
FETCH_WORKERS_SRC=0
DOWNLOAD_WORKERS=0
COPY_CONF=0
DOWNLOAD_MODELS=0
ACCEPT_MODEL_LICENSES=0
INCLUDE_TTS=0
STT_MODEL="base-q8_0"

usage() {
  cat <<'EOF'
Usage: ./tools/install-voice-integration.sh [options]

Default mode is read-only DRY-RUN (preflight report + printed commands).

Options:
  --core-root <path>              Path to Ildourol/core checkout
  --prefix <path>                 Server install prefix (conf: <prefix>/etc/modules/, bin: <prefix>/bin/)
  --workers-dir <path>            Destination for --fetch-workers-src (default: <parent-of-core>/twow-voice-workers)
  --fetch-opus                    Clone pinned xiph/opus commit into deps/opus (only if absent)
  --download-workers              Download & SHA-256 verify prebuilt Linux workers (arm64/x64) + 120 .mp3 clips
                                  into <prefix>/bin/ (requires --prefix)
  --fetch-workers-src             Clone pinned standalone Ildourol/twow-voice-workers repo outside core/
  --copy-conf                     Copy .conf.dist to <prefix>/etc/modules/ (only if absent)
  --download-models               Download & SHA-256 verify models into <prefix>/bin/voice_models
                                  (requires --prefix and --accept-model-licenses)
  --accept-model-licenses         Explicitly accept upstream model license terms (fail-closed gate)
  --include-tts                   Include PocketTTS ONNX archives with --download-models
  --stt-model <variant>           base-q8_0 (default) | tiny-q8_0 | small-q8_0
  --help                          Show this help text
EOF
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --core-root)
      [[ $# -ge 2 ]] || { echo "ERROR: --core-root requires a path." >&2; exit 2; }
      CORE_ROOT="$2"
      shift 2
      ;;
    --prefix)
      [[ $# -ge 2 ]] || { echo "ERROR: --prefix requires a path." >&2; exit 2; }
      PREFIX="$2"
      shift 2
      ;;
    --workers-dir)
      [[ $# -ge 2 ]] || { echo "ERROR: --workers-dir requires a path." >&2; exit 2; }
      WORKERS_DIR="$2"
      shift 2
      ;;
    --fetch-opus)
      FETCH_OPUS=1
      shift
      ;;
    --download-workers)
      DOWNLOAD_WORKERS=1
      shift
      ;;
    --fetch-workers-src)
      FETCH_WORKERS_SRC=1
      shift
      ;;
    --copy-conf)
      COPY_CONF=1
      shift
      ;;
    --download-models)
      DOWNLOAD_MODELS=1
      shift
      ;;
    --accept-model-licenses)
      ACCEPT_MODEL_LICENSES=1
      shift
      ;;
    --include-tts)
      INCLUDE_TTS=1
      shift
      ;;
    --stt-model)
      [[ $# -ge 2 ]] || { echo "ERROR: --stt-model requires a value." >&2; exit 2; }
      STT_MODEL="$2"
      shift 2
      ;;
    --help|-h)
      usage
      exit 0
      ;;
    *)
      echo "ERROR: Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
  esac
done

case "${STT_MODEL}" in
  base-q8_0|tiny-q8_0|small-q8_0) ;;
  *)
    echo "ERROR: Invalid --stt-model '${STT_MODEL}'. Expected base-q8_0, tiny-q8_0, or small-q8_0." >&2
    exit 2
    ;;
esac

if [[ "${DOWNLOAD_MODELS}" -eq 1 ]]; then
  if [[ "${ACCEPT_MODEL_LICENSES}" -ne 1 ]]; then
    echo "ERROR: Refusing --download-models without --accept-model-licenses (PocketTTS CC-BY-4.0, Silero VAD unverified weight terms, Whisper weights)." >&2
    exit 1
  fi
  if [[ -z "${PREFIX}" ]]; then
    echo "ERROR: Refusing --download-models without --prefix (models must go to <prefix>/bin/voice_models, never into the git repo)." >&2
    exit 2
  fi
fi

if [[ "${DOWNLOAD_WORKERS}" -eq 1 && -z "${PREFIX}" ]]; then
  echo "ERROR: Refusing --download-workers without --prefix (workers must go to <prefix>/bin/, never into the git repo)." >&2
  exit 2
fi

MUTATING=0
if [[ "${FETCH_OPUS}" -eq 1 || "${DOWNLOAD_WORKERS}" -eq 1 || "${FETCH_WORKERS_SRC}" -eq 1 || "${COPY_CONF}" -eq 1 || "${DOWNLOAD_MODELS}" -eq 1 ]]; then
  MUTATING=1
fi

WARNINGS=0
FAILURES=0

check_msg() {
  local status="$1"
  local label="$2"
  local detail="$3"
  printf '[%s] %s: %s\n' "${status}" "${label}" "${detail}"
}

sha256_file() {
  local path="$1"
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "${path}" | awk '{print tolower($1)}'
  elif command -v shasum >/dev/null 2>&1; then
    shasum -a 256 "${path}" | awk '{print tolower($1)}'
  else
    echo "ERROR: Neither sha256sum nor shasum found." >&2
    return 1
  fi
}

echo "================================================================="
echo " mod-twow-voice-integration Setup & Preflight (Linux/POSIX)"
echo "================================================================="
if [[ "${MUTATING}" -eq 1 ]]; then
  echo "Mode:        APPLY (explicit flags enabled)"
else
  echo "Mode:        DRY-RUN / READ-ONLY (no changes made)"
fi
echo "Module root: ${MODULE_ROOT}"
echo "Core root:   ${CORE_ROOT:-'(not specified)'}"
echo "Prefix:      ${PREFIX:-'(not specified)'}"
echo ""

# -----------------------------------------------------------------------------
# 1. Module layout & sibling module checks
# -----------------------------------------------------------------------------
echo "--- 1. Module Layout & Sibling Detection ---"
if [[ -n "${CORE_ROOT}" ]]; then
  EXPECTED_MOD="${CORE_ROOT%/}/modules/mod-twow-voice-integration"
  if [[ -d "${EXPECTED_MOD}" ]]; then
    REAL_EXPECTED="$(cd "${EXPECTED_MOD}" && pwd)"
    if [[ "${REAL_EXPECTED}" == "${MODULE_ROOT}" ]]; then
      check_msg "OK" "Module location" "${REAL_EXPECTED}"
    else
      check_msg "WARN" "Module location" "Found at '${REAL_EXPECTED}', but script ran from '${MODULE_ROOT}'."
      WARNINGS=$((WARNINGS + 1))
    fi
  else
    check_msg "FAIL" "Module location" "Not found at expected path '${EXPECTED_MOD}'."
    FAILURES=$((FAILURES + 1))
  fi

  FOUND_AV=""
  for av in mod-twow-azeroth-voices mod-azeroth-voices; do
    if [[ -d "${CORE_ROOT%/}/modules/${av}" ]]; then
      FOUND_AV="${FOUND_AV:+${FOUND_AV}, }${av}"
    fi
  done
  if [[ -n "${FOUND_AV}" ]]; then
    check_msg "OK" "Azeroth Voices sibling" "Detected: ${FOUND_AV}"
    SHARED_BUS="${CORE_ROOT%/}/modules/shared/include/TwowVoice/ServerAudioBus.hpp"
    if [[ -f "${SHARED_BUS}" ]]; then
      check_msg "OK" "Shared bus header" "${SHARED_BUS} present (enables AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1 for dynamic builds)."
    else
      check_msg "WARN" "Shared bus header" "Missing '${SHARED_BUS}'. For -DMODULES=dynamic builds with ${FOUND_AV}, copy ServerAudioBus.hpp (and VoiceModePolicy.hpp) to core/modules/shared/include/TwowVoice/ so AV enables AZEROTH_VOICES_HAS_TWOW_VOICE_BUS=1."
      WARNINGS=$((WARNINGS + 1))
    fi
  else
    check_msg "INFO" "Azeroth Voices sibling" "Not detected under <core-root>/modules/."
  fi

  if [[ -d "${CORE_ROOT%/}/modules/mod-twow-proximity-voice" ]]; then
    check_msg "OK" "Proximity voice sibling" "${CORE_ROOT%/}/modules/mod-twow-proximity-voice"
  else
    check_msg "INFO" "Proximity voice sibling" "Not detected (standalone mode uses UDP 9442 / TCP 9444)."
  fi
else
  check_msg "INFO" "Module location" "Pass --core-root <path> to verify placement and sibling modules."
fi
echo ""

# -----------------------------------------------------------------------------
# 2. Vendored / shared headers
# -----------------------------------------------------------------------------
echo "--- 2. Protocol Headers & Worker IPC ---"
PARENT_DIR="$(dirname "${MODULE_ROOT}")"
TWOW_HEADER_DIR=""
if [[ -d "${MODULE_ROOT}/deps/include/TwowVoice" ]]; then
  TWOW_HEADER_DIR="${MODULE_ROOT}/deps/include/TwowVoice"
elif [[ -d "${PARENT_DIR}/shared/include/TwowVoice" ]]; then
  TWOW_HEADER_DIR="${PARENT_DIR}/shared/include/TwowVoice"
fi

if [[ -n "${TWOW_HEADER_DIR}" ]]; then
  MISSING_HDRS=""
  for hdr in "${REQUIRED_TWOW_HEADERS[@]}"; do
    if [[ ! -f "${TWOW_HEADER_DIR}/${hdr}" ]]; then
      MISSING_HDRS="${MISSING_HDRS:+${MISSING_HDRS}, }${hdr}"
    fi
  done
  if [[ -z "${MISSING_HDRS}" ]]; then
    check_msg "OK" "TwowVoice headers" "All ${#REQUIRED_TWOW_HEADERS[@]} required headers present in '${TWOW_HEADER_DIR}'."
  else
    check_msg "FAIL" "TwowVoice headers" "Missing in '${TWOW_HEADER_DIR}': ${MISSING_HDRS}"
    FAILURES=$((FAILURES + 1))
  fi
else
  check_msg "FAIL" "TwowVoice headers" "Not found at '${MODULE_ROOT}/deps/include/TwowVoice' or '${PARENT_DIR}/shared/include/TwowVoice'."
  FAILURES=$((FAILURES + 1))
fi

FOUND_IPC=""
for cand in \
  "${MODULE_ROOT}/deps/include/workers_common/WorkerIpc.hpp" \
  "${PARENT_DIR}/shared/workers_common/WorkerIpc.hpp" \
  "${MODULE_ROOT}/../../client/twow-voice-client/workers/common/WorkerIpc.hpp" \
  "${MODULE_ROOT}/../../../client/twow-voice-client/workers/common/WorkerIpc.hpp"; do
  if [[ -f "${cand}" ]]; then
    FOUND_IPC="${cand}"
    break
  fi
done
if [[ -n "${FOUND_IPC}" ]]; then
  check_msg "OK" "WorkerIpc.hpp" "${FOUND_IPC}"
else
  check_msg "FAIL" "WorkerIpc.hpp" "Not found in deps/include/workers_common/ or ../shared/workers_common/ (pass -DTWOW_VOICE_WORKERS_COMMON_DIR=<path> to CMake if stored elsewhere)."
  FAILURES=$((FAILURES + 1))
fi
echo ""

# -----------------------------------------------------------------------------
# 3. SQL migration
# -----------------------------------------------------------------------------
echo "--- 3. SQL Migration ---"
SQL_SIBLING="${PARENT_DIR}/mod-twow-proximity-voice/data/sql/characters/001_twow_voice_init.sql"
SQL_LOCAL="${MODULE_ROOT}/data/sql/characters/001_twow_voice_init.sql"
SQL_FOR_PRINT="${SQL_SIBLING}"
if [[ -f "${SQL_SIBLING}" ]]; then
  check_msg "OK" "SQL init file" "Canonical schema found in sibling mod-twow-proximity-voice: '${SQL_SIBLING}'."
elif [[ -f "${SQL_LOCAL}" ]]; then
  SQL_FOR_PRINT="${SQL_LOCAL}"
  check_msg "OK" "SQL init file" "${SQL_LOCAL}"
else
  check_msg "FAIL" "SQL init file" "Missing canonical '${SQL_SIBLING}' (never place sql/manual_rollback/001_twow_voice_rollback.sql.manual in data/sql/)."
  FAILURES=$((FAILURES + 1))
fi
echo ""

# -----------------------------------------------------------------------------
# 4. Build toolchain & system libraries
# -----------------------------------------------------------------------------
echo "--- 4. Toolchain, OpenSSL & libopus ---"
if command -v cmake >/dev/null 2>&1; then
  check_msg "OK" "cmake" "$(cmake --version | head -n 1)"
else
  check_msg "WARN" "cmake" "Not found on PATH."
  WARNINGS=$((WARNINGS + 1))
fi

FOUND_CXX=""
for cxx in g++ clang++ c++; do
  if command -v "${cxx}" >/dev/null 2>&1; then
    FOUND_CXX="${cxx} ($("${cxx}" --version | head -n 1))"
    break
  fi
done
if [[ -n "${FOUND_CXX}" ]]; then
  check_msg "OK" "C++ compiler" "${FOUND_CXX}"
else
  check_msg "WARN" "C++ compiler" "No g++, clang++, or c++ found on PATH."
  WARNINGS=$((WARNINGS + 1))
fi

OPENSSL_OK=0
if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists openssl 2>/dev/null; then
  OPENSSL_OK=1
  check_msg "OK" "OpenSSL" "pkg-config openssl $(pkg-config --modversion openssl 2>/dev/null || echo 'found')"
else
  for inc in /usr/include/openssl/evp.h /usr/local/include/openssl/evp.h /opt/homebrew/include/openssl/evp.h; do
    if [[ -f "${inc}" ]]; then
      OPENSSL_OK=1
      check_msg "OK" "OpenSSL" "Found ${inc}"
      break
    fi
  done
fi
if [[ "${OPENSSL_OK}" -eq 0 ]]; then
  check_msg "WARN" "OpenSSL" "openssl/evp.h not found (install libssl-dev / openssl-devel)."
  WARNINGS=$((WARNINGS + 1))
fi

OPUS_DEST="${MODULE_ROOT}/deps/opus"
FOUND_OPUS=""
if command -v pkg-config >/dev/null 2>&1 && pkg-config --exists opus 2>/dev/null; then
  FOUND_OPUS="pkg-config opus ($(pkg-config --modversion opus 2>/dev/null || echo 'system'))"
else
  for cand in \
    "${MODULE_ROOT}/deps/opus/CMakeLists.txt" \
    "${MODULE_ROOT}/../../repositories/dependencies/opus/CMakeLists.txt" \
    "${MODULE_ROOT}/../../../repositories/dependencies/opus/CMakeLists.txt" \
    "${PARENT_DIR}/shared/deps/opus/CMakeLists.txt"; do
    if [[ -f "${cand}" ]]; then
      FOUND_OPUS="$(dirname "${cand}")"
      break
    fi
  done
fi

if [[ -n "${FOUND_OPUS}" ]]; then
  check_msg "OK" "libopus" "${FOUND_OPUS}"
  if [[ "${FETCH_OPUS}" -eq 1 ]]; then
    check_msg "INFO" "--fetch-opus" "Skipped (libopus is already available)."
  fi
elif [[ "${FETCH_OPUS}" -eq 1 ]]; then
  if ! command -v git >/dev/null 2>&1; then
    check_msg "FAIL" "--fetch-opus" "git not found on PATH."
    FAILURES=$((FAILURES + 1))
  elif [[ -d "${OPUS_DEST}" ]] && [[ -n "$(ls -A "${OPUS_DEST}" 2>/dev/null || true)" ]]; then
    check_msg "FAIL" "--fetch-opus" "Destination '${OPUS_DEST}' exists and is not empty; refusing to overwrite."
    FAILURES=$((FAILURES + 1))
  else
    mkdir -p "$(dirname "${OPUS_DEST}")"
    check_msg "ACTION" "--fetch-opus" "Cloning ${OPUS_REPO_URL} into '${OPUS_DEST}'..."
    git clone "${OPUS_REPO_URL}" "${OPUS_DEST}"
    check_msg "ACTION" "--fetch-opus" "Checking out pinned commit ${OPUS_PINNED_COMMIT}..."
    git -C "${OPUS_DEST}" checkout --detach "${OPUS_PINNED_COMMIT}"
    check_msg "OK" "libopus" "Fetched pinned commit ${OPUS_PINNED_COMMIT} at '${OPUS_DEST}'."
  fi
else
  check_msg "WARN" "libopus" "Not found. Install libopus-dev, re-run with --fetch-opus (xiph/opus@${OPUS_PINNED_COMMIT}), or pass -DTWOW_VOICE_OPUS_DIR=<path>."
  WARNINGS=$((WARNINGS + 1))
fi
echo ""

# -----------------------------------------------------------------------------
# 5. Configuration file (<prefix>/etc/modules/mod-twow-voice-integration.conf)
# -----------------------------------------------------------------------------
echo "--- 5. Module Configuration ---"
CONF_DIST="${MODULE_ROOT}/conf/mod-twow-voice-integration.conf.dist"
if [[ -f "${CONF_DIST}" ]]; then
  check_msg "OK" "Config template" "${CONF_DIST}"
else
  check_msg "FAIL" "Config template" "Missing '${CONF_DIST}'."
  FAILURES=$((FAILURES + 1))
fi

if [[ -n "${PREFIX}" ]]; then
  CONF_DEST="${PREFIX%/}/etc/modules/mod-twow-voice-integration.conf"
  if [[ -f "${CONF_DEST}" ]]; then
    check_msg "OK" "Active .conf" "Exists at '${CONF_DEST}' (never overwritten by this script)."
    if [[ "${COPY_CONF}" -eq 1 ]]; then
      check_msg "INFO" "--copy-conf" "Skipped because destination already exists."
    fi
  elif [[ "${COPY_CONF}" -eq 1 ]]; then
    if [[ ! -f "${CONF_DIST}" ]]; then
      check_msg "FAIL" "--copy-conf" "Source template missing: '${CONF_DIST}'."
      FAILURES=$((FAILURES + 1))
    else
      mkdir -p "$(dirname "${CONF_DEST}")"
      cp -n "${CONF_DIST}" "${CONF_DEST}"
      check_msg "OK" "--copy-conf" "Copied template to '${CONF_DEST}'. Review settings before starting mangosd."
    fi
  else
    check_msg "WARN" "Active .conf" "Missing at '${CONF_DEST}'. Re-run with --copy-conf to create from .conf.dist."
    WARNINGS=$((WARNINGS + 1))
  fi
else
  check_msg "INFO" "Active .conf" "Pass --prefix <path> to check <prefix>/etc/modules/mod-twow-voice-integration.conf."
fi
echo ""

# -----------------------------------------------------------------------------
# 6. Optional model download (explicit opt-in; SHA-256 verified)
# -----------------------------------------------------------------------------
download_models_from_manifest() {
  local manifest_path="${MODULE_ROOT}/tools/MODEL_PACK_MANIFEST.json"
  local model_root="${PREFIX%/}/bin/voice_models"
  if [[ ! -f "${manifest_path}" ]]; then
    echo "ERROR: Manifest not found at '${manifest_path}'." >&2
    exit 2
  fi
  if ! command -v curl >/dev/null 2>&1; then
    echo "ERROR: curl is required for --download-models." >&2
    exit 2
  fi

  local stt_id="whisper-${STT_MODEL}"
  local ids=("${stt_id}" "silero-vad-v6.2.0-ggml")
  if [[ "${INCLUDE_TTS}" -eq 1 ]]; then
    ids+=("pocket-tts-int8-onnx-2026-01-26" "pocket-tts-full-2026-01-26")
  fi

  local extractor=""
  if command -v python3 >/dev/null 2>&1; then
    extractor="python3"
  elif command -v jq >/dev/null 2>&1; then
    extractor="jq"
  else
    echo "ERROR: Neither python3 nor jq found to parse MODEL_PACK_MANIFEST.json." >&2
    exit 2
  fi

  echo "--- 6. Downloading Models (explicit opt-in, ${extractor}) ---"
  echo "Destination root: ${model_root}"
  echo "Selected IDs:     ${ids[*]}"

  local dl_failures=0
  for art_id in "${ids[@]}"; do
    local fields=""
    if [[ "${extractor}" == "python3" ]]; then
      fields="$(python3 - "${manifest_path}" "${art_id}" <<'PY'
import json, sys
manifest_path, target_id = sys.argv[1], sys.argv[2]
with open(manifest_path, "r", encoding="utf-8") as f:
    data = json.load(f)
matches = [a for a in data.get("artifacts", []) if a.get("id") == target_id]
if len(matches) != 1:
    sys.stderr.write(f"Artifact not found uniquely: {target_id}\n")
    sys.exit(2)
a = matches[0]
print(a["upstream"]["url"])
print(a["installRelativePath"])
print(a["sha256"])
PY
)"
    else
      fields="$(jq -r --arg id "${art_id}" '.artifacts[] | select(.id == $id) | (.upstream.url, .installRelativePath, .sha256)' "${manifest_path}")"
    fi

    local url rel expected_sha
    url="$(printf '%s\n' "${fields}" | sed -n '1p')"
    rel="$(printf '%s\n' "${fields}" | sed -n '2p')"
    expected_sha="$(printf '%s\n' "${fields}" | sed -n '3p' | tr '[:upper:]' '[:lower:]')"

    if [[ -z "${url}" || -z "${rel}" || ! "${expected_sha}" =~ ^[0-9a-f]{64}$ ]]; then
      echo "ERROR: Invalid or unverified manifest entry for '${art_id}' (fail closed)." >&2
      dl_failures=$((dl_failures + 1))
      continue
    fi
    if [[ "${rel}" == /* || "${rel}" == *".."* ]]; then
      echo "ERROR: Unsafe installRelativePath '${rel}' for '${art_id}'." >&2
      dl_failures=$((dl_failures + 1))
      continue
    fi

    local rel_norm="${rel#models/}"
    local dest="${model_root}/${rel_norm}"
    if [[ -f "${dest}" ]]; then
      local existing_sha
      existing_sha="$(sha256_file "${dest}")"
      if [[ "${existing_sha}" == "${expected_sha}" ]]; then
        check_msg "OK" "${art_id}" "Already present with matching SHA-256."
        continue
      else
        echo "ERROR: Existing file '${dest}' has mismatched SHA-256 (${existing_sha} != ${expected_sha}); refusing to overwrite." >&2
        dl_failures=$((dl_failures + 1))
        continue
      fi
    fi

    mkdir -p "$(dirname "${dest}")"
    local part="${dest}.part"
    rm -f "${part}"
    echo "[GET] ${url} -> ${dest}"
    if ! curl -fSL "${url}" -o "${part}"; then
      echo "ERROR: Download failed for '${art_id}'. Removing partial file." >&2
      rm -f "${part}"
      dl_failures=$((dl_failures + 1))
      continue
    fi
    local actual_sha
    actual_sha="$(sha256_file "${part}")"
    if [[ "${actual_sha}" != "${expected_sha}" ]]; then
      echo "ERROR: SHA-256 MISMATCH for '${art_id}' (expected ${expected_sha}, got ${actual_sha}). Removing partial file." >&2
      rm -f "${part}"
      dl_failures=$((dl_failures + 1))
      continue
    fi
    mv "${part}" "${dest}"
    check_msg "OK" "${art_id}" "SHA-256 verified (${actual_sha})."
  done

  if [[ "${dl_failures}" -gt 0 ]]; then
    echo "Model download finished with ${dl_failures} failure(s)." >&2
    exit 1
  fi
  echo "Model download complete. Extract PocketTTS .tar.bz2 archive(s) into ${model_root}/tts/ with 'tar -xjf'."
  echo ""
}

if [[ "${DOWNLOAD_MODELS}" -eq 1 ]]; then
  download_models_from_manifest
fi

# -----------------------------------------------------------------------------
# 6b. Optional prebuilt Linux workers download (SHA-256 verified)
# -----------------------------------------------------------------------------
download_linux_workers() {
  local bin_dir="${PREFIX%/}/bin"
  if ! command -v curl >/dev/null 2>&1; then
    echo "ERROR: curl is required for --download-workers." >&2
    exit 2
  fi
  if ! command -v tar >/dev/null 2>&1; then
    echo "ERROR: tar is required for --download-workers." >&2
    exit 2
  fi

  local machine url archive expected_sha
  machine="$(uname -m)"
  case "${machine}" in
    aarch64|arm64)
      url="${LINUX_WORKERS_ARM64_URL}"
      archive="${LINUX_WORKERS_ARM64_ARCHIVE}"
      expected_sha="${LINUX_WORKERS_ARM64_SHA256}"
      ;;
    x86_64|amd64)
      url="${LINUX_WORKERS_X64_URL}"
      archive="${LINUX_WORKERS_X64_ARCHIVE}"
      expected_sha="${LINUX_WORKERS_X64_SHA256}"
      ;;
    *)
      echo "ERROR: Unsupported architecture '${machine}' for prebuilt Linux workers. Use --fetch-workers-src to build from source." >&2
      exit 1
      ;;
  esac

  echo "--- 6b. Downloading Prebuilt Linux Workers (${machine}) ---"
  mkdir -p "${bin_dir}"
  local tmp_dir
  tmp_dir="$(mktemp -d)"
  local dl_path="${tmp_dir}/${archive}"
  echo "[GET] ${url}"
  if ! curl -fSL "${url}" -o "${dl_path}"; then
    rm -rf "${tmp_dir}"
    echo "ERROR: Failed to download '${url}'." >&2
    exit 1
  fi
  local actual_sha
  actual_sha="$(sha256_file "${dl_path}")"
  if [[ "${actual_sha}" != "${expected_sha}" ]]; then
    rm -rf "${tmp_dir}"
    echo "ERROR: SHA-256 MISMATCH for '${archive}' (expected ${expected_sha}, got ${actual_sha})." >&2
    exit 1
  fi
  check_msg "OK" "${archive}" "SHA-256 verified (${actual_sha})."
  tar -xzf "${dl_path}" -C "${tmp_dir}"
  cp -f "${tmp_dir}/twow-voice-stt" "${tmp_dir}/twow-voice-tts" "${bin_dir}/"
  chmod +x "${bin_dir}/twow-voice-stt" "${bin_dir}/twow-voice-tts"
  if [[ -d "${tmp_dir}/voice_models/voices" ]]; then
    mkdir -p "${bin_dir}/voice_models/voices"
    cp -f "${tmp_dir}/voice_models/voices/"* "${bin_dir}/voice_models/voices/"
  fi
  rm -rf "${tmp_dir}"
  check_msg "OK" "Linux workers" "Installed twow-voice-stt, twow-voice-tts, and reference clips into '${bin_dir}'."
  echo ""
}

fetch_workers_source() {
  if ! command -v git >/dev/null 2>&1; then
    echo "ERROR: git is required for --fetch-workers-src." >&2
    exit 2
  fi
  local dest="${WORKERS_DIR}"
  if [[ -z "${dest}" ]]; then
    if [[ -n "${CORE_ROOT}" ]]; then
      dest="$(dirname "${CORE_ROOT%/}")/twow-voice-workers"
    else
      dest="$(dirname "${MODULE_ROOT}")/twow-voice-workers"
    fi
  fi
  echo "--- 6c. Fetching Standalone Worker Source Repo ---"
  if [[ -d "${dest}/.git" ]]; then
    local head
    head="$(git -C "${dest}" rev-parse HEAD 2>/dev/null || true)"
    if [[ "${head}" == "${WORKERS_PINNED_COMMIT}" ]]; then
      check_msg "OK" "twow-voice-workers" "Already at pinned commit ${WORKERS_PINNED_COMMIT} in '${dest}'."
    else
      check_msg "INFO" "twow-voice-workers" "Exists at '${dest}' (HEAD ${head}); fetching pinned ${WORKERS_PINNED_COMMIT}..."
      git -C "${dest}" fetch origin
      git -C "${dest}" checkout --detach "${WORKERS_PINNED_COMMIT}"
    fi
  elif [[ -e "${dest}" ]] && [[ -n "$(ls -A "${dest}" 2>/dev/null || true)" ]]; then
    echo "ERROR: '${dest}' exists and is not empty; refusing to overwrite." >&2
    exit 1
  else
    mkdir -p "$(dirname "${dest}")"
    git clone "${WORKERS_REPO_URL}" "${dest}"
    git -C "${dest}" checkout --detach "${WORKERS_PINNED_COMMIT}"
    check_msg "OK" "twow-voice-workers" "Cloned pinned commit ${WORKERS_PINNED_COMMIT} to '${dest}'."
  fi
  WORKERS_DIR="${dest}"
  echo ""
}

if [[ "${DOWNLOAD_WORKERS}" -eq 1 ]]; then
  download_linux_workers
fi
if [[ "${FETCH_WORKERS_SRC}" -eq 1 ]]; then
  fetch_workers_source
fi

# -----------------------------------------------------------------------------
# 7. Linux workers & models reminder
# -----------------------------------------------------------------------------
if [[ -n "${PREFIX}" ]]; then
  echo "--- Linux Workers & Models Status ---"
  BIN_DIR="${PREFIX%/}/bin"
  for bin in twow-voice-tts twow-voice-stt; do
    if [[ -x "${BIN_DIR}/${bin}" ]]; then
      check_msg "OK" "${bin}" "Executable found at '${BIN_DIR}/${bin}'."
    else
      check_msg "WARN" "${bin}" "Not found at '${BIN_DIR}/${bin}' (run with --download-workers for prebuilt Linux arm64/x64 tarballs, or --fetch-workers-src to build from Ildourol/twow-voice-workers)."
      WARNINGS=$((WARNINGS + 1))
    fi
  done
  if [[ -d "${BIN_DIR}/voice_models/voices" ]]; then
    MP3_COUNT="$(find "${BIN_DIR}/voice_models/voices" -maxdepth 1 -type f -name '*.mp3' | wc -l | tr -d ' ')"
    if [[ "${MP3_COUNT}" -eq 120 ]]; then
      check_msg "OK" "Voice clips" "120 *.mp3 files found in '${BIN_DIR}/voice_models/voices'."
    else
      check_msg "WARN" "Voice clips" "Found ${MP3_COUNT} *.mp3 files in '${BIN_DIR}/voice_models/voices' (expected 120)."
      WARNINGS=$((WARNINGS + 1))
    fi
  else
    check_msg "INFO" "Voice clips" "Directory '${BIN_DIR}/voice_models/voices' not present (extract GPL-3.0 voices/ from ${SERVER_WORKERS_RELEASE_URL} or supply your own non-NC pack)."
  fi
  check_msg "INFO" "Working directory note" "Relative paths in .conf (voice_models/tts, voice_models/stt, voice_models) resolve relative to mangosd's CWD. Launch from '${BIN_DIR}' or set absolute paths."
  echo ""
fi

# -----------------------------------------------------------------------------
# 8. Recommended commands (NEVER auto-executed)
# -----------------------------------------------------------------------------
CMAKE_SRC="${CORE_ROOT:-<path-to-core>}"
CMAKE_BUILD="<out-of-tree-build-dir>"
if [[ -n "${CORE_ROOT}" ]]; then
  CMAKE_BUILD="$(dirname "${CORE_ROOT%/}")/build-twow-voice"
fi
INSTALL_PREFIX="${PREFIX:-<path-to-prefix>}"

cat <<EOF
--- Recommended Commands (NOT executed automatically) ---
1. Configure & build out-of-tree (static modules; requires operator approval):
   cmake -S "${CMAKE_SRC}" -B "${CMAKE_BUILD}" -DMODULES=static -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}"
   cmake --build "${CMAKE_BUILD}" --target mangosd -j\$(nproc)

2. Backup characters DB BEFORE applying SQL (never place rollback SQL in data/sql/):
   mysqldump -u <user> -p --single-transaction <characters_db> > characters_backup_before_twow_voice.sql
   mysql -u <user> -p <characters_db> < "${SQL_FOR_PRINT}"

3. Linux worker binaries (two self-contained options):
   a) Prebuilt release tarballs (recommended; auto-detects arm64/x64, SHA-256 verified, includes 120 .mp3 clips):
      ./tools/install-voice-integration.sh --prefix "${INSTALL_PREFIX}" --download-workers
   b) Build from the standalone GPL-3.0 worker source repo (kept outside core/):
      ./tools/install-voice-integration.sh --core-root "${CMAKE_SRC}" --fetch-workers-src
      cd "${WORKERS_DIR:-<parent-of-core>/twow-voice-workers}"
      ./scripts/fetch-deps.sh --deps-dir ./deps
      cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DTWOW_DEPS_DIR=./deps
      cmake --build build --parallel \$(nproc)
      install -m 0755 build/twow-voice-stt build/twow-voice-tts "${INSTALL_PREFIX}/bin/"
   Release page: ${SERVER_WORKERS_RELEASE_URL}
   Players only need TwowVoice-Client-V1.0.zip (${CLIENT_RELEASE_URL}).

Summary: ${FAILURES} failure(s), ${WARNINGS} warning(s).
EOF

if [[ "${FAILURES}" -gt 0 ]]; then
  exit 1
fi
exit 0
