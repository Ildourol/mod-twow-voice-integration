#pragma once
// Server-side audio offload pipeline for Option 2 (Single-DLL client + Server TTS/STT).
// C++14-clean, zero core edits, GPL-2.0 compatible:
//   * Uses BSD-3-Clause static libopus (TWOW_VOICE_HAS_OPUS) to encode/decode 48 kHz/20 ms Opus.
//   * Launches GPL-3.0 twow-voice-tts and GPL-3.0 twow-voice-stt strictly as isolated standalone
//     child subprocesses over TWV1 stdin/stdout pipes (no symbol linkage into mangosd).
//   * Streams 20 ms TTS Opus frames via ServerAudioBus -> EmbeddedRelayServer -> client DLL.
//   * Receives client PTT Opus frames via ServerAudioBus and returns transcripts to world thread.

#include "TwowVoice/ServerAudioBus.hpp"
#include "TwowVoice/VoiceProtocol.hpp"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace twow_voice {

enum class ServerAiBackendKind : std::uint8_t {
    Off = 0,
    Worker = 1,
    Cloud = 2
};

enum class SttLangMode : std::uint8_t {
    Primary = 0,
    Pair = 1,
    Auto = 2
};

inline std::string SanitizeSttLanguageCode(const std::string& raw) {
    std::size_t begin = 0;
    while (begin < raw.size() &&
           (raw[begin] == ' ' || raw[begin] == '\t' || raw[begin] == '\r' || raw[begin] == '\n')) {
        ++begin;
    }
    std::size_t end = raw.size();
    while (end > begin &&
           (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r' || raw[end - 1] == '\n')) {
        --end;
    }
    if (begin == end) return std::string();
    std::string out;
    out.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        unsigned char ch = static_cast<unsigned char>(raw[i]);
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
        if (!((ch >= 'a' && ch <= 'z') || ch == '-')) {
            return std::string();
        }
        out.push_back(static_cast<char>(ch));
    }
    if (out.size() < 2u || out.size() > 8u) return std::string();
    if (out.front() == '-' || out.back() == '-') return std::string();
    if (out == "none") return std::string();
    return out;
}

inline bool IsEnglishOnlySttModelVariant(const std::string& variant) {
    std::size_t begin = 0;
    while (begin < variant.size() &&
           (variant[begin] == ' ' || variant[begin] == '\t' || variant[begin] == '\r' || variant[begin] == '\n')) {
        ++begin;
    }
    std::size_t end = variant.size();
    while (end > begin &&
           (variant[end - 1] == ' ' || variant[end - 1] == '\t' || variant[end - 1] == '\r' || variant[end - 1] == '\n')) {
        --end;
    }
    if (end - begin < 3u) return false;
    std::string tail;
    tail.reserve(3u);
    for (std::size_t i = end - 3u; i < end; ++i) {
        unsigned char ch = static_cast<unsigned char>(variant[i]);
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
        tail.push_back(static_cast<char>(ch));
    }
    return tail == ".en";
}

inline std::uint8_t ComputeEffectiveSttLangMode(std::uint8_t requestedMode,
                                                const std::string& primary,
                                                const std::string& secondary,
                                                bool allowAuto) {
    if (!allowAuto || requestedMode == 0u || requestedMode > 2u) {
        return 0u;
    }
    if (requestedMode == 1u) {
        if (!secondary.empty() && secondary != primary &&
            (primary.size() + 1u + secondary.size()) <= 16u) {
            return 1u;
        }
        return 0u;
    }
    return 2u;
}

inline std::string SanitizeTtsBackendMode(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    if (out == "vits" || out == "piper") return "vits";
    if (out == "auto") return "auto";
    return out == "pocket" ? "pocket" : "vits";
}

struct ServerOffloadConfig {
    bool enabled = true;
    ServerAiBackendKind ttsBackend = ServerAiBackendKind::Worker;
    ServerAiBackendKind sttBackend = ServerAiBackendKind::Worker;

    // Isolated worker executable & model/voice paths (server-side only).
    std::string ttsWorkerPath;
    std::string ttsModelDir;
    std::string ttsVoicesAddonRoot; // directory whose child `voices/` holds reference .mp3 clips
    std::string ttsBackendMode = "vits"; // pocket | vits | auto
    std::string ttsEspeakDataDir;          // optional espeak-ng-data directory for Piper/VITS
    std::string ttsVitsVoiceOverride;      // optional "vits:<model_id>:<sid>" override when VITS active
    std::string sttWorkerPath;
    std::string sttModelDir;
    std::string sttLanguage = "en";
    std::string sttSecondaryLanguage = "el";
    bool sttAllowAutoDetect = true;
    std::string sttModelVariant = "base-q8_0";

    std::uint32_t opusBitrateBps = 28000;
    std::uint32_t maxUtteranceSec = kMaxUtteranceSeconds;
    std::size_t maxTtsQueue = 128u;                    // clamped to 8..512
    std::size_t maxSttQueue = 16u;                     // clamped to 4..128
    std::size_t maxTtsCacheEntries = 128u;             // clamped to 0..2048
    std::size_t maxTtsCacheBytes = 8u * 1024u * 1024u; // clamped to 0..128 MiB
    float ttsSpeed = 0.85f;                            // clamped to 0.65..1.35
    std::uint32_t sameSpeakerGapMs = 400u;             // clamped to 0..2000 (0 disables)
    std::uint32_t maxPerSpeakerQueueSeconds = 120u;    // clamped to 15..300
    std::uint32_t ttsJobExpiryMs = 30000u;             // clamped to 5000..60000
    bool debugLogging = false;

    // Multi-voice TTS worker pool & concurrent pacer streams (clamped at use).
    bool allowMultiVoice = true;
    std::uint32_t maxConcurrentVoices = 8u;   // clamped to 1..16 active streams per listener
    std::uint32_t multiVoiceSynthWorkers = 2u; // clamped to 1..4 isolated TTS worker subprocesses
};

struct ServerTtsJobRequest {
    std::string msgId;
    std::uint64_t speakerGuid = 0;
    std::string voiceKey;
    std::string lang = "en";
    std::string text;
    std::vector<std::uint64_t> listenerGuids;
    bool cacheEligible = false;
    // 0 = legacy 2D flat TTS; non-zero = synthetic 0xFE... speaker routeId with
    // RELAY_FLAG_SPATIAL_HINT + 8-byte LE routeId prefix on every TTS frame.
    std::uint64_t spatialRouteId = 0;
    // Higher priority served first (Whisper/Yell > Party/Raid > Guild > Say > NPC > World).
    std::uint8_t priority = 20u;
    // Optional speaker metadata forwarded to worker SpeakPayload (0/empty = unspecified).
    std::uint8_t raceId = 0u;
    std::uint8_t sex = 0u;
    std::string speakerName;
};

struct ServerSttCompletion {
    std::uint64_t playerGuid = 0;
    std::uint8_t flags = 0;
    std::string lang = "en";
    std::string text;
};

class ServerAudioPipeline {
public:
    using CloudTtsSubmitFn = std::function<bool(const ServerTtsJobRequest& req)>;
    using CloudSttSubmitFn = std::function<bool(std::uint64_t playerGuid,
                                                const std::string& wavBytes)>;
    using DebugLogFn = std::function<void(const std::string& message)>;

    ServerAudioPipeline();
    ~ServerAudioPipeline();
    ServerAudioPipeline(const ServerAudioPipeline&) = delete;
    ServerAudioPipeline& operator=(const ServerAudioPipeline&) = delete;

    void Configure(const ServerOffloadConfig& config);
    bool Start();
    void Stop();
    bool IsRunning() const;

    void SetCloudHandlers(CloudTtsSubmitFn ttsFn, CloudSttSubmitFn sttFn);
    void SetDebugLogger(DebugLogFn logger);

    // Enqueues an NPC/Bot line for server-side TTS synthesis and Opus fanout.
    bool SubmitTtsLine(const ServerTtsJobRequest& request);

    // Feeds externally synthesized 24 kHz mono s16le PCM (e.g. Cloud OpenAI TTS `pcm`)
    // directly into the Opus encoder + cache + pacer fanout.
    bool EnqueuePcm24kForListeners(const std::string& cacheKey,
                                  const std::int16_t* pcm24k,
                                  std::size_t sampleCount,
                                  const std::vector<std::uint64_t>& listenerGuids,
                                  bool cacheEligible,
                                  std::uint64_t spatialRouteId = 0);

    // Receives encrypted-and-decrypted client PTT Opus frames from ServerAudioBus.
    void OnClientSttOpus(std::uint64_t playerGuid,
                         std::uint64_t seq,
                         const std::uint8_t* opus,
                         std::size_t opusLen,
                         bool isEndOfUtterance);

    void CancelForPlayer(std::uint64_t playerGuid);
    // Returns true if the listener/route currently has queued pacer frames or sent one within
    // graceMs. Internally uses steady_clock so callers passing wall-clock nowMs cannot suffer
    // epoch mismatch.
    bool HasActiveOrRecentStream(std::uint64_t listenerGuid,
                                 std::uint64_t spatialRouteId,
                                 std::uint64_t nowMs,
                                 std::uint64_t graceMs) const;
    void SetPlayerSttLangMode(std::uint64_t playerGuid, std::uint8_t mode);
    void ClearPlayerSttLangMode(std::uint64_t playerGuid);
    std::uint8_t GetPlayerSttLangMode(std::uint64_t playerGuid) const;
    void DrainSttCompletions(std::vector<ServerSttCompletion>& out, std::size_t maxItems = 32);

    // Pure audio conversion helpers (usable in unit tests without spawning subprocesses).
    static bool EncodePcm24kToOpusFrames(const std::int16_t* pcm24k,
                                         std::size_t sampleCount,
                                         std::uint32_t bitrateBps,
                                         std::vector<std::vector<std::uint8_t> >& outFrames);
    static bool DecodeOpusFramesToPcm16k(const std::vector<std::vector<std::uint8_t> >& opusFrames,
                                         std::vector<float>& outFloat16k,
                                         std::vector<std::int16_t>& outInt16k);
    static std::string BuildWav16kMono(const std::vector<std::int16_t>& pcm16k);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace twow_voice
