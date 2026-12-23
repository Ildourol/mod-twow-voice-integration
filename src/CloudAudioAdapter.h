#pragma once
// Server-side Cloud Audio Adapter (OpenAI Audio STT/TTS contract) - C++14-clean, header-only core.
//
// Phase 02 Worker 02 - mod-twow-voice-integration.
// Reference facts (prompt/OpenAI Audio docs findings):
//   * POST /v1/audio/transcriptions : multipart/form-data, configurable model.
//   * POST /v1/audio/speech         : application/json, configurable model,
//                                     input <= 4096 bytes, response_format in {opus,pcm,wav,mp3}.
//
// Guardrails (ADR-004, CLOUD_COST_MODEL.md, Wave B-02):
//   * Separate async worker pool; Submit() never blocks the world thread and workers never touch
//     Player/WorldSession/core state.
//   * API key is resolved from `env:<NAME>` ONLY; literal keys are rejected.
//   * dailySpendCapUsd <= 0.0 / missing / non-finite FAILS CLOSED (zero cloud provider calls).
//   * Per-account opt-in + disclosure-version consent check before every job.
//   * Per-player concurrency cap, bounded queue, bounded retries with capped exponential backoff
//     (and optional Retry-After cap), conservative cost reservation per attempt, UTC-day reset.
//   * No silent paid fallback: cloudFallbackEnabled is forced false. Hybrid refuses cloud audio.
//   * Verified pricing rates are explicit config values; 0.0 fails closed (no speculative pricing).
//   * ICloudAudioProvider + ICloudAudioHttpTransport are injectable; MockCloudAudioProvider and
//     DisabledCloudAudioTransport are provided for unit tests and fail-closed default wiring.
//   * No raw audio/transcript/API key is logged by this code. Results are delivered to the world
//     thread through DrainCompleted() so the caller can route them over the approved side channel.

#include "TwowVoice/VoiceConfig.hpp"
#include "TwowVoice/VoiceProtocol.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace twow_voice {

enum class CloudAudioJobKind : std::uint8_t {
    Stt = 1,
    Tts = 2
};

struct CloudAudioConfig {
    VoicePreset preset = VoicePreset::Hybrid; // Hybrid default; local audio only
    bool cloudFallbackEnabled = false;        // forced false by NormalizeCloudAudioConfig()
    bool customCloudAudioEnabled = false;     // Custom preset must explicitly opt in to cloud
    double dailySpendCapUsd = 0.0;            // 0.0 / missing / non-finite => fail closed
    bool cloudAudioOptInRequired = true;
    std::string disclosureVersion = "1";

    std::uint32_t maxConcurrentPerPlayer = 2;
    std::uint32_t maxRetries = 2;             // retries after the first attempt (0..2)
    std::uint32_t maxUtteranceSec = kMaxUtteranceSeconds;
    std::uint32_t maxTtsChars = 1000;         // <= 4096 OpenAI input bound

    std::size_t maxSttAudioBytes = 4u * 1024u * 1024u;
    std::size_t maxTtsAudioBytes = 2u * 1024u * 1024u;

    std::uint32_t requestTimeoutMs = 30000;
    std::uint32_t retryBaseMs = 250;
    std::uint32_t retryMaxBackoffMs = 2000;
    std::uint32_t maxRetryAfterMs = 5000;

    std::uint32_t workerCount = 2;
    std::uint32_t queueCap = 128;

    std::string audioApiKeySpec = "env:TWOW_VOICE_OPENAI_AUDIO_API_KEY";
    std::string sttEndpoint = "https://api.openai.com/v1/audio/transcriptions";
    std::string ttsEndpoint = "https://api.openai.com/v1/audio/speech";

    // Model identifiers are deliberately empty by default (fail closed -> ModelMissing) until an
    // operator supplies verified model IDs from official OpenAI Audio documentation.
    std::string sttModel;
    std::string ttsModel;
    std::string ttsVoice; // configurable; empty => fail closed
    std::string ttsResponseFormat = "opus";

    // Verified, date-stamped operator rates. 0.0 fails closed (no speculative pricing constants).
    double sttRatePerMinuteUsd = 0.0;
    double ttsRatePer1kCharsUsd = 0.0;
};

struct CloudAudioRequest {
    std::uint64_t requestId = 0;      // server-generated; 0 => adapter assigns one
    std::uint64_t requesterGuid = 0;  // authenticated WorldSession player GUID
    std::uint32_t accountId = 0;
    CloudAudioJobKind kind = CloudAudioJobKind::Stt;

    // Consent state bound to the authenticated account (never client-controlled).
    bool accountOptIn = false;
    std::string optInDisclosureVersion;

    // STT fields
    std::string audioBytes;           // raw audio payload (bounded in memory; never logged)
    std::string audioFilename = "audio.wav";
    std::string audioContentType = "audio/wav";
    // Optional explicit canonical format marker. Raw unframed PCM is accepted ONLY when this is
    // exactly "pcm_s16le_16k"; every other non-RIFF payload is rejected (H-05).
    std::string audioFormat;
    double audioDurationSec = 0.0;    // caller-asserted only (UNTRUSTED); adapter derives duration from bytes
    std::uint32_t audioDurationMs = 0; // caller-asserted only (UNTRUSTED); ignored for policy/cost
    std::string language;             // optional ISO tag; sanitized token

    // TTS fields
    std::string text;                 // bounded input text (<= 4096 bytes; never logged)
    std::string responseFormat = "opus";
    std::string voice;                // optional override; adapter uses config ttsVoice by default
};

struct CloudAudioResult {
    std::uint64_t requestId = 0;
    std::uint64_t requesterGuid = 0;
    bool ok = false;
    VoiceError error = VoiceError::ProviderUnavailable;
    std::string detail;               // short non-sensitive code; never raw payload/transcript/key
    int httpStatus = 0;
    std::uint32_t attempts = 0;
    long retryAfterSeconds = -1;
    double chargedUsd = 0.0;
    std::string audio;                // TTS output audio bytes (bounded)
    std::string text;                 // STT transcript (untrusted text)
    std::string contentType;
};

// ---------------------------------------------------------------------------
// Environment-only API key handling
// ---------------------------------------------------------------------------
inline bool IsEnvOnlyKeySpec(const std::string& spec) {
    static const std::string kPrefix("env:");
    if (spec.compare(0, kPrefix.size(), kPrefix) != 0) return false;
    const std::string name = spec.substr(kPrefix.size());
    if (name.empty() || name.size() > 96) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        const bool alpha = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '_';
        const bool digit = (ch >= '0' && ch <= '9');
        if (i == 0 && !alpha) return false;
        if (!alpha && !digit) return false;
    }
    return true;
}

inline std::string ResolveEnvOnlyApiKey(const std::string& spec) {
    if (!IsEnvOnlyKeySpec(spec)) return std::string();
    static const std::string kPrefix("env:");
    const std::string name = spec.substr(kPrefix.size());
    const char* value = std::getenv(name.c_str());
    return value ? std::string(value) : std::string();
}

// API key env values must be a single printable-ASCII token: reject CR/LF/whitespace/control
// characters (prevents Authorization header injection) without ever echoing the value.
inline bool IsValidEnvApiKeyValue(const std::string& value) {
    if (value.empty() || value.size() > 4096) return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(value[i]);
        if (ch <= 0x20 || ch >= 0x7F) return false;
    }
    return true;
}

// Restrict transport-supplied error text to [A-Za-z0-9_.-]{1,64} and never pass through a secret.
inline std::string SanitizeCloudErrorDetail(const std::string& raw, const std::string& secret) {
    if (!secret.empty() && raw.find(secret) != std::string::npos) return "transport_error";
    std::string out;
    out.reserve(64);
    for (std::size_t i = 0; i < raw.size() && out.size() < 64; ++i) {
        const unsigned char ch = static_cast<unsigned char>(raw[i]);
        const bool alpha = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
        const bool digit = (ch >= '0' && ch <= '9');
        if (alpha || digit || ch == '_' || ch == '.' || ch == '-') {
            out.push_back(static_cast<char>(ch));
        }
    }
    if (out.empty()) return "transport_error";
    return out;
}

// Explicit opt-in marker for raw unframed 16 kHz mono s16le PCM (H-05).
inline bool IsExplicitRawPcmFormat(const std::string& format) {
    return format == "pcm_s16le_16k";
}

// Canonical STT audio: 16 kHz mono signed 16-bit little-endian PCM. Accepted containers:
//   * RIFF/WAVE with PCM fmt chunk (16 kHz, mono, 16-bit) and non-empty data chunk
//   * raw unframed PCM ONLY when allowRawPcm is true (audioFormat == "pcm_s16le_16k")
inline std::uint16_t ReadLe16At(const std::string& bytes, std::size_t off) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[off])) |
        (static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[off + 1])) << 8));
}

inline std::uint32_t ReadLe32At(const std::string& bytes, std::size_t off) {
    return static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off])) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 1])) << 8) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 2])) << 16) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[off + 3])) << 24);
}

inline bool DecodeSttPcmDurationMs(const std::string& audioBytes,
                                   std::uint64_t& outDurationMs,
                                   bool allowRawPcm = false) {
    outDurationMs = 0;
    static const std::uint64_t kBytesPerSecond = 16000ULL * 2ULL; // 16 kHz mono s16le
    if (audioBytes.empty()) return false;

    const bool riff = audioBytes.size() >= 12 &&
        audioBytes.compare(0, 4, "RIFF") == 0 &&
        audioBytes.compare(8, 4, "WAVE") == 0;
    if (riff) {
        bool haveFmt = false;
        bool haveData = false;
        std::uint64_t dataBytes = 0;
        std::size_t off = 12;
        while (off + 8 <= audioBytes.size()) {
            const std::string id = audioBytes.substr(off, 4);
            const std::uint32_t chunkSize = ReadLe32At(audioBytes, off + 4);
            off += 8;
            if (static_cast<std::uint64_t>(off) + static_cast<std::uint64_t>(chunkSize) > audioBytes.size()) {
                return false; // truncated chunk
            }
            if (id == "fmt ") {
                if (chunkSize < 16) return false;
                const std::uint16_t audioFormat = ReadLe16At(audioBytes, off);
                const std::uint16_t channels = ReadLe16At(audioBytes, off + 2);
                const std::uint32_t sampleRate = ReadLe32At(audioBytes, off + 4);
                const std::uint16_t bitsPerSample = ReadLe16At(audioBytes, off + 14);
                // Require canonical PCM: format=1, mono, 16-bit, 16 kHz.
                if (audioFormat != 1 || channels != 1 || bitsPerSample != 16 || sampleRate != 16000) {
                    return false;
                }
                haveFmt = true;
            } else if (id == "data") {
                dataBytes = chunkSize;
                haveData = true;
            }
            off += chunkSize;
            if ((chunkSize & 1u) != 0 && off < audioBytes.size()) ++off; // RIFF word alignment
        }
        if (!haveFmt || !haveData || dataBytes < 2 || (dataBytes & 1ULL) != 0) return false;
        outDurationMs = (dataBytes * 1000ULL) / kBytesPerSecond;
        if (outDurationMs == 0) outDurationMs = 1;
        return true;
    }

    // Malformed RIFF-prefixed payloads are rejected rather than treated as raw PCM.
    if (audioBytes.size() >= 4 && audioBytes.compare(0, 4, "RIFF") == 0) return false;
    // Arbitrary non-RIFF payloads are rejected unless the caller explicitly indicated
    // canonical raw PCM via audioFormat == "pcm_s16le_16k".
    if (!allowRawPcm) return false;
    if (audioBytes.size() < 2 || (audioBytes.size() & 1u) != 0) return false;
    outDurationMs = (static_cast<std::uint64_t>(audioBytes.size()) * 1000ULL) / kBytesPerSecond;
    if (outDurationMs == 0) outDurationMs = 1;
    return true;
}

inline bool CloudAudioConfigFailClosedReason(const CloudAudioConfig& cfg,
                                             VoiceError& outError,
                                             std::string& outDetail) {
    if (cfg.preset == VoicePreset::Hybrid) {
        outError = VoiceError::DisallowedByServerPolicy;
        outDetail = "hybrid_local_audio_only";
        return true;
    }
    if (cfg.preset == VoicePreset::Custom && !cfg.customCloudAudioEnabled) {
        outError = VoiceError::DisallowedByServerPolicy;
        outDetail = "custom_cloud_audio_disabled";
        return true;
    }
    if (cfg.preset != VoicePreset::Cloud && cfg.preset != VoicePreset::Custom) {
        outError = VoiceError::DisallowedByServerPolicy;
        outDetail = "preset_invalid";
        return true;
    }
    if (cfg.cloudFallbackEnabled) {
        outError = VoiceError::DisallowedByServerPolicy;
        outDetail = "cloud_fallback_forbidden";
        return true;
    }
    if (!std::isfinite(cfg.dailySpendCapUsd) || cfg.dailySpendCapUsd <= 0.0) {
        outError = VoiceError::SpendCapExceeded;
        outDetail = "daily_spend_cap_disabled";
        return true;
    }
    return false;
}

struct CloudAudioEndpoint {
    bool valid = false;
    std::string host;
    std::uint16_t port = 443;
    std::string path;
};

// Strict HTTPS endpoint parser for WinHTTP request construction. Rejects plain HTTP, embedded
// userinfo, whitespace/control/non-ASCII bytes, fragments, backslashes, invalid hosts and ports.
inline bool ParseCloudAudioHttpsEndpoint(const std::string& url, CloudAudioEndpoint& out) {
    out = CloudAudioEndpoint();
    static const char kScheme[] = "https://";
    static const std::size_t kSchemeLen = 8;
    if (url.size() <= kSchemeLen) return false;
    if (url.compare(0, kSchemeLen, kScheme) != 0) return false;
    for (std::size_t i = 0; i < url.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(url[i]);
        if (ch <= 0x20 || ch >= 0x7F) return false;
    }
    if (url.find('#') != std::string::npos) return false;
    if (url.find('\\') != std::string::npos) return false;
    const std::size_t pos = kSchemeLen;
    const std::size_t slash = url.find('/', pos);
    const std::size_t authorityEnd = slash == std::string::npos ? url.size() : slash;
    if (authorityEnd <= pos) return false;
    const std::string authority = url.substr(pos, authorityEnd - pos);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;

    std::string host;
    std::uint32_t port = 443u;
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos) {
        if (authority.find(':', colon + 1) != std::string::npos) return false;
        host = authority.substr(0, colon);
        const std::string portText = authority.substr(colon + 1);
        if (portText.empty() || portText.size() > 5) return false;
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < portText.size(); ++i) {
            const unsigned char ch = static_cast<unsigned char>(portText[i]);
            if (ch < '0' || ch > '9') return false;
            value = value * 10u + static_cast<std::uint32_t>(ch - '0');
        }
        if (value == 0 || value > 65535u) return false;
        port = value;
    } else {
        host = authority;
    }
    if (host.empty() || host.size() > 253) return false;
    if (host.front() == '.' || host.back() == '.' || host.front() == '-' || host.back() == '-')
        return false;
    for (std::size_t i = 0; i < host.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(host[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
        if (!ok) return false;
    }
    if (host.find("..") != std::string::npos) return false;

    std::string path;
    if (slash == std::string::npos) {
        path = "/";
    } else {
        path = url.substr(slash);
        if (path.empty() || path[0] != '/' || path.size() > 2048) return false;
    }
    out.host = host;
    out.port = static_cast<std::uint16_t>(port);
    out.path = path;
    out.valid = true;
    return true;
}

inline bool IsHttpsEndpoint(const std::string& url) {
    CloudAudioEndpoint endpoint;
    return ParseCloudAudioHttpsEndpoint(url, endpoint);
}

// Retry-After support (delta-seconds or RFC 7231 IMF-fixdate), bounded to 24 hours.
inline long ParseRetryAfterHeaderSeconds(const std::string& headerValue, std::int64_t nowEpochSec) {
    std::size_t begin = 0;
    std::size_t end = headerValue.size();
    while (begin < end && (headerValue[begin] == ' ' || headerValue[begin] == '\t' ||
                           headerValue[begin] == '\r' || headerValue[begin] == '\n')) ++begin;
    while (end > begin && (headerValue[end - 1] == ' ' || headerValue[end - 1] == '\t' ||
                           headerValue[end - 1] == '\r' || headerValue[end - 1] == '\n')) --end;
    if (begin >= end) return -1;
    const std::string value = headerValue.substr(begin, end - begin);
    if (value.size() > 128) return -1;

    bool allDigits = true;
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') { allDigits = false; break; }
    }
    if (allDigits) {
        if (value.size() > 9) return 86400;
        long seconds = 0;
        for (std::size_t i = 0; i < value.size(); ++i)
            seconds = seconds * 10 + static_cast<long>(value[i] - '0');
        return seconds > 86400 ? 86400 : seconds;
    }

    std::size_t p = value.find(',');
    p = (p == std::string::npos) ? 0 : p + 1;
    while (p < value.size() && value[p] == ' ') ++p;
    const auto readNumber = [&value, &p](std::size_t digits, int& out) -> bool {
        if (p + digits > value.size()) return false;
        int result = 0;
        for (std::size_t i = 0; i < digits; ++i) {
            const char ch = value[p + i];
            if (ch < '0' || ch > '9') return false;
            result = result * 10 + (ch - '0');
        }
        p += digits;
        out = result;
        return true;
    };
    int day = 0, year = 0, hour = 0, minute = 0, second = 0;
    if (!readNumber(2, day) || p >= value.size() || value[p] != ' ') return -1;
    ++p;
    if (p + 3 > value.size()) return -1;
    std::string monthText = value.substr(p, 3);
    for (std::size_t i = 0; i < monthText.size(); ++i) {
        if (monthText[i] >= 'A' && monthText[i] <= 'Z')
            monthText[i] = static_cast<char>(monthText[i] - 'A' + 'a');
    }
    static const char* const kMonths[] = {
        "jan", "feb", "mar", "apr", "may", "jun",
        "jul", "aug", "sep", "oct", "nov", "dec"
    };
    int month = 0;
    for (int i = 0; i < 12; ++i) {
        if (monthText == kMonths[i]) { month = i + 1; break; }
    }
    if (month == 0) return -1;
    p += 3;
    if (p >= value.size() || value[p] != ' ') return -1;
    ++p;
    if (!readNumber(4, year) || p >= value.size() || value[p] != ' ') return -1;
    ++p;
    if (!readNumber(2, hour) || p >= value.size() || value[p] != ':') return -1;
    ++p;
    if (!readNumber(2, minute) || p >= value.size() || value[p] != ':') return -1;
    ++p;
    if (!readNumber(2, second)) return -1;
    while (p < value.size() && value[p] == ' ') ++p;
    if (p + 3 != value.size()) return -1;
    std::string zone = value.substr(p);
    for (std::size_t i = 0; i < zone.size(); ++i) {
        if (zone[i] >= 'a' && zone[i] <= 'z')
            zone[i] = static_cast<char>(zone[i] - 'a' + 'A');
    }
    if (zone != "GMT") return -1;
    if (day < 1 || day > 31 || hour > 23 || minute > 59 || second > 60) return -1;

    int adjustedYear = year;
    const unsigned m = static_cast<unsigned>(month);
    adjustedYear -= (m <= 2u) ? 1 : 0;
    const int era = (adjustedYear >= 0 ? adjustedYear : adjustedYear - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(adjustedYear - era * 400);
    const unsigned doy = (153u * static_cast<unsigned>(static_cast<int>(m) + (m > 2u ? -3 : 9)) + 2u) / 5u +
                         static_cast<unsigned>(day) - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const std::int64_t days = static_cast<std::int64_t>(era) * 146097LL +
                              static_cast<std::int64_t>(doe) - 719468LL;
    const std::int64_t epoch = days * 86400LL + hour * 3600 + minute * 60 + second;
    const std::int64_t delay = epoch - nowEpochSec;
    if (delay <= 0) return 0;
    if (delay > 86400) return 86400;
    return static_cast<long>(delay);
}

inline bool IsRetryAfterHttpStatus(int statusCode) {
    return statusCode == 429 || statusCode == 503;
}

// Short non-sensitive transport error codes (Windows error numbers passed as unsigned long so
// this helper stays usable in core-independent unit tests on every platform).
inline std::string DescribeCloudTransportError(unsigned long errorCode) {
    switch (errorCode) {
        case 12002ul: return "transport_timeout";
        case 12004ul: return "invalid_transport_option";
        case 12005ul: return "invalid_url";
        case 12006ul: return "unrecognized_scheme";
        case 12007ul: return "dns_resolve_failed";
        case 12017ul: return "operation_cancelled";
        case 12029ul: return "connect_failed";
        case 12030ul: return "connection_error";
        case 12152ul: return "invalid_server_response";
        case 12175ul: return "tls_failure";
        default: return "transport_error";
    }
}

inline void NormalizeCloudAudioConfig(CloudAudioConfig& cfg) {
    cfg.cloudFallbackEnabled = false; // no silent paid fallback, ever
    if (!std::isfinite(cfg.dailySpendCapUsd) || cfg.dailySpendCapUsd <= 0.0)
        cfg.dailySpendCapUsd = 0.0;
    if (!std::isfinite(cfg.sttRatePerMinuteUsd) || cfg.sttRatePerMinuteUsd < 0.0)
        cfg.sttRatePerMinuteUsd = 0.0;
    if (!std::isfinite(cfg.ttsRatePer1kCharsUsd) || cfg.ttsRatePer1kCharsUsd < 0.0)
        cfg.ttsRatePer1kCharsUsd = 0.0;

    cfg.maxConcurrentPerPlayer = std::max<std::uint32_t>(1, std::min<std::uint32_t>(cfg.maxConcurrentPerPlayer, 16));
    cfg.maxRetries = std::min<std::uint32_t>(cfg.maxRetries, 2);
    if (cfg.maxUtteranceSec == 0 || cfg.maxUtteranceSec > kHardMaxUtteranceSeconds)
        cfg.maxUtteranceSec = std::min<std::uint32_t>(cfg.maxUtteranceSec ? cfg.maxUtteranceSec : kMaxUtteranceSeconds,
                                                      kHardMaxUtteranceSeconds);
    if (cfg.maxUtteranceSec == 0) cfg.maxUtteranceSec = 1;
    if (cfg.maxTtsChars == 0 || cfg.maxTtsChars > 4096) cfg.maxTtsChars = std::min<std::uint32_t>(4096, cfg.maxTtsChars ? cfg.maxTtsChars : 1000);
    if (cfg.maxTtsChars == 0) cfg.maxTtsChars = 1;

    if (cfg.maxSttAudioBytes < 1024) cfg.maxSttAudioBytes = 1024;
    if (cfg.maxSttAudioBytes > 64u * 1024u * 1024u) cfg.maxSttAudioBytes = 64u * 1024u * 1024u;
    if (cfg.maxTtsAudioBytes < 1024) cfg.maxTtsAudioBytes = 1024;
    if (cfg.maxTtsAudioBytes > 32u * 1024u * 1024u) cfg.maxTtsAudioBytes = 32u * 1024u * 1024u;

    if (cfg.requestTimeoutMs < 1000) cfg.requestTimeoutMs = 1000;
    if (cfg.requestTimeoutMs > 120000) cfg.requestTimeoutMs = 120000;
    if (cfg.retryBaseMs < 1) cfg.retryBaseMs = 1;
    if (cfg.retryBaseMs > 10000) cfg.retryBaseMs = 10000;
    if (cfg.retryMaxBackoffMs < cfg.retryBaseMs) cfg.retryMaxBackoffMs = cfg.retryBaseMs;
    if (cfg.retryMaxBackoffMs > 30000) cfg.retryMaxBackoffMs = 30000;
    if (cfg.maxRetryAfterMs > 60000) cfg.maxRetryAfterMs = 60000;

    if (cfg.workerCount == 0) cfg.workerCount = 1;
    if (cfg.workerCount > 8) cfg.workerCount = 8;
    if (cfg.queueCap == 0) cfg.queueCap = 1;
    if (cfg.queueCap > 2048) cfg.queueCap = 2048;
}

// ---------------------------------------------------------------------------
// OpenAI Audio request contract builders (pure)
// ---------------------------------------------------------------------------
inline bool IsAllowedTtsResponseFormat(const std::string& format) {
    return format == "opus" || format == "pcm" || format == "wav" || format == "mp3";
}

inline bool IsSafeModelOrVoiceToken(const std::string& token) {
    if (token.empty() || token.size() > 128) return false;
    for (std::size_t i = 0; i < token.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(token[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-' || ch == ':';
        if (!ok) return false;
    }
    return true;
}

inline bool IsSafeHeaderToken(const std::string& token) {
    if (token.empty() || token.size() > 80) return false;
    for (std::size_t i = 0; i < token.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(token[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' || ch == '-' ||
                        ch == '/' || ch == '+';
        if (!ok) return false;
    }
    return true;
}

inline std::string JsonEscapeString(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    static const char* kHex = "0123456789abcdef";
    for (std::size_t i = 0; i < in.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(in[i]);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    out += "\\u00";
                    out.push_back(kHex[(ch >> 4) & 0x0F]);
                    out.push_back(kHex[ch & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

inline bool BuildOpenAiSpeechJsonBody(const CloudAudioRequest& request,
                                      const std::string& model,
                                      const std::string& voice,
                                      const std::string& responseFormat,
                                      std::string& outBody,
                                      VoiceError& outError) {
    outBody.clear();
    if (!IsSafeModelOrVoiceToken(model)) { outError = VoiceError::ModelMissing; return false; }
    if (!IsSafeModelOrVoiceToken(voice)) { outError = VoiceError::ModelMissing; return false; }
    if (!IsAllowedTtsResponseFormat(responseFormat)) { outError = VoiceError::MalformedFrame; return false; }
    if (request.text.empty()) { outError = VoiceError::MalformedFrame; return false; }
    if (request.text.size() > 4096) { outError = VoiceError::PayloadTooLarge; return false; }

    std::ostringstream oss;
    oss << "{\"model\":\"" << JsonEscapeString(model) << "\""
        << ",\"input\":\"" << JsonEscapeString(request.text) << "\""
        << ",\"voice\":\"" << JsonEscapeString(voice) << "\""
        << ",\"response_format\":\"" << JsonEscapeString(responseFormat) << "\"}";
    outBody = oss.str();
    outError = VoiceError::Ok;
    return true;
}

inline bool BuildOpenAiTranscriptionMultipartBody(const CloudAudioRequest& request,
                                                  const std::string& model,
                                                  std::string& outBody,
                                                  std::string& outContentType,
                                                  VoiceError& outError) {
    outBody.clear();
    outContentType.clear();
    if (!IsSafeModelOrVoiceToken(model)) { outError = VoiceError::ModelMissing; return false; }
    if (request.audioBytes.empty()) { outError = VoiceError::MalformedFrame; return false; }
    if (request.audioBytes.size() > 64u * 1024u * 1024u) { outError = VoiceError::PayloadTooLarge; return false; }
    std::uint64_t validatedDurationMs = 0;
    if (!DecodeSttPcmDurationMs(request.audioBytes, validatedDurationMs,
                                IsExplicitRawPcmFormat(request.audioFormat)) ||
        validatedDurationMs == 0) {
        outError = VoiceError::MalformedFrame;
        return false;
    }

    const std::string filename = IsSafeHeaderToken(request.audioFilename) ? request.audioFilename : "audio.wav";
    const std::string contentType = IsSafeHeaderToken(request.audioContentType) ? request.audioContentType : "audio/wav";
    std::string language;
    for (std::size_t i = 0; i < request.language.size() && i < 16; ++i) {
        const unsigned char ch = static_cast<unsigned char>(request.language[i]);
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-') {
            language.push_back(static_cast<char>(ch));
        }
    }

    static const std::string kBoundary("----TwowVoiceBoundary7MA4YWxkTrZu0gW");
    std::string body;
    body.reserve(request.audioBytes.size() + 512);
    body += "--" + kBoundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"model\"\r\n\r\n";
    body += model;
    body += "\r\n";
    if (!language.empty()) {
        body += "--" + kBoundary + "\r\n";
        body += "Content-Disposition: form-data; name=\"language\"\r\n\r\n";
        body += language;
        body += "\r\n";
    }
    body += "--" + kBoundary + "\r\n";
    body += "Content-Disposition: form-data; name=\"file\"; filename=\"";
    body += filename;
    body += "\"\r\n";
    body += "Content-Type: " + contentType + "\r\n\r\n";
    body += request.audioBytes;
    body += "\r\n--" + kBoundary + "--\r\n";

    outBody.swap(body);
    outContentType = "multipart/form-data; boundary=" + kBoundary;
    outError = VoiceError::Ok;
    return true;
}

// Minimal JSON string field extractor for the STT response {"text":"..."} - no full JSON parser.
inline bool ExtractJsonStringField(const std::string& json,
                                   const std::string& field,
                                   std::string& outValue) {
    outValue.clear();
    const std::string key = "\"" + field + "\"";
    std::size_t pos = json.find(key);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + key.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string out;
    while (pos < json.size()) {
        const char ch = json[pos++];
        if (ch == '"') { outValue.swap(out); return true; }
        if (ch != '\\') {
            if (static_cast<unsigned char>(ch) < 0x20) return false;
            out.push_back(ch);
            continue;
        }
        if (pos >= json.size()) return false;
        const char esc = json[pos++];
        switch (esc) {
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            case '/': out.push_back('/'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case 'u': {
                if (pos + 4 > json.size()) return false;
                unsigned int code = 0;
                for (int i = 0; i < 4; ++i) {
                    const char h = json[pos++];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code |= static_cast<unsigned int>(h - '0');
                    else if (h >= 'a' && h <= 'f') code |= static_cast<unsigned int>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code |= static_cast<unsigned int>(h - 'A' + 10);
                    else return false;
                }
                if (code < 0x80) {
                    out.push_back(static_cast<char>(code));
                } else if (code < 0x800) {
                    out.push_back(static_cast<char>(0xC0 | (code >> 6)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                } else {
                    out.push_back(static_cast<char>(0xE0 | (code >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
                }
                break;
            }
            default: return false;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Cost estimation (conservative, explicit verified rates only)
// ---------------------------------------------------------------------------
inline bool EstimateCloudAudioCostUsd(const CloudAudioConfig& cfg,
                                      const CloudAudioRequest& request,
                                      double& outCostUsd,
                                      VoiceError& outError,
                                      std::string& outDetail) {
    outCostUsd = 0.0;
    outError = VoiceError::Ok;
    outDetail.clear();
    if (request.kind == CloudAudioJobKind::Stt) {
        if (!std::isfinite(cfg.sttRatePerMinuteUsd) || cfg.sttRatePerMinuteUsd <= 0.0) {
            outError = VoiceError::SpendCapExceeded;
            outDetail = "verified_stt_rate_missing";
            return false;
        }
        const double maxSec = static_cast<double>(std::min<std::uint32_t>(cfg.maxUtteranceSec, kHardMaxUtteranceSeconds));
        if (request.audioBytes.empty() || request.audioBytes.size() > cfg.maxSttAudioBytes) {
            outError = request.audioBytes.empty() ? VoiceError::MalformedFrame : VoiceError::PayloadTooLarge;
            outDetail = request.audioBytes.empty() ? "stt_audio_empty" : "stt_audio_too_large";
            return false;
        }
        // Never trust caller-asserted audioDurationSec/audioDurationMs: derive duration from
        // the actual decoded canonical PCM byte length (16 kHz mono s16le = 32000 bytes/s).
        std::uint64_t computedDurationMs = 0;
        if (!DecodeSttPcmDurationMs(request.audioBytes, computedDurationMs,
                                    IsExplicitRawPcmFormat(request.audioFormat)) ||
            computedDurationMs == 0) {
            outError = VoiceError::MalformedFrame;
            outDetail = "stt_audio_format_invalid";
            return false;
        }
        const double computedDurationSec = static_cast<double>(computedDurationMs) / 1000.0;
        if (computedDurationSec > maxSec) {
            outError = VoiceError::PayloadTooLarge;
            outDetail = "stt_utterance_too_long";
            return false;
        }
        outCostUsd = (computedDurationSec / 60.0) * cfg.sttRatePerMinuteUsd;
    } else {
        if (!std::isfinite(cfg.ttsRatePer1kCharsUsd) || cfg.ttsRatePer1kCharsUsd <= 0.0) {
            outError = VoiceError::SpendCapExceeded;
            outDetail = "verified_tts_rate_missing";
            return false;
        }
        const std::size_t maxChars = std::min<std::size_t>(4096u, static_cast<std::size_t>(cfg.maxTtsChars));
        if (request.text.empty()) {
            outError = VoiceError::MalformedFrame;
            outDetail = "tts_text_empty";
            return false;
        }
        if (request.text.size() > maxChars) {
            outError = VoiceError::PayloadTooLarge;
            outDetail = "tts_text_too_long";
            return false;
        }
        outCostUsd = (static_cast<double>(request.text.size()) / 1000.0) * cfg.ttsRatePer1kCharsUsd;
    }
    if (!std::isfinite(outCostUsd) || outCostUsd <= 0.0) {
        outCostUsd = 0.0;
        outError = VoiceError::SpendCapExceeded;
        outDetail = "cost_estimate_invalid";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// HTTP transport/provider seams
// ---------------------------------------------------------------------------
struct CloudAudioHttpRequest {
    std::string method;
    std::string url;
    std::map<std::string, std::string> headers;
    std::string contentType;
    std::string body;
    std::uint32_t timeoutMs = 30000;
    std::size_t maxResponseBytes = 0;
};

struct CloudAudioHttpResponse {
    bool transportOk = false;
    int statusCode = 0;
    std::string contentType;
    std::string body;
    long retryAfterSeconds = -1;
    std::string error; // short non-sensitive code; never log response bodies or auth headers
};

class ICloudAudioHttpTransport {
public:
    virtual ~ICloudAudioHttpTransport() {}
    virtual bool Send(const CloudAudioHttpRequest& request, CloudAudioHttpResponse& response) = 0;
};

// Fail-closed default for platforms without an approved transport implementation.
class DisabledCloudAudioTransport final : public ICloudAudioHttpTransport {
public:
    bool Send(const CloudAudioHttpRequest&, CloudAudioHttpResponse& response) override {
        response.transportOk = false;
        response.error = "transport_not_configured";
        return false;
    }
};

#ifdef _WIN32
// Windows HTTPS transport backed by WinHTTP (strict https:// + WINHTTP_FLAG_SECURE, system CA
// validation, redirects/cookies disabled, bounded connect/request timeouts, bounded response
// bytes, Retry-After parsing for 429/503, and non-sensitive error codes that never contain the
// API key). Implemented in CloudAudioAdapter.cpp; the build links `winhttp`.
class WinHttpCloudAudioTransport final : public ICloudAudioHttpTransport {
public:
    WinHttpCloudAudioTransport();
    ~WinHttpCloudAudioTransport() override;
    bool Send(const CloudAudioHttpRequest& request, CloudAudioHttpResponse& response) override;

    // Pure boundary helpers exposed for unit tests (no network calls).
    static bool ParseEndpoint(const std::string& url, CloudAudioEndpoint& out) {
        return ParseCloudAudioHttpsEndpoint(url, out);
    }
    static long ParseRetryAfterSeconds(const std::string& headerValue, std::int64_t nowEpochSec) {
        return ParseRetryAfterHeaderSeconds(headerValue, nowEpochSec);
    }
    static std::string DescribeError(unsigned long errorCode) {
        return DescribeCloudTransportError(errorCode);
    }
};
#else
// POSIX HTTPS transport backed by OpenSSL TLS (strict https://, TLS 1.2+, hostname/CA
// verification via SSL_CTX_set_default_verify_paths + SSL_set1_host, redirects/cookies disabled,
// bounded timeouts/response bytes). Implemented in CloudAudioAdapter.cpp; links OpenSSL.
class OpenSslCloudAudioTransport final : public ICloudAudioHttpTransport {
public:
    OpenSslCloudAudioTransport();
    ~OpenSslCloudAudioTransport() override;
    bool Send(const CloudAudioHttpRequest& request, CloudAudioHttpResponse& response) override;
};
#endif

class ICloudAudioProvider {
public:
    virtual ~ICloudAudioProvider() {}
    virtual CloudAudioResult Execute(const CloudAudioRequest& request,
                                     const std::string& resolvedApiKey,
                                     const CloudAudioConfig& config,
                                     std::uint32_t attemptIndex) = 0;
};

class OpenAiAudioProvider final : public ICloudAudioProvider {
public:
    explicit OpenAiAudioProvider(std::shared_ptr<ICloudAudioHttpTransport> transport)
        : m_transport(transport) {}

    CloudAudioResult Execute(const CloudAudioRequest& request,
                             const std::string& resolvedApiKey,
                             const CloudAudioConfig& config,
                             std::uint32_t /*attemptIndex*/) override {
        CloudAudioResult result;
        result.requestId = request.requestId;
        result.requesterGuid = request.requesterGuid;

        // Defense-in-depth fail-closed policy/consent recheck before any transport call (Hybrid,
        // disabled cap/fallback, invalid preset, missing/mismatched consent).
        VoiceError policyError = VoiceError::Ok;
        std::string policyDetail;
        if (CloudAudioConfigFailClosedReason(config, policyError, policyDetail)) {
            result.error = policyError;
            result.detail = policyDetail;
            return result;
        }
        if (config.cloudAudioOptInRequired) {
            if (!request.accountOptIn) {
                result.error = VoiceError::ConsentRequired;
                result.detail = "cloud_audio_opt_in_required";
                return result;
            }
            if (config.disclosureVersion.empty() ||
                request.optInDisclosureVersion != config.disclosureVersion) {
                result.error = VoiceError::ConsentRequired;
                result.detail = "disclosure_version_mismatch";
                return result;
            }
        }

        if (!m_transport) {
            result.error = VoiceError::ProviderUnavailable;
            result.detail = "transport_missing";
            return result;
        }
        if (resolvedApiKey.empty()) {
            result.error = VoiceError::DisallowedByServerPolicy;
            result.detail = "audio_api_key_missing";
            return result;
        }
        if (!IsValidEnvApiKeyValue(resolvedApiKey)) {
            // Never echo the invalid key material in result/detail/logs.
            result.error = VoiceError::DisallowedByServerPolicy;
            result.detail = "audio_api_key_invalid";
            return result;
        }

        CloudAudioHttpRequest http;
        http.method = "POST";
        http.timeoutMs = config.requestTimeoutMs;

        if (request.kind == CloudAudioJobKind::Stt) {
            if (!IsHttpsEndpoint(config.sttEndpoint)) {
                result.error = VoiceError::DisallowedByServerPolicy;
                result.detail = "https_endpoint_required";
                return result;
            }
            VoiceError buildErr = VoiceError::Ok;
            if (!BuildOpenAiTranscriptionMultipartBody(request, config.sttModel, http.body,
                                                       http.contentType, buildErr)) {
                result.error = buildErr;
                result.detail = "stt_request_contract_rejected";
                return result;
            }
            http.url = config.sttEndpoint;
            http.headers["Accept"] = "application/json";
            http.maxResponseBytes = 65536;
        } else {
            if (!IsHttpsEndpoint(config.ttsEndpoint)) {
                result.error = VoiceError::DisallowedByServerPolicy;
                result.detail = "https_endpoint_required";
                return result;
            }
            const std::string voice = !request.voice.empty() ? request.voice : config.ttsVoice;
            const std::string format = !request.responseFormat.empty()
                ? request.responseFormat : config.ttsResponseFormat;
            VoiceError buildErr = VoiceError::Ok;
            if (!BuildOpenAiSpeechJsonBody(request, config.ttsModel, voice, format, http.body, buildErr)) {
                result.error = buildErr;
                result.detail = "tts_request_contract_rejected";
                return result;
            }
            http.url = config.ttsEndpoint;
            http.contentType = "application/json";
            http.headers["Accept"] = "audio/*";
            http.maxResponseBytes = config.maxTtsAudioBytes;
        }
        http.headers["Authorization"] = "Bearer " + resolvedApiKey;

        CloudAudioHttpResponse response;
        const bool sent = m_transport->Send(http, response);
        result.httpStatus = response.statusCode;
        result.retryAfterSeconds = response.retryAfterSeconds;

        if (!sent || !response.transportOk) {
            result.error = VoiceError::ProviderUnavailable;
            result.detail = SanitizeCloudErrorDetail(
                response.error.empty() ? std::string("transport_error") : response.error,
                resolvedApiKey);
            return result;
        }

        if (response.statusCode == 200) {
            if (request.kind == CloudAudioJobKind::Stt) {
                if (response.body.size() > 65536) {
                    result.error = VoiceError::PayloadTooLarge;
                    result.detail = "stt_response_too_large";
                    return result;
                }
                std::string text;
                if (!ExtractJsonStringField(response.body, "text", text)) {
                    result.error = VoiceError::MalformedFrame;
                    result.detail = "stt_response_malformed";
                    return result;
                }
                result.ok = true;
                result.error = VoiceError::Ok;
                result.detail = "ok";
                result.text.swap(text);
                result.contentType = "application/json";
                return result;
            }
            if (response.body.empty()) {
                result.error = VoiceError::MalformedFrame;
                result.detail = "tts_audio_empty";
                return result;
            }
            if (response.body.size() > config.maxTtsAudioBytes) {
                result.error = VoiceError::PayloadTooLarge;
                result.detail = "tts_audio_too_large";
                return result;
            }
            result.ok = true;
            result.error = VoiceError::Ok;
            result.detail = "ok";
            result.audio = response.body;
            result.contentType = response.contentType.empty() ? "application/octet-stream" : response.contentType;
            return result;
        }

        switch (response.statusCode) {
            case 429:
                result.error = VoiceError::RateLimited;
                result.detail = "provider_rate_limited";
                break;
            case 401:
            case 403:
                result.error = VoiceError::UnauthorizedSession;
                result.detail = "provider_auth_failed";
                break;
            case 404:
            case 410:
                result.error = VoiceError::ModelMissing;
                result.detail = "model_or_endpoint_not_found";
                break;
            case 413:
                result.error = VoiceError::PayloadTooLarge;
                result.detail = "provider_payload_too_large";
                break;
            case 400:
            case 409:
            case 422:
                result.error = VoiceError::MalformedFrame;
                result.detail = "provider_rejected_request";
                break;
            default:
                if (response.statusCode >= 500 && response.statusCode <= 599) {
                    result.error = VoiceError::ProviderUnavailable;
                    result.detail = "provider_http_5xx";
                } else {
                    result.error = VoiceError::ProviderUnavailable;
                    result.detail = "provider_http_error";
                }
                break;
        }
        return result;
    }

private:
    std::shared_ptr<ICloudAudioHttpTransport> m_transport;
};

// Module default wiring: OpenAI request contract + fail-closed disabled transport. A real HTTPS
// transport must be injected only after explicit approval of the cloud transport phase.
std::shared_ptr<ICloudAudioProvider> CreateDefaultCloudAudioProvider();

// Deterministic mock provider for unit/negative tests; no network, no paid calls.
class MockCloudAudioProvider final : public ICloudAudioProvider {
public:
    struct State {
        mutable std::mutex mutex;
        int calls = 0;
        int failuresRemaining = 0;
        VoiceError failureError = VoiceError::ProviderUnavailable;
        long retryAfterSeconds = -1;
        std::uint32_t delayMs = 0;
        std::string transcript = "mock transcript";
        std::string audio = "MOCK_OPUS_AUDIO";
        std::string contentType = "audio/opus";
        double actualCostUsd = -1.0;
        bool lastApiKeyNonEmpty = false;
        std::vector<std::uint64_t> requestIds;
        std::vector<CloudAudioJobKind> kinds;
    };

    MockCloudAudioProvider() : m_state(std::make_shared<State>()) {}

    std::shared_ptr<State> MutableState() const { return m_state; }

    void SetDelayMs(std::uint32_t delayMs) {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->delayMs = delayMs;
    }

    void SetFailuresBeforeSuccess(int failures,
                                  VoiceError error = VoiceError::ProviderUnavailable,
                                  long retryAfterSeconds = -1) {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->failuresRemaining = failures;
        m_state->failureError = error;
        m_state->retryAfterSeconds = retryAfterSeconds;
    }

    void SetSuccessPayload(const std::string& transcript, const std::string& audio) {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        m_state->transcript = transcript;
        m_state->audio = audio;
    }

    int CallCount() const {
        std::lock_guard<std::mutex> lock(m_state->mutex);
        return m_state->calls;
    }

    CloudAudioResult Execute(const CloudAudioRequest& request,
                             const std::string& resolvedApiKey,
                             const CloudAudioConfig& /*config*/,
                             std::uint32_t /*attemptIndex*/) override {
        std::uint32_t delayMs = 0;
        bool lastKey = false;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            ++m_state->calls;
            lastKey = !resolvedApiKey.empty();
            m_state->lastApiKeyNonEmpty = lastKey;
            m_state->requestIds.push_back(request.requestId);
            m_state->kinds.push_back(request.kind);
            delayMs = m_state->delayMs;
        }
        if (delayMs > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        }

        CloudAudioResult result;
        result.requestId = request.requestId;
        result.requesterGuid = request.requesterGuid;
        {
            std::lock_guard<std::mutex> lock(m_state->mutex);
            if (m_state->failuresRemaining > 0) {
                --m_state->failuresRemaining;
                result.ok = false;
                result.error = m_state->failureError;
                result.detail = "mock_failure";
                result.retryAfterSeconds = m_state->retryAfterSeconds;
                return result;
            }
            result.ok = true;
            result.error = VoiceError::Ok;
            result.detail = "ok";
            result.httpStatus = 200;
            result.chargedUsd = m_state->actualCostUsd;
            if (request.kind == CloudAudioJobKind::Stt) {
                result.text = m_state->transcript;
                result.contentType = "application/json";
            } else {
                result.audio = m_state->audio;
                result.contentType = m_state->contentType;
            }
        }
        return result;
    }

private:
    std::shared_ptr<State> m_state;
};

// ---------------------------------------------------------------------------
// CloudAudioAdapter: dedicated async worker pool
// ---------------------------------------------------------------------------
class CloudAudioAdapter {
public:
    typedef std::function<std::uint64_t()> ClockFn;

    explicit CloudAudioAdapter(const CloudAudioConfig& config = CloudAudioConfig(),
                               std::shared_ptr<ICloudAudioProvider> provider = std::shared_ptr<ICloudAudioProvider>(),
                               ClockFn clock = ClockFn())
        : m_config(config), m_provider(provider), m_clock(clock), m_stop(false) {
        NormalizeCloudAudioConfig(m_config);
    }

    ~CloudAudioAdapter() {
        Stop();
    }

    CloudAudioAdapter(const CloudAudioAdapter&) = delete;
    CloudAudioAdapter& operator=(const CloudAudioAdapter&) = delete;

    void Configure(const CloudAudioConfig& config) {
        CloudAudioConfig normalized = config;
        NormalizeCloudAudioConfig(normalized);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = normalized;
        // Fail closed immediately: if the reloaded policy disables cloud audio (Hybrid/Custom
        // disabled/preset invalid/fallback or non-positive/non-finite spend cap), cancel every
        // already-queued job and emit deterministic completed results instead of letting workers
        // call a provider under the old policy.
        VoiceError cancelError = VoiceError::Ok;
        std::string cancelDetail;
        if (CloudAudioConfigFailClosedReason(m_config, cancelError, cancelDetail)) {
            std::deque<Job> cancelled;
            cancelled.swap(m_queue);
            for (std::deque<Job>::const_iterator it = cancelled.begin(); it != cancelled.end(); ++it) {
                ReleaseQueuedJobAccountingLocked(*it);
                CloudAudioResult cancelledResult;
                cancelledResult.requestId = it->request.requestId;
                cancelledResult.requesterGuid = it->request.requesterGuid;
                cancelledResult.ok = false;
                cancelledResult.error = cancelError;
                cancelledResult.detail = cancelDetail;
                cancelledResult.attempts = 0;
                cancelledResult.chargedUsd = 0.0;
                PushCompletedResultLocked(cancelledResult);
            }
        }
    }

    // Live server-side per-account consent cache. When present, ExecuteWithRetries re-checks it
    // before attempt 0 and before every retry and overrides stale job request metadata.
    void SetAccountConsent(std::uint32_t accountId, bool optedIn, const std::string& disclosureVersion) {
        if (accountId == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        AccountConsentEntry entry;
        entry.cloudAudioOptIn = optedIn;
        entry.disclosureVersion = optedIn ? disclosureVersion : std::string();
        if (entry.disclosureVersion.size() > 32) entry.disclosureVersion.resize(32);
        m_accountConsent[accountId] = entry;
    }

    void ClearAccountConsent(std::uint32_t accountId) {
        if (accountId == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_accountConsent.erase(accountId);
    }

    CloudAudioConfig ConfigSnapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_config;
    }

    void SetProvider(std::shared_ptr<ICloudAudioProvider> provider) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_provider = provider;
    }

    void Start() {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_started) return;
        m_stop.store(false);
        m_started = true;
        const std::uint32_t workerCount = m_config.workerCount;
        try {
            for (std::uint32_t i = 0; i < workerCount; ++i) {
                m_workers.push_back(std::thread(&CloudAudioAdapter::WorkerLoop, this));
            }
        } catch (...) {
            // Keep any already-spawned workers joinable; they observe m_stop and exit, and the
            // destructor/Stop() joins them. Do not join while holding m_mutex.
            m_stop.store(true);
            m_workCv.notify_all();
            m_stopCv.notify_all();
            m_started = false;
            throw;
        }
    }

    // Shutdown only (never called from world-thread reload). Workers wake immediately from CV wait;
    // an in-flight transport Send is bounded by requestTimeoutMs in the injected transport.
    void Stop() {
        m_stop.store(true);
        m_workCv.notify_all();
        m_stopCv.notify_all();
        std::vector<std::thread> workers;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_started = false;
            workers.swap(m_workers);
            // Queued jobs are cancelled; release reservations/concurrency counts even when the
            // adapter was never started (pre-Start Submit followed by Stop).
            ReleaseQueuedJobsLocked();
        }
        for (std::vector<std::thread>::iterator it = workers.begin(); it != workers.end(); ++it) {
            if (it->joinable()) it->join();
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            // Any job still in the completed ring belongs to a cancelled/stopped generation.
            m_completed.clear();
        }
    }

    // Cancel only queued jobs for one requester (logout/map change). In-flight work observes
    // Stop() for cancellation; this releases queued reservations immediately.
    std::size_t CancelQueuedForRequester(std::uint64_t requesterGuid) {
        if (requesterGuid == 0) return 0;
        std::lock_guard<std::mutex> lock(m_mutex);
        // Advance the requester generation so any already-popped/in-flight job for this
        // requester fails closed before its next attempt/retry.
        ++m_requesterGeneration[requesterGuid];
        std::deque<Job> kept;
        std::size_t removed = 0;
        for (std::deque<Job>::const_iterator it = m_queue.begin(); it != m_queue.end(); ++it) {
            if (it->request.requesterGuid == requesterGuid) {
                ReleaseQueuedJobAccountingLocked(*it);
                ++removed;
            } else {
                kept.push_back(*it);
            }
        }
        m_queue.swap(kept);
        return removed;
    }

    bool IsRunning() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_started;
    }

    // Any thread (typically world thread). Non-blocking: validates policy/consent/concurrency/cap,
    // reserves estimated cost, enqueues on the dedicated worker pool, returns immediately.
    VoiceError Submit(const CloudAudioRequest& request, std::string* outDetail = nullptr) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::uint64_t nowMs = CurrentMs();
        UpdateSpendDayLocked(nowMs);

        const auto fail = [&](VoiceError error, const char* detail) -> VoiceError {
            ++m_rejected;
            if (outDetail) *outDetail = detail ? detail : "rejected";
            return error;
        };

        if (request.requesterGuid == 0)
            return fail(VoiceError::UnauthorizedSession, "requester_guid_missing");
        if (request.kind != CloudAudioJobKind::Stt && request.kind != CloudAudioJobKind::Tts)
            return fail(VoiceError::MalformedFrame, "audio_job_kind_invalid");

        // Server preset policy: Hybrid = local audio only; Cloud = cloud allowed by policy;
        // Custom = cloud only when explicitly enabled server-side. No silent paid fallback.
        if (m_config.preset == VoicePreset::Hybrid)
            return fail(VoiceError::DisallowedByServerPolicy, "hybrid_local_audio_only");
        if (m_config.preset == VoicePreset::Custom && !m_config.customCloudAudioEnabled)
            return fail(VoiceError::DisallowedByServerPolicy, "custom_cloud_audio_disabled");
        if (m_config.preset != VoicePreset::Cloud && m_config.preset != VoicePreset::Custom)
            return fail(VoiceError::DisallowedByServerPolicy, "preset_invalid");
        if (m_config.cloudFallbackEnabled)
            return fail(VoiceError::DisallowedByServerPolicy, "cloud_fallback_forbidden");

        // Fail closed on budget first (0.0 / negative / NaN / missing => no cloud spend).
        if (!std::isfinite(m_config.dailySpendCapUsd) || m_config.dailySpendCapUsd <= 0.0)
            return fail(VoiceError::SpendCapExceeded, "daily_spend_cap_disabled");

        // Env-only key plus HTTPS endpoints (checked before any provider call is queued).
        if (!IsEnvOnlyKeySpec(m_config.audioApiKeySpec))
            return fail(VoiceError::DisallowedByServerPolicy, "api_key_must_use_env");
        if (request.kind == CloudAudioJobKind::Stt) {
            if (!IsHttpsEndpoint(m_config.sttEndpoint))
                return fail(VoiceError::DisallowedByServerPolicy, "stt_https_required");
        } else {
            if (!IsHttpsEndpoint(m_config.ttsEndpoint))
                return fail(VoiceError::DisallowedByServerPolicy, "tts_https_required");
        }

        // Consent disclosure version check (per account state is supplied by the server).
        if (m_config.cloudAudioOptInRequired) {
            if (!request.accountOptIn)
                return fail(VoiceError::ConsentRequired, "cloud_audio_opt_in_required");
            if (m_config.disclosureVersion.empty() ||
                request.optInDisclosureVersion != m_config.disclosureVersion)
                return fail(VoiceError::ConsentRequired, "disclosure_version_mismatch");
        }

        // Per-player concurrency cap + daily cap via shared policy helper.
        EffectiveVoicePolicy policy;
        policy.preset = m_config.preset;
        policy.stt = SttProvider::ServerOpenAiStt;
        policy.tts = TtsProvider::ServerOpenAiTts;
        policy.cloudFallbackEnabled = false;
        policy.accountCloudAudioOptIn = request.accountOptIn;
        policy.cloudLimits.cloudAudioOptInRequired = m_config.cloudAudioOptInRequired;
        policy.cloudLimits.cloudFallbackEnabled = false;
        policy.cloudLimits.dailySpendCapUsd = m_config.dailySpendCapUsd;
        policy.cloudLimits.maxConcurrentPerPlayer = m_config.maxConcurrentPerPlayer;
        policy.cloudLimits.maxRetries = m_config.maxRetries;
        policy.cloudLimits.maxUtteranceSec = m_config.maxUtteranceSec;

        std::uint32_t inFlight = 0;
        std::map<std::uint64_t, std::uint32_t>::const_iterator fit =
            m_inFlightByRequester.find(request.requesterGuid);
        if (fit != m_inFlightByRequester.end()) inFlight = fit->second;

        const VoiceError gate = CheckCloudAudioAllowed(policy, m_spentUsd, inFlight);
        if (gate == VoiceError::SpendCapExceeded)
            return fail(gate, "daily_spend_cap_exceeded");
        if (gate == VoiceError::ConsentRequired)
            return fail(gate, "cloud_audio_opt_in_required");
        if (gate == VoiceError::RateLimited)
            return fail(gate, "per_player_concurrency_cap");
        if (gate != VoiceError::Ok)
            return fail(gate, "policy_rejected");

        // Kind-specific contract validation.
        const std::string model = request.kind == CloudAudioJobKind::Stt
            ? m_config.sttModel : m_config.ttsModel;
        if (!IsSafeModelOrVoiceToken(model))
            return fail(VoiceError::ModelMissing, "verified_model_not_configured");

        if (request.kind == CloudAudioJobKind::Tts) {
            const std::string voice = !request.voice.empty() ? request.voice : m_config.ttsVoice;
            if (!IsSafeModelOrVoiceToken(voice))
                return fail(VoiceError::ModelMissing, "tts_voice_not_configured");
            const std::string format = !request.responseFormat.empty()
                ? request.responseFormat : m_config.ttsResponseFormat;
            if (!IsAllowedTtsResponseFormat(format))
                return fail(VoiceError::MalformedFrame, "tts_response_format_invalid");
        }

        if (!m_provider)
            return fail(VoiceError::ProviderUnavailable, "provider_not_configured");

        double estimateUsd = 0.0;
        VoiceError estimateErr = VoiceError::Ok;
        std::string estimateDetail;
        if (!EstimateCloudAudioCostUsd(m_config, request, estimateUsd, estimateErr, estimateDetail))
            return fail(estimateErr, estimateDetail.c_str());
        if (m_spentUsd + estimateUsd > m_config.dailySpendCapUsd)
            return fail(VoiceError::SpendCapExceeded, "daily_spend_cap_would_be_exceeded");

        if (m_active >= m_config.queueCap)
            return fail(VoiceError::QueueFull, "queue_full");

        Job job;
        job.request = request;
        if (job.request.requestId == 0)
            job.request.requestId = ++m_nextRequestId;
        job.estimatedCostUsd = estimateUsd;
        job.requesterGeneration = m_requesterGeneration[job.request.requesterGuid];
        job.reservations.push_back(SpendReservation(m_spendDayIndex, estimateUsd));

        m_spentUsd += estimateUsd;
        ++m_active;
        ++m_inFlightByRequester[job.request.requesterGuid];
        ++m_accepted;
        m_queue.push_back(job);
        m_workCv.notify_one();
        if (outDetail) *outDetail = "queued";
        return VoiceError::Ok;
    }

    // World thread (or any consumer): swaps completed results under lock, invokes callback with no
    // lock held. Never call while holding module/engine/router mutexes.
    std::size_t DrainCompleted(const std::function<void(const CloudAudioResult&)>& callback) {
        std::deque<CloudAudioResult> batch;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            batch.swap(m_completed);
        }
        std::size_t count = 0;
        for (std::deque<CloudAudioResult>::const_iterator it = batch.begin(); it != batch.end(); ++it) {
            callback(*it);
            ++count;
        }
        return count;
    }

    double DailySpendUsd() {
        std::lock_guard<std::mutex> lock(m_mutex);
        UpdateSpendDayLocked(CurrentMs());
        return m_spentUsd;
    }

    std::uint32_t InFlightForRequester(std::uint64_t requesterGuid) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::map<std::uint64_t, std::uint32_t>::const_iterator it =
            m_inFlightByRequester.find(requesterGuid);
        return it == m_inFlightByRequester.end() ? 0 : it->second;
    }

    std::uint64_t AcceptedCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_accepted;
    }

    std::uint64_t RejectedCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_rejected;
    }

    std::uint64_t DroppedCompletionsCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_droppedCompletions;
    }

private:
    struct SpendReservation {
        std::uint64_t dayIndex;
        double amountUsd;
        SpendReservation(std::uint64_t day, double amount) : dayIndex(day), amountUsd(amount) {}
    };

    struct Job {
        CloudAudioRequest request;
        double estimatedCostUsd = 0.0;
        std::uint64_t requesterGeneration = 0;
        // Conservative per-attempt reservations tagged with the UTC day they were made on so
        // cross-midnight completions reconcile cleanly without undercounting (M-03).
        std::vector<SpendReservation> reservations;
    };

    struct AccountConsentEntry {
        bool cloudAudioOptIn = false;
        std::string disclosureVersion;
    };

    void PushCompletedResultLocked(const CloudAudioResult& result) {
        const std::size_t completionCap = std::max<std::size_t>(64u, m_config.queueCap);
        while (m_completed.size() >= completionCap) {
            m_completed.pop_front();
            ++m_droppedCompletions;
        }
        m_completed.push_back(result);
    }

    static std::uint64_t DefaultNowMs() {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
    }

    std::uint64_t CurrentMs() const {
        if (m_clock) {
            const std::uint64_t value = m_clock();
            return value ? value : DefaultNowMs();
        }
        return DefaultNowMs();
    }

    void UpdateSpendDayLocked(std::uint64_t nowMs) {
        const std::uint64_t day = nowMs / 86400000ULL;
        if (day != m_spendDayIndex) {
            m_spendDayIndex = day;
            m_spentUsd = 0.0;
        }
    }

    std::uint32_t ComputeBackoffMs(const CloudAudioConfig& config,
                                   std::uint32_t attemptIndex,
                                   long retryAfterSeconds) const {
        if (retryAfterSeconds > 0) {
            const std::uint64_t requestedMs = static_cast<std::uint64_t>(retryAfterSeconds) * 1000ULL;
            const std::uint64_t capped = std::min<std::uint64_t>(requestedMs, config.maxRetryAfterMs);
            return static_cast<std::uint32_t>(std::max<std::uint64_t>(capped, 1ULL));
        }
        const std::uint64_t shift = std::min<std::uint32_t>(attemptIndex, 4);
        std::uint64_t backoff = static_cast<std::uint64_t>(config.retryBaseMs) << shift;
        if (backoff > config.retryMaxBackoffMs) backoff = config.retryMaxBackoffMs;
        if (backoff < 1) backoff = 1;
        return static_cast<std::uint32_t>(backoff);
    }

    void WaitForStopOrTimeout(std::uint32_t delayMs) {
        if (delayMs == 0 || m_stop.load()) return;
        std::unique_lock<std::mutex> lock(m_stopMutex);
        m_stopCv.wait_for(lock, std::chrono::milliseconds(delayMs), [this]() {
            return m_stop.load();
        });
    }

    void ReleaseQueuedJobAccountingLocked(const Job& job) {
        if (m_active > 0) --m_active;
        for (std::size_t i = 0; i < job.reservations.size(); ++i) {
            if (job.reservations[i].dayIndex == m_spendDayIndex)
                m_spentUsd -= job.reservations[i].amountUsd;
        }
        if (!std::isfinite(m_spentUsd) || m_spentUsd < 0.0) m_spentUsd = 0.0;
        std::map<std::uint64_t, std::uint32_t>::iterator fit =
            m_inFlightByRequester.find(job.request.requesterGuid);
        if (fit != m_inFlightByRequester.end()) {
            if (fit->second > 0) --fit->second;
            if (fit->second == 0) m_inFlightByRequester.erase(fit);
        }
    }

    void ReleaseQueuedJobsLocked() {
        for (std::deque<Job>::const_iterator it = m_queue.begin(); it != m_queue.end(); ++it) {
            ReleaseQueuedJobAccountingLocked(*it);
        }
        m_queue.clear();
    }

    CloudAudioResult ExecuteWithRetries(Job& job) {
        CloudAudioResult result;
        result.requestId = job.request.requestId;
        result.requesterGuid = job.request.requesterGuid;
        result.ok = false;
        result.error = VoiceError::ProviderUnavailable;
        result.detail = "not_executed";

        std::uint32_t providerCalls = 0;

        for (std::uint32_t attempt = 0; ; ++attempt) {
            if (m_stop.load()) {
                result.error = VoiceError::ProviderUnavailable;
                result.detail = "shutdown";
                break;
            }

            CloudAudioConfig config;
            std::shared_ptr<ICloudAudioProvider> provider;
            bool failedPolicy = false;
            VoiceError policyError = VoiceError::Ok;
            std::string policyDetail;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                const std::uint64_t nowMs = CurrentMs();
                UpdateSpendDayLocked(nowMs);
                // Re-snapshot current config on every attempt so policy reloads take effect on
                // attempt 0 and on retries (no stale snapshot bypass).
                config = m_config;
                provider = m_provider;

                const std::uint32_t maxAttempts = 1u + std::min<std::uint32_t>(config.maxRetries, 2u);
                if (attempt >= maxAttempts) {
                    result.detail = "attempts_exhausted";
                    break;
                }

                std::map<std::uint64_t, std::uint64_t>::const_iterator git =
                    m_requesterGeneration.find(job.request.requesterGuid);
                const std::uint64_t currentGeneration = git == m_requesterGeneration.end() ? 0 : git->second;
                if (job.requesterGeneration != currentGeneration) {
                    failedPolicy = true;
                    policyError = VoiceError::DisallowedByServerPolicy;
                    policyDetail = "requester_session_terminated";
                } else if (CloudAudioConfigFailClosedReason(config, policyError, policyDetail)) {
                    failedPolicy = true;
                } else if (attempt > 0 &&
                           m_spentUsd + job.estimatedCostUsd > config.dailySpendCapUsd) {
                    failedPolicy = true;
                    policyError = VoiceError::SpendCapExceeded;
                    policyDetail = "daily_spend_cap_exceeded_on_retry";
                } else if (attempt == 0 && m_spentUsd > config.dailySpendCapUsd + 1e-12) {
                    // Base reservation is already included in m_spentUsd for attempt 0.
                    failedPolicy = true;
                    policyError = VoiceError::SpendCapExceeded;
                    policyDetail = "daily_spend_cap_exceeded";
                }

                if (!failedPolicy && config.cloudAudioOptInRequired) {
                    bool consentFound = false;
                    bool effectiveOptIn = job.request.accountOptIn;
                    std::string effectiveVersion = job.request.optInDisclosureVersion;
                    std::map<std::uint32_t, AccountConsentEntry>::const_iterator cit =
                        m_accountConsent.find(job.request.accountId);
                    if (cit != m_accountConsent.end()) {
                        consentFound = true;
                        effectiveOptIn = cit->second.cloudAudioOptIn;
                        effectiveVersion = cit->second.disclosureVersion;
                    }
                    if (!effectiveOptIn) {
                        failedPolicy = true;
                        policyError = VoiceError::ConsentRequired;
                        policyDetail = consentFound ? "cloud_audio_opt_in_revoked"
                                                    : "cloud_audio_opt_in_required";
                    } else if (config.disclosureVersion.empty() ||
                               effectiveVersion != config.disclosureVersion) {
                        failedPolicy = true;
                        policyError = VoiceError::ConsentRequired;
                        policyDetail = "disclosure_version_mismatch";
                    }
                }

                if (failedPolicy) {
                    // Do not reserve a retry attempt that policy denied.
                } else if (attempt > 0) {
                    m_spentUsd += job.estimatedCostUsd;
                    job.reservations.push_back(SpendReservation(m_spendDayIndex, job.estimatedCostUsd));
                }
            }
            if (failedPolicy) {
                result.ok = false;
                result.error = policyError;
                result.detail = policyDetail;
                break;
            }

            const std::string apiKey = ResolveEnvOnlyApiKey(config.audioApiKeySpec);
            if (apiKey.empty()) {
                result.error = VoiceError::DisallowedByServerPolicy;
                result.detail = "audio_api_key_missing";
                break;
            }
            if (!IsValidEnvApiKeyValue(apiKey)) {
                result.error = VoiceError::DisallowedByServerPolicy;
                result.detail = "audio_api_key_invalid";
                break;
            }

            if (!provider) {
                result.error = VoiceError::ProviderUnavailable;
                result.detail = "provider_not_configured";
                break;
            }

            const std::uint32_t maxAttempts = 1u + std::min<std::uint32_t>(config.maxRetries, 2u);
            ++providerCalls;
            CloudAudioResult attemptResult;
            try {
                attemptResult = provider->Execute(job.request, apiKey, config, attempt);
            } catch (...) {
                // Provider exceptions must never terminate the worker process or strand queued jobs.
                result.ok = false;
                result.error = VoiceError::ProviderUnavailable;
                result.detail = "provider_exception";
                result.requestId = job.request.requestId;
                result.requesterGuid = job.request.requesterGuid;
                result.attempts = providerCalls;
                break;
            }
            attemptResult.requestId = job.request.requestId;
            attemptResult.requesterGuid = job.request.requesterGuid;
            attemptResult.attempts = providerCalls;
            result = attemptResult;

            if (result.ok) {
                bool lateRevoked = m_stop.load();
                VoiceError lateError = VoiceError::DisallowedByServerPolicy;
                std::string lateDetail = "adapter_stopped";
                if (!lateRevoked) {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    std::map<std::uint64_t, std::uint64_t>::const_iterator git =
                        m_requesterGeneration.find(job.request.requesterGuid);
                    const std::uint64_t currentGeneration =
                        git == m_requesterGeneration.end() ? 0 : git->second;
                    if (job.requesterGeneration != currentGeneration) {
                        lateRevoked = true;
                        lateError = VoiceError::DisallowedByServerPolicy;
                        lateDetail = "requester_session_terminated";
                    } else if (m_config.cloudAudioOptInRequired) {
                        std::map<std::uint32_t, AccountConsentEntry>::const_iterator cit =
                            m_accountConsent.find(job.request.accountId);
                        if (cit != m_accountConsent.end() && !cit->second.cloudAudioOptIn) {
                            lateRevoked = true;
                            lateError = VoiceError::ConsentRequired;
                            lateDetail = "cloud_audio_opt_in_revoked";
                        }
                    }
                }
                if (lateRevoked) {
                    result.ok = false;
                    result.audio.clear();
                    result.text.clear();
                    result.contentType.clear();
                    result.error = lateError;
                    result.detail = lateDetail;
                } else {
                    result.error = VoiceError::Ok;
                }
                break;
            }

            const bool retryable = result.error == VoiceError::ProviderUnavailable ||
                                   result.error == VoiceError::RateLimited ||
                                   result.error == VoiceError::QueueFull;
            if (!retryable || attempt + 1 >= maxAttempts)
                break;

            const std::uint32_t backoff = ComputeBackoffMs(config, attempt, result.retryAfterSeconds);
            WaitForStopOrTimeout(backoff);
        }

        // Reconcile conservative per-attempt reservations against provider calls / actual cost.
        // Day-tagged reservations prevent a UTC midnight rollover from wiping new-day charges:
        // reservations from a past UTC day are already discarded by the rollover reset, while
        // the actual charge is always booked to the completion day (M-03).
        double actualCharge = static_cast<double>(providerCalls) * job.estimatedCostUsd;
        if (result.ok && std::isfinite(result.chargedUsd) && result.chargedUsd > 0.0)
            actualCharge = result.chargedUsd;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            UpdateSpendDayLocked(CurrentMs());
            for (std::size_t i = 0; i < job.reservations.size(); ++i) {
                if (job.reservations[i].dayIndex == m_spendDayIndex)
                    m_spentUsd -= job.reservations[i].amountUsd;
            }
            m_spentUsd += actualCharge;
            if (!std::isfinite(m_spentUsd) || m_spentUsd < 0.0) m_spentUsd = 0.0;
        }
        result.chargedUsd = actualCharge;
        result.attempts = providerCalls;
        if (result.detail.empty()) result.detail = "attempts_exhausted";
        return result;
    }

    void WorkerLoop() {
        for (;;) {
            Job job;
            bool haveJob = false;
            {
                std::unique_lock<std::mutex> lock(m_mutex);
                m_workCv.wait(lock, [this]() { return m_stop.load() || !m_queue.empty(); });
                if (!m_queue.empty()) {
                    job = m_queue.front();
                    m_queue.pop_front();
                    haveJob = true;
                } else if (m_stop.load()) {
                    return;
                }
            }
            if (!haveJob) continue;

            CloudAudioResult result = ExecuteWithRetries(job);

            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_active > 0) --m_active;
                std::map<std::uint64_t, std::uint32_t>::iterator fit =
                    m_inFlightByRequester.find(job.request.requesterGuid);
                if (fit != m_inFlightByRequester.end()) {
                    if (fit->second > 0) --fit->second;
                    if (fit->second == 0) m_inFlightByRequester.erase(fit);
                }
                PushCompletedResultLocked(result);
            }
        }
    }

    CloudAudioConfig m_config;
    std::shared_ptr<ICloudAudioProvider> m_provider;
    ClockFn m_clock;

    mutable std::mutex m_mutex;
    std::condition_variable m_workCv;
    std::deque<Job> m_queue;
    std::deque<CloudAudioResult> m_completed;
    std::map<std::uint32_t, AccountConsentEntry> m_accountConsent;
    std::map<std::uint64_t, std::uint64_t> m_requesterGeneration;
    std::map<std::uint64_t, std::uint32_t> m_inFlightByRequester;
    std::size_t m_active = 0;
    double m_spentUsd = 0.0;
    std::uint64_t m_spendDayIndex = ~static_cast<std::uint64_t>(0);
    std::uint64_t m_nextRequestId = 0;
    std::uint64_t m_accepted = 0;
    std::uint64_t m_rejected = 0;
    std::uint64_t m_droppedCompletions = 0;
    bool m_started = false;
    std::atomic<bool> m_stop;
    std::vector<std::thread> m_workers;

    std::mutex m_stopMutex;
    std::condition_variable m_stopCv;
};

} // namespace twow_voice
