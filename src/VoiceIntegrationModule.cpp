// mod-twow-voice-integration - core script adapters and module facade (C++14-clean).
//
// Zero core/bot edits and zero process/network code here. Cloud audio lives behind
// CloudAudioAdapter's own worker pool; this translation unit only submits jobs / drains results.
// Per-account cloud consent is read/persisted in twow_voice_account_prefs via CharacterDatabase.

#include "VoiceIntegrationModule.h"
#include "StandaloneOffloadServer.h"

#include "Chat.h"
#include "Config/Config.h"
#include "Creature.h"
#include "Database/DatabaseEnv.h"
#include "Database/DBCStores.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "ScriptObjects.h"
#include "SharedDefines.h"
#include "SocialMgr.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#undef sConfig
// Force the singleton's two template arguments to the core's global Config class.
#define sConfig (MaNGOS::Singleton<::Config, ::Config::Lock>::Instance())

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace twow_voice {

namespace {

constexpr std::uint64_t kStandaloneTicketRefreshIntervalMs = 30000ULL;

struct ModuleRuntimeConfig {
    bool enabled = true;
    bool commandModeEnabled = true;
    bool debugLogging = false;
    bool serverOverridesClient = true;
    bool proximityEnabled = true;
    bool worldChatAudioEnabled = false;
    bool sayVoiceEnabled = true;
    bool partyVoiceEnabled = true;
    bool selfVoiceEnabled = true;
    bool forceHumanVoices = false;
    bool proximityHumanVoicesDefault = false;
    bool yellVoiceEnabled = true;
    bool whisperVoiceEnabled = false;
    bool raidVoiceEnabled = false;
    bool guildVoiceEnabled = false;
    bool officerVoiceEnabled = false;
    bool npcSayVoiceEnabled = true;
    bool npcYellVoiceEnabled = true;
    bool sttAutoAllChannels = false;
    bool allowBotVoice = true;
    float botsHearRadius = 40.0f;
    bool allowCommandsInCombat = false;
    std::uint64_t commandCooldownMs = 1000;
    std::string catalogVersion = "v1";
    bool spatialAudioEnabled = true;
    bool spatialStereoPan = true;
    float spatialMinRangeYards = 8.0f;
    float spatialMaxRangeYards = 40.0f;
    float spatialYellMaxRangeYards = 90.0f;
    std::uint32_t spatialUpdateMs = 250u;
    bool spatialIncludeParty = false;
    bool speakingIndicatorsEnabled = true;
    bool multiVoice2dParty = true;
    std::uint32_t soundOnlyAckTimeoutMs = 5000u;
    VoiceIntegrationEngine::Config engine;
    CloudAudioConfig cloud;
    ServerOffloadConfig offload;
    StandaloneOffloadConfig standalone;
};

std::string TrimAscii(const std::string& value) {
    std::size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value[begin])) != 0)
        ++begin;
    std::size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
        --end;
    return value.substr(begin, end - begin);
}

double ConfigDouble(char const* key, double fallback) {
    const std::string raw = TrimAscii(sConfig.GetStringDefault(key, ""));
    if (raw.empty()) return fallback;
    errno = 0;
    char* end = nullptr;
    const double value = std::strtod(raw.c_str(), &end);
    if (end == raw.c_str() || (end && *end != '\0')) return fallback;
    if (!std::isfinite(value)) return fallback;
    return value;
}

int ClampConfigInt(char const* key, int fallback, int minValue, int maxValue) {
    const int value = static_cast<int>(sConfig.GetIntDefault(key, fallback));
    if (value < minValue) return minValue;
    if (value > maxValue) return maxValue;
    return value;
}

VoicePreset ParsePreset(const std::string& raw) {
    const std::string value = LowerAsciiCopy(TrimAscii(raw));
    if (value == "cloud") return VoicePreset::Cloud;
    if (value == "custom") return VoicePreset::Custom;
    return VoicePreset::Hybrid; // default and fail-safe for unknown values
}

ServerAiBackendKind ParseAiBackend(const std::string& raw) {
    const std::string value = LowerAsciiCopy(TrimAscii(raw));
    if (value == "cloud") return ServerAiBackendKind::Cloud;
    if (value == "off" || value == "disabled" || value == "none") return ServerAiBackendKind::Off;
    return ServerAiBackendKind::Worker;
}

ModuleRuntimeConfig LoadModuleConfig() {
    ModuleRuntimeConfig cfg;

    cfg.enabled = sConfig.GetBoolDefault("TwowVoiceIntegration.Enable", true);
    cfg.commandModeEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.VoiceCommandModeEnabled", true);
    cfg.debugLogging = sConfig.GetBoolDefault("TwowVoiceIntegration.Debug", false);
    cfg.serverOverridesClient = true; // server policy is always authoritative
    cfg.proximityEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.ProximityEnabled", true);
    cfg.worldChatAudioEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.WorldChatAudioEnabled", false);
    cfg.sayVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.SayVoiceEnabled", true);
    cfg.partyVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.PartyVoiceEnabled", true);
    cfg.selfVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.SelfVoiceEnabled", true);
    cfg.forceHumanVoices = sConfig.GetBoolDefault("TwowVoiceIntegration.ForceHumanVoices", false);
    cfg.proximityHumanVoicesDefault = sConfig.GetBoolDefault("TwowVoiceIntegration.ProximityHumanVoices", false);
    cfg.yellVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.YellVoiceEnabled", true);
    cfg.whisperVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.WhisperVoiceEnabled", false);
    cfg.raidVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.RaidVoiceEnabled", false);
    cfg.guildVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.GuildVoiceEnabled", false);
    cfg.officerVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.OfficerVoiceEnabled", false);
    cfg.npcSayVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.NpcSayVoiceEnabled", true);
    cfg.npcYellVoiceEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.NpcYellVoiceEnabled", true);
    cfg.sttAutoAllChannels = sConfig.GetBoolDefault("TwowVoiceIntegration.SttAutoAllChannels", true);
    cfg.allowBotVoice = sConfig.GetBoolDefault("TwowVoiceIntegration.AllowBotVoice", true);
    cfg.botsHearRadius = ClampBotsHearRadius(
        static_cast<float>(ConfigDouble("TwowVoiceIntegration.BotsHearRadius", 40.0)));
    cfg.allowCommandsInCombat = sConfig.GetBoolDefault("TwowVoiceIntegration.AllowCommandsInCombat", false);
    cfg.commandCooldownMs = static_cast<std::uint64_t>(
        ClampConfigInt("TwowVoiceIntegration.CommandCooldownMs", 1000, 0, 60000));
    cfg.catalogVersion = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.CatalogVersion", "v1"));
    if (!IsSafeAddonToken(cfg.catalogVersion, 32)) {
        sLog.outError("[mod-twow-voice-integration] TwowVoiceIntegration.CatalogVersion must be a 1..32 char safe token; using v1.");
        cfg.catalogVersion = "v1";
    }

    cfg.engine.tapEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.AddonTapEnabled", true);
    cfg.engine.sinkEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.SinkEnabled", true);
    // Propagate the server-side world-chat gate into the engine so World scope is dropped by
    // both the outbound tap and the direct sink unless explicitly enabled.
    cfg.engine.worldChatAudioEnabled = cfg.worldChatAudioEnabled;
    cfg.engine.worldChannelName = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.WorldChannelName", "World"));
    if (cfg.engine.worldChannelName.empty()) cfg.engine.worldChannelName = "World";
    cfg.engine.maxPendingPerRecipient = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxPendingPerRecipient", 64, 1, 1024));
    cfg.engine.maxPendingTotal = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxPendingTotal", 512, 1, 4096));
    cfg.engine.dedupeCapacity = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.DedupeCapacity", 1024, 1, 8192));
    cfg.engine.dedupeTtlMs = static_cast<std::uint64_t>(
        ClampConfigInt("TwowVoiceIntegration.DedupeTtlMs", 1000, 100, 60000));
    cfg.engine.pushTtlMs = static_cast<std::uint64_t>(
        ClampConfigInt("TwowVoiceIntegration.PushTtlMs", 5000, 100, 60000));
    cfg.engine.maxFramesPerFlush = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxFramesPerFlush", 64, 1, 256));
    cfg.soundOnlyAckTimeoutMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.SoundOnlyAckTimeoutMs", 5000, 1000, 15000));

    CloudAudioConfig& cloud = cfg.cloud;
    cloud.preset = ParsePreset(sConfig.GetStringDefault("TwowVoiceIntegration.Preset", "hybrid"));

    const bool configuredFallback = sConfig.GetBoolDefault("TwowVoiceIntegration.CloudFallbackEnabled", false);
    if (configuredFallback) {
        sLog.outString("[mod-twow-voice-integration] TwowVoiceIntegration.CloudFallbackEnabled is forced to 0 (no silent paid fallback).");
    }
    cloud.cloudFallbackEnabled = false;
    cloud.customCloudAudioEnabled = sConfig.GetBoolDefault("TwowVoiceIntegration.CustomCloudAudioEnabled", false);
    cloud.cloudAudioOptInRequired = sConfig.GetBoolDefault("TwowVoiceIntegration.CloudAudioOptInRequired", true);
    cloud.disclosureVersion = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.DisclosureVersion", "1"));
    if (!IsSafeAddonToken(cloud.disclosureVersion, 32)) {
        sLog.outError("[mod-twow-voice-integration] TwowVoiceIntegration.DisclosureVersion must be a 1..32 char safe token; using 1.");
        cloud.disclosureVersion = "1";
    }

    const double cap = ConfigDouble("TwowVoiceIntegration.DailySpendCapUsd", 0.0);
    cloud.dailySpendCapUsd = (std::isfinite(cap) && cap > 0.0) ? cap : 0.0;

    cloud.audioApiKeySpec = TrimAscii(sConfig.GetStringDefault(
        "TwowVoiceIntegration.AudioApiKey", "env:TWOW_VOICE_OPENAI_AUDIO_API_KEY"));
    if (!cloud.audioApiKeySpec.empty() && !IsEnvOnlyKeySpec(cloud.audioApiKeySpec)) {
        // Never echo the configured value: it may be a secret literal.
        sLog.outError("[mod-twow-voice-integration] TwowVoiceIntegration.AudioApiKey must use env:<NAME>; literal API keys are rejected and cloud audio stays disabled.");
        cloud.audioApiKeySpec.clear();
    }

    cloud.sttEndpoint = TrimAscii(sConfig.GetStringDefault(
        "TwowVoiceIntegration.SttEndpoint", "https://api.openai.com/v1/audio/transcriptions"));
    cloud.ttsEndpoint = TrimAscii(sConfig.GetStringDefault(
        "TwowVoiceIntegration.TtsEndpoint", "https://api.openai.com/v1/audio/speech"));
    cloud.sttModel = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.SttModel", ""));
    cloud.ttsModel = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.TtsModel", ""));
    cloud.ttsVoice = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.TtsVoice", ""));
    cloud.ttsResponseFormat = LowerAsciiCopy(TrimAscii(sConfig.GetStringDefault(
        "TwowVoiceIntegration.TtsResponseFormat", "opus")));

    const double sttRate = ConfigDouble("TwowVoiceIntegration.SttRatePerMinuteUsd", 0.0);
    cloud.sttRatePerMinuteUsd = (std::isfinite(sttRate) && sttRate > 0.0) ? sttRate : 0.0;
    const double ttsRate = ConfigDouble("TwowVoiceIntegration.TtsRatePer1kCharsUsd", 0.0);
    cloud.ttsRatePer1kCharsUsd = (std::isfinite(ttsRate) && ttsRate > 0.0) ? ttsRate : 0.0;

    cloud.maxConcurrentPerPlayer = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxConcurrentRequestsPerPlayer", 2, 1, 16));
    cloud.maxRetries = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxRetries", 2, 0, 2));
    cloud.maxUtteranceSec = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxUtteranceSeconds", static_cast<int>(kMaxUtteranceSeconds),
                       1, static_cast<int>(kHardMaxUtteranceSeconds)));
    cloud.maxTtsChars = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxTtsCharsPerLine", 1000, 1, 4096));
    cloud.maxSttAudioBytes = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxSttAudioBytes", 4 * 1024 * 1024, 1024, 64 * 1024 * 1024));
    cloud.maxTtsAudioBytes = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxTtsAudioBytes", 2 * 1024 * 1024, 1024, 32 * 1024 * 1024));
    cloud.requestTimeoutMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.RequestTimeoutMs", 30000, 1000, 120000));
    cloud.retryBaseMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.RetryBaseMs", 250, 1, 10000));
    cloud.retryMaxBackoffMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.RetryMaxBackoffMs", 2000, 1, 30000));
    cloud.maxRetryAfterMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.MaxRetryAfterMs", 5000, 0, 60000));
    cloud.workerCount = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.WorkerThreads", 2, 1, 8));
    cloud.queueCap = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.QueueCap", 128, 1, 2048));

    NormalizeCloudAudioConfig(cloud);

    ServerOffloadConfig& offload = cfg.offload;
    offload.enabled = sConfig.GetBoolDefault("TwowVoiceIntegration.ServerOffload.Enabled", true);
    offload.ttsBackend = ParseAiBackend(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsBackend", "worker"));
    offload.sttBackend = ParseAiBackend(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttBackend", "worker"));
#ifdef _WIN32
    const char* defaultTtsBin = "twow-voice-tts.exe";
    const char* defaultSttBin = "twow-voice-stt.exe";
#else
    const char* defaultTtsBin = "./twow-voice-tts";
    const char* defaultSttBin = "./twow-voice-stt";
#endif
    offload.ttsWorkerPath = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsWorkerPath", defaultTtsBin));
    offload.ttsModelDir = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsModelDir", "voice_models/vits/spoken-players-en"));
    offload.ttsVoicesAddonRoot = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsVoicesAddonRoot", "voice_models"));
    offload.ttsBackendMode = SanitizeTtsBackendMode(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsBackendMode", "vits"));
    offload.ttsEspeakDataDir = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsEspeakDataDir", "espeak-ng-data"));
    offload.ttsVitsVoiceOverride = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.TtsVitsVoiceOverride", ""));
    offload.sttWorkerPath = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttWorkerPath", defaultSttBin));
    offload.sttModelDir = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttModelDir", "voice_models/stt"));
    offload.sttLanguage = SanitizeSttLanguageCode(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttLanguage", "en"));
    if (offload.sttLanguage.empty()) offload.sttLanguage = "en";
    const std::string rawSecondaryLang = sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttSecondaryLanguage", "el");
    offload.sttSecondaryLanguage = SanitizeSttLanguageCode(rawSecondaryLang);
    if (!TrimAscii(rawSecondaryLang).empty() &&
        LowerAsciiCopy(TrimAscii(rawSecondaryLang)) != "none" &&
        offload.sttSecondaryLanguage.empty()) {
        sLog.outError("[mod-twow-voice-integration] TwowVoiceIntegration.ServerOffload.SttSecondaryLanguage must be 2..8 lowercase ASCII letters/hyphen; disabling secondary language.");
    }
    offload.sttAllowAutoDetect = sConfig.GetBoolDefault("TwowVoiceIntegration.ServerOffload.SttAllowAutoDetect", true);
    offload.sttModelVariant = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.ServerOffload.SttModelVariant", "base-q8_0"));
    offload.opusBitrateBps = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.OpusBitrateBps", 28000, 16000, 48000));
    offload.maxUtteranceSec = std::min<std::uint32_t>(cloud.maxUtteranceSec, kMaxUtteranceSeconds);
    if (offload.maxUtteranceSec == 0) offload.maxUtteranceSec = kMaxUtteranceSeconds;
    offload.allowMultiVoice = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.ServerOffload.AllowMultiVoice", true);
    cfg.multiVoice2dParty = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.ServerOffload.MultiVoice2dParty", true);
    float ttsSpeed = sConfig.GetFloatDefault(
        "TwowVoiceIntegration.ServerOffload.TtsSpeed", 0.85f);
    if (!std::isfinite(ttsSpeed) || ttsSpeed <= 0.0f) ttsSpeed = 0.85f;
    if (ttsSpeed < 0.65f) ttsSpeed = 0.65f;
    if (ttsSpeed > 1.35f) ttsSpeed = 1.35f;
    offload.ttsSpeed = ttsSpeed;
    offload.sameSpeakerGapMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.SameSpeakerGapMs", 400, 0, 2000));
    offload.maxPerSpeakerQueueSeconds = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MaxPerSpeakerQueueSeconds", 120, 15, 300));
    offload.maxTtsQueue = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MaxTtsQueue", 128, 8, 512));
    offload.ttsJobExpiryMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.TtsJobExpiryMs", 30000, 5000, 60000));
    offload.maxSttQueue = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MaxSttQueue", 16, 4, 128));
    offload.maxTtsCacheEntries = static_cast<std::size_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MaxTtsCacheEntries", 128, 0, 2048));
    const int ttsCacheMb = ClampConfigInt(
        "TwowVoiceIntegration.ServerOffload.MaxTtsCacheMb", 8, 0, 128);
    offload.maxTtsCacheBytes = static_cast<std::size_t>(ttsCacheMb) * 1024u * 1024u;
    offload.maxConcurrentVoices = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MaxConcurrentVoices", 8, 1, 16));
    offload.multiVoiceSynthWorkers = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.ServerOffload.MultiVoiceSynthWorkers", 2, 1, 4));
    offload.debugLogging = cfg.debugLogging;

    // Server TTS multi-voice fanout needs at least MaxConcurrentVoices cloud slots per listener
    // when the cloud backend is active; keep STT at the configured floor (never lower).
    if (offload.allowMultiVoice) {
        cloud.maxConcurrentPerPlayer = std::max<std::uint32_t>(
            cloud.maxConcurrentPerPlayer, offload.maxConcurrentVoices);
    }

    cfg.spatialAudioEnabled = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.SpatialAudioEnabled", true);
    cfg.spatialStereoPan = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.SpatialStereoPan", true);
    cfg.spatialMinRangeYards = static_cast<float>(
        ClampConfigInt("TwowVoiceIntegration.SpatialMinRangeYards", 8, 1, 100));
    cfg.spatialMaxRangeYards = static_cast<float>(
        ClampConfigInt("TwowVoiceIntegration.SpatialMaxRangeYards", 40, 8, 100));
    if (cfg.spatialMinRangeYards > cfg.spatialMaxRangeYards) {
        cfg.spatialMinRangeYards = cfg.spatialMaxRangeYards;
    }
    cfg.spatialYellMaxRangeYards = static_cast<float>(
        ClampConfigInt("TwowVoiceIntegration.SpatialYellMaxRangeYards", 90, 40, 200));
    if (cfg.spatialYellMaxRangeYards < cfg.spatialMaxRangeYards) {
        cfg.spatialYellMaxRangeYards = cfg.spatialMaxRangeYards;
    }
    cfg.spatialUpdateMs = static_cast<std::uint32_t>(
        ClampConfigInt("TwowVoiceIntegration.SpatialUpdateMs", 250, 100, 2000));
    cfg.spatialIncludeParty = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.SpatialIncludeParty", false);
    cfg.speakingIndicatorsEnabled = sConfig.GetBoolDefault(
        "TwowVoiceIntegration.SpeakingIndicatorsEnabled", true);

    cfg.standalone.enabled = sConfig.GetBoolDefault("TwowVoiceIntegration.Standalone.Enabled", true);
    cfg.standalone.mediaBindHost = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.Standalone.MediaBindHost", "0.0.0.0"));
    cfg.standalone.mediaBindPort = static_cast<std::uint16_t>(
        ClampConfigInt("TwowVoiceIntegration.Standalone.MediaBindPort", 9442, 1, 65535));
    cfg.standalone.advertiseHost = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.Standalone.AdvertiseHost", "127.0.0.1"));
    cfg.standalone.ticketBindHost = TrimAscii(sConfig.GetStringDefault("TwowVoiceIntegration.Standalone.TicketBindHost", "127.0.0.1"));
    cfg.standalone.ticketBindPort = static_cast<std::uint16_t>(
        ClampConfigInt("TwowVoiceIntegration.Standalone.TicketBindPort", 9444, 1, 65535));
    cfg.standalone.ticketTtlMs = 3600000u;
    cfg.standalone.claimTtlMs = 15000u;
    return cfg;
}

std::uint64_t NowEpochMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

bool IsVcmdPrefix(const std::string& message) {
    static const char kPrefix[] = ".vcmd";
    static const std::size_t kPrefixLen = 5;
    if (message.size() < kPrefixLen) return false;
    for (std::size_t i = 0; i < kPrefixLen; ++i) {
        const unsigned char a = static_cast<unsigned char>(message[i]);
        const unsigned char b = static_cast<unsigned char>(kPrefix[i]);
        const unsigned char la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        if (la != b) return false;
    }
    if (message.size() == kPrefixLen) return true;
    return std::isspace(static_cast<unsigned char>(message[kPrefixLen])) != 0;
}

std::string ExtractVcmdArguments(const std::string& message) {
    if (message.size() <= 5) return std::string();
    return TrimAscii(message.substr(5));
}

std::string EscapeSqlLiteral(const std::string& input) {
    std::string out;
    out.reserve(input.size() * 2);
    for (std::size_t i = 0; i < input.size(); ++i) {
        const char ch = input[i];
        if (ch == '\\') out += "\\\\";
        else if (ch == '\'') out += "''";
        else out.push_back(ch);
    }
    return out;
}

bool ParseDecimalUint(const std::string& text, std::uint64_t maxValue, std::uint64_t& out) {
    out = 0;
    if (text.empty() || text.size() > 20) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch < '0' || ch > '9') return false;
        const std::uint64_t digit = static_cast<std::uint64_t>(ch - '0');
        if (out > (maxValue - digit) / 10ULL) return false;
        out = out * 10ULL + digit;
    }
    return true;
}

bool SplitRawPipeFields(const std::string& frame, std::vector<std::string>& outParts, std::size_t maxFields) {
    outParts.clear();
    if (frame.empty() || frame.size() > 251) return false;
    for (std::size_t i = 0; i < frame.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(frame[i]);
        if (ch < 0x20 || ch == 0x7F || ch > 0x7E) return false;
    }
    std::string cur;
    for (std::size_t i = 0; i < frame.size(); ++i) {
        if (frame[i] == '|') {
            outParts.push_back(cur);
            cur.clear();
            if (outParts.size() > maxFields) return false;
        } else {
            cur.push_back(frame[i]);
        }
    }
    outParts.push_back(cur);
    return outParts.size() <= maxFields;
}

std::string FormatGuidToken(std::uint64_t guid) {
    std::ostringstream oss;
    oss << "0x" << std::hex << guid;
    return oss.str();
}

bool ServerOffloadConfigEquals(const ServerOffloadConfig& a, const ServerOffloadConfig& b) {
    return a.enabled == b.enabled &&
           a.ttsBackend == b.ttsBackend &&
           a.sttBackend == b.sttBackend &&
           a.ttsWorkerPath == b.ttsWorkerPath &&
           a.ttsModelDir == b.ttsModelDir &&
           a.ttsVoicesAddonRoot == b.ttsVoicesAddonRoot &&
           a.sttWorkerPath == b.sttWorkerPath &&
           a.sttModelDir == b.sttModelDir &&
           a.sttLanguage == b.sttLanguage &&
           a.sttSecondaryLanguage == b.sttSecondaryLanguage &&
           a.sttAllowAutoDetect == b.sttAllowAutoDetect &&
           a.sttModelVariant == b.sttModelVariant &&
           a.opusBitrateBps == b.opusBitrateBps &&
           a.maxUtteranceSec == b.maxUtteranceSec &&
           std::fabs(a.ttsSpeed - b.ttsSpeed) <= 0.001f &&
           a.sameSpeakerGapMs == b.sameSpeakerGapMs &&
           a.maxPerSpeakerQueueSeconds == b.maxPerSpeakerQueueSeconds &&
           a.ttsJobExpiryMs == b.ttsJobExpiryMs &&
           a.maxTtsQueue == b.maxTtsQueue &&
           a.maxSttQueue == b.maxSttQueue &&
           a.maxTtsCacheEntries == b.maxTtsCacheEntries &&
           a.maxTtsCacheBytes == b.maxTtsCacheBytes &&
           a.debugLogging == b.debugLogging &&
           a.allowMultiVoice == b.allowMultiVoice &&
           a.maxConcurrentVoices == b.maxConcurrentVoices &&
           a.multiVoiceSynthWorkers == b.multiVoiceSynthWorkers;
}

std::uint32_t ComputeBasePolicyFlags(bool enabled,
                                     bool serverOverridesClient,
                                     bool proximityEnabled,
                                     bool worldChatAudioEnabled,
                                     bool commandModeEnabled) {
    std::uint32_t flags = POLICY_FLAG_NONE;
    if (!enabled) return flags;
    if (serverOverridesClient) flags |= POLICY_FLAG_LOCKED;
    if (proximityEnabled) flags |= POLICY_FLAG_PROXIMITY_ENABLED;
    if (worldChatAudioEnabled) flags |= POLICY_FLAG_WORLD_CHAT_AUDIO;
    if (commandModeEnabled) flags |= POLICY_FLAG_VOICE_CMD_ENABLED;
    // POLICY_FLAG_CLOUD_FALLBACK is never set (forced off); CLOUD_AUDIO_OPT_IN is per-account.
    return flags;
}

std::string MakePendingSoundOnlyKey(std::uint64_t recipientGuid, const std::string& msgId) {
    std::ostringstream oss;
    oss << recipientGuid << "|" << msgId;
    return oss.str();
}

constexpr std::size_t kMaxPendingSoundOnlyTransactions = 256u;
constexpr std::size_t kMaxSpatialSpeakersPerListener = 16u;
constexpr std::uint32_t kCapSpeakingIndBit = 0x100u;
constexpr std::size_t kMaxSpeakingSafeNameBytes = 48u;
constexpr std::size_t kMaxPendingSpeakingFrames = 256u;
constexpr std::uint64_t kSpatialTtsTailMs = 6000ULL;
constexpr double kSpatialPi = 3.14159265358979323846;
constexpr double kSpatialTwoPi = 6.28318530717958647692;
constexpr double kSpatialMoveYardsThreshold = 1.0;
constexpr double kSpatialRotateRadThreshold = 0.15;
constexpr std::uint64_t kSpatialKeepaliveMs = 1500ULL;

double WrapSpatialAnglePi(double angle) {
    while (angle > kSpatialPi) angle -= kSpatialTwoPi;
    while (angle < -kSpatialPi) angle += kSpatialTwoPi;
    return angle;
}

std::string HexU64Lower(std::uint64_t value) {
    static const char* const kHex = "0123456789abcdef";
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        out[static_cast<std::size_t>(i)] = kHex[value & 0x0Fu];
        value >>= 4;
    }
    return out;
}

// Compact server -> addon spatial frame (matches mod-twow-proximity-voice):
//   V1|SPATIAL|<routeIdHex16>|<distYards fixed1>|<bearingRad fixed2>
std::string FormatSpatialFrame(std::uint64_t routeId, double distYd, double bearingRad) {
    char tail[64];
    std::snprintf(tail, sizeof(tail), "%.1f|%.2f", distYd, bearingRad);
    return "V1|SPATIAL|" + HexU64Lower(routeId) + "|" + std::string(tail);
}

std::string FormatSpatialDropFrame(std::uint64_t routeId) {
    return "V1|SPATIAL_DROP|" + HexU64Lower(routeId);
}

std::string SanitizeSafeSpeakerName(const std::string& rawName) {
    std::string cleaned;
    cleaned.reserve(rawName.size());
    for (std::size_t i = 0; i < rawName.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(rawName[i]);
        if (ch == '|' || ch == '~' || ch == '\r' || ch == '\n' || ch == '\t') {
            cleaned.push_back(' ');
        } else if (ch < 0x20u || ch == 0x7Fu) {
            continue;
        } else {
            cleaned.push_back(static_cast<char>(ch));
        }
    }
    return TruncateUtf8Bytes(TrimAscii(cleaned), kMaxSpeakingSafeNameBytes);
}

std::uint32_t ComputeSpeakingTtlMs(std::size_t textBytes) {
    const std::uint64_t scaled = static_cast<std::uint64_t>(textBytes) * 75ULL;
    const std::uint64_t clampedLow = (scaled < 1200ULL) ? 1200ULL : scaled;
    const std::uint64_t clamped = (clampedLow > 20000ULL) ? 20000ULL : clampedLow;
    return static_cast<std::uint32_t>(clamped);
}

std::string FormatTalkerFrame(std::uint64_t routeId,
                              std::uint64_t speakerGuid,
                              const std::string& rawName) {
    const std::string safeName = SanitizeSafeSpeakerName(rawName);
    if (safeName.empty() || routeId == 0 || speakerGuid == 0) return std::string();
    std::string frame = "V1|TALKER|" + HexU64Lower(routeId) + "|0x" +
                        HexU64Lower(speakerGuid) + "|" + safeName;
    if (frame.size() + 4u > kMaxAddonFrameBytes) return std::string();
    return frame;
}

std::string FormatSpeakingFrame(std::uint64_t speakerGuid,
                                std::uint32_t ttlMs,
                                const std::string& rawName) {
    const std::string safeName = SanitizeSafeSpeakerName(rawName);
    if (safeName.empty() || speakerGuid == 0) return std::string();
    std::string frame = "V1|SPEAKING|0x" + HexU64Lower(speakerGuid) + "|1|" +
                        std::to_string(ttlMs) + "|" + safeName;
    if (frame.size() + 4u > kMaxAddonFrameBytes) return std::string();
    return frame;
}

bool IsSpatialSpeechScope(SpeechScope scope, bool includeParty) {
    if (scope == SpeechScope::Say || scope == SpeechScope::Yell ||
        scope == SpeechScope::NpcSay || scope == SpeechScope::NpcYell) {
        return true;
    }
    return includeParty && scope == SpeechScope::Party;
}

bool ParseSpeechScopeToken(const std::string& raw, std::uint8_t& outScope) {
    const std::string value = LowerAsciiCopy(TrimAscii(raw));
    if (value.empty()) return false;
    if (value == "say")      { outScope = static_cast<std::uint8_t>(SpeechScope::Say); return true; }
    if (value == "yell")     { outScope = static_cast<std::uint8_t>(SpeechScope::Yell); return true; }
    if (value == "party")    { outScope = static_cast<std::uint8_t>(SpeechScope::Party); return true; }
    if (value == "raid")     { outScope = static_cast<std::uint8_t>(SpeechScope::Raid); return true; }
    if (value == "guild")    { outScope = static_cast<std::uint8_t>(SpeechScope::Guild); return true; }
    if (value == "officer")  { outScope = static_cast<std::uint8_t>(SpeechScope::Officer); return true; }
    if (value == "whisper")  { outScope = static_cast<std::uint8_t>(SpeechScope::Whisper); return true; }
    if (value == "npc_say")  { outScope = static_cast<std::uint8_t>(SpeechScope::NpcSay); return true; }
    if (value == "npc_yell") { outScope = static_cast<std::uint8_t>(SpeechScope::NpcYell); return true; }
    if (value == "world")    { outScope = static_cast<std::uint8_t>(SpeechScope::World); return true; }
    std::uint64_t numeric = 0;
    if (!ParseDecimalUint(value, static_cast<std::uint64_t>(SpeechScope::World), numeric)) {
        return false;
    }
    outScope = static_cast<std::uint8_t>(numeric);
    return true;
}

// Module-local NPC race + gender resolution using CreatureDisplayInfo -> CreatureDisplayInfoExtra
// (Tier 1) and CreatureModelData::modelName prefixes / exact legacy humanoid allowlist (Tier 2).
void ResolveNpcRaceGender(Creature const* npc,
                          std::uint8_t& outRaceId,
                          std::uint8_t& outGender,
                          bool& outHasRaceGender) {
    outRaceId = 0u;
    outGender = npc ? npc->GetGender() : 0u;
    outHasRaceGender = false;
    if (!npc) return;

    std::uint32_t displayId = npc->GetNativeDisplayId();
    if (displayId == 0u) displayId = npc->GetDisplayId();
    CreatureDisplayInfoEntry const* cdi = sCreatureDisplayInfoStore.LookupEntry(displayId);

    // Tier 1: CreatureDisplayInfoExtraEntry::Race (playable humanoid races 1..10).
    if (cdi && cdi->ExtendedDisplayInfoID != 0u) {
        if (CreatureDisplayInfoExtraEntry const* extra =
                sCreatureDisplayInfoExtraStore.LookupEntry(cdi->ExtendedDisplayInfoID)) {
            if (extra->Race >= 1u && extra->Race <= 10u) {
                outRaceId = static_cast<std::uint8_t>(extra->Race);
            }
        }
    }

    // Tier 2: CreatureModelDataEntry::modelName exact prefixes and legacy humanoid allowlist.
    // Also provides model-path gender fallback when npc->GetGender() is unset (> 1),
    // including when Tier 1 already resolved the playable race.
    if (cdi && cdi->ModelId != 0u && (outRaceId == 0u || outGender > 1u)) {
        if (CreatureModelDataEntry const* cmd =
                sCreatureModelDataStore.LookupEntry(cdi->ModelId)) {
            if (cmd->modelName && cmd->modelName[0] != '\0') {
                std::string path = LowerAsciiCopy(cmd->modelName);
                std::replace(path.begin(), path.end(), '/', '\\');
                auto startsWith = [&path](char const* prefix) -> bool {
                    const std::size_t len = std::strlen(prefix);
                    return path.size() >= len && path.compare(0, len, prefix) == 0;
                };
                if (outRaceId == 0u) {
                    if (startsWith("character\\human\\"))             outRaceId = 1u;
                    else if (startsWith("character\\orc\\"))          outRaceId = 2u;
                    else if (startsWith("character\\dwarf\\"))        outRaceId = 3u;
                    else if (startsWith("character\\nightelf\\"))     outRaceId = 4u;
                    else if (startsWith("character\\scourge\\"))      outRaceId = 5u;
                    else if (startsWith("character\\tauren\\"))       outRaceId = 6u;
                    else if (startsWith("character\\gnome\\"))        outRaceId = 7u;
                    else if (startsWith("character\\troll\\"))        outRaceId = 8u;
                    else if (startsWith("character\\goblin\\"))       outRaceId = 9u;
                    else if (startsWith("character\\bloodelf\\"))     outRaceId = 10u;
                    else if (startsWith("creature\\humanmale") ||
                             startsWith("creature\\humanfemale") ||
                             startsWith("creature\\humanthief\\"))    outRaceId = 1u;
                    else if (startsWith("creature\\orcmale") ||
                             startsWith("creature\\orcfemale"))       outRaceId = 2u;
                    else if (startsWith("creature\\dwarfmale") ||
                             startsWith("creature\\dwarffemale"))     outRaceId = 3u;
                    else if (startsWith("creature\\nightelfmale") ||
                             startsWith("creature\\nightelffemale"))  outRaceId = 4u;
                    else if (startsWith("creature\\tempscourgemalenpc\\") ||
                             startsWith("creature\\forsakenmage\\"))  outRaceId = 5u;
                    else if (startsWith("creature\\taurenmale") ||
                             startsWith("creature\\taurenfemale"))    outRaceId = 6u;
                    else if (startsWith("creature\\gnome\\gnome.mdx")) outRaceId = 7u;
                    else if (startsWith("creature\\troll\\"))         outRaceId = 8u;
                    else if (startsWith("creature\\goblin\\goblin.mdx")) outRaceId = 9u;
                    else if (startsWith("creature\\highelf\\") ||
                             startsWith("creature\\bloodelfguard\\") ||
                             startsWith("creature\\bloodelfmalekid\\") ||
                             startsWith("creature\\bloodelffemalekid\\")) outRaceId = 10u;
                }

                if (outGender > 1u) {
                    if (path.find("\\female\\") != std::string::npos ||
                        (outRaceId != 0u && path.find("female") != std::string::npos)) {
                        outGender = 1u;
                    } else if (path.find("\\male\\") != std::string::npos ||
                               (outRaceId != 0u && path.find("male") != std::string::npos)) {
                        outGender = 0u;
                    }
                }
            }
        }
    }

    outHasRaceGender = (outRaceId != 0u || outGender <= 1u);
}

} // namespace

// Core script adapters -------------------------------------------------------

namespace {

class VoiceIntegrationWorldScript final : public WorldScript {
public:
    VoiceIntegrationWorldScript()
        : WorldScript("TwowVoiceIntegrationWorldScript", {
            WORLDHOOK_ON_AFTER_CONFIG_LOAD,
            WORLDHOOK_ON_UPDATE,
            WORLDHOOK_ON_STARTUP,
            WORLDHOOK_ON_SHUTDOWN }) {}

    void OnStartup() override {
        VoiceIntegrationModule::Instance().Initialize();
    }

    void OnUpdate(uint32 diff) override {
        VoiceIntegrationModule::Instance().Update(diff);
    }

    void OnAfterConfigLoad(bool reload) override {
        if (reload) VoiceIntegrationModule::Instance().Reload();
    }

    void OnShutdown() override {
        VoiceIntegrationModule::Instance().Shutdown();
    }
};

class VoiceIntegrationPlayerScript final : public PlayerScript {
public:
    VoiceIntegrationPlayerScript()
        : PlayerScript("TwowVoiceIntegrationPlayerScript", {
            PLAYERHOOK_ON_BEFORE_SEND_CHAT_MESSAGE,
            PLAYERHOOK_CAN_SEND_CHAT_MESSAGE,
            PLAYERHOOK_ON_LOGIN,
            PLAYERHOOK_ON_LOGOUT,
            PLAYERHOOK_ON_MAP_CHANGED,
            PLAYERHOOK_ON_ADDON_MESSAGE }) {}

    // Explicit `.vcmd <closed-grammar>` and `.vtwv <TWV control frame>` intake fallback. Runs
    // before core ParseCommands and before any chat broadcast; always rewrites to our own
    // consumed no-op token so raw transcript/frame never reaches ParseCommands, AddonMessage,
    // TortoiseBots legacy HandleCommand, or chat channels. `.vtwv` is intentionally distinct
    // from mod-twow-proximity-voice's `.voice` command.
    void OnBeforeSendChatMessage(Player* player, uint32& /*type*/, uint32& language, std::string& message) override {
        if (!player || language == LANG_ADDON) return;
        if (IsVtwvChatControlPrefix(message)) {
            const std::string frame = ExtractVtwvChatControlFrame(message);
            if (VoiceIntegrationModule::Instance().IsEnabled()) {
                VoiceIntegrationModule::Instance().OnExplicitVtwv(player, frame);
            }
            message = ".vnoop";
            return;
        }
        if (!VoiceIntegrationModule::Instance().IsCommandModeEnabled()) return;
        if (!IsVcmdPrefix(message)) return;

        const std::string arguments = ExtractVcmdArguments(message);
        VoiceIntegrationModule::Instance().OnExplicitVcmd(player->GetObjectGuid().GetRawValue(), arguments);
        // Core ChatHandler::ParseCommands asserts non-empty text after this hook. `.vnoop` is
        // consumed by VoiceIntegrationCommandScript::CanExecuteCommand and additionally blocked
        // by CanSendChatMessage below if PlayerCommands is disabled.
        message = ".vnoop";
    }

    // Defense-in-depth: if `.vnoop` was not consumed by ParseCommands (e.g. PlayerCommands=0),
    // never let it broadcast as visible chat.
    bool CanSendChatMessage(Player* /*player*/, uint32& /*type*/, uint32& language, std::string& message) override {
        if (language != LANG_ADDON && message == ".vnoop") return false;
        return true;
    }

    void OnLogin(Player* player) override {
        if (player) VoiceIntegrationModule::Instance().OnPlayerLogin(player);
    }

    void OnLogout(Player* player) override {
        if (player) VoiceIntegrationModule::Instance().OnPlayerLogout(player);
    }

    void OnMapChanged(Player* player) override {
        if (player) VoiceIntegrationModule::Instance().OnPlayerMapChanged(player);
    }

    // Addon-channel intake for TWV control frames (HELLO/CONSENT/CMD_CONFIRM). Consumes only
    // the explicit TWV prefix; every other addon prefix is left untouched for its owner module.
    bool OnAddonMessage(Player* from, std::string const& msg) override {
        if (!from) return false;
        return VoiceIntegrationModule::Instance().OnAddonMessage(from, msg);
    }
};

// Observe-only SMSG_MESSAGECHAT tap. Must return true in EVERY path; false drops the packet.
class VoiceIntegrationServerScript final : public ServerScript {
public:
    VoiceIntegrationServerScript()
        : ServerScript("TwowVoiceIntegrationServerScript", { SERVERHOOK_CAN_PACKET_SEND }) {}

    bool CanPacketSend(WorldSession* session, WorldPacket const& original) override {
        try {
            // Cheap fast-path filters before any module lock/copy: most outbound packets are not
            // SMSG_MESSAGECHAT and must not pay for a copy or mutex acquisition.
            if (!session || session->IsHeadless() || original.GetOpcode() != SMSG_MESSAGECHAT ||
                !session->GetPlayer()) {
                return true;
            }
            // Read only the fixed 5-byte chat header from the original packet without copying
            // the whole payload or acquiring any module lock.
            if (original.size() < 5u) return true;
            const uint8 msgType = original.read<uint8>(0);
            const uint32 language = original.read<uint32>(1);
            // Never parse LANG_ADDON frames (AV addon, TWV, TB addon). Prevents loops/telemetry leaks.
            if (language == LANG_ADDON) return true;

            enum ParseKind { KIND_NONE, KIND_STANDARD, KIND_SAY_YELL_PARTY, KIND_MONSTER, KIND_CHANNEL };
            ParseKind kind = KIND_NONE;
            SpeechScope scope = SpeechScope::Say;
            switch (msgType) {
                case CHAT_MSG_SAY: kind = KIND_SAY_YELL_PARTY; scope = SpeechScope::Say; break;
                case CHAT_MSG_YELL: kind = KIND_SAY_YELL_PARTY; scope = SpeechScope::Yell; break;
                case CHAT_MSG_PARTY: kind = KIND_SAY_YELL_PARTY; scope = SpeechScope::Party; break;
                case CHAT_MSG_RAID:
                case CHAT_MSG_RAID_LEADER:
                case CHAT_MSG_RAID_WARNING: kind = KIND_STANDARD; scope = SpeechScope::Raid; break;
                case CHAT_MSG_GUILD: kind = KIND_STANDARD; scope = SpeechScope::Guild; break;
                case CHAT_MSG_OFFICER: kind = KIND_STANDARD; scope = SpeechScope::Officer; break;
                case CHAT_MSG_WHISPER: kind = KIND_STANDARD; scope = SpeechScope::Whisper; break;
                case CHAT_MSG_MONSTER_SAY: kind = KIND_MONSTER; scope = SpeechScope::NpcSay; break;
                case CHAT_MSG_MONSTER_YELL: kind = KIND_MONSTER; scope = SpeechScope::NpcYell; break;
                case CHAT_MSG_CHANNEL: kind = KIND_CHANNEL; scope = SpeechScope::World; break;
                default: return true;
            }

            // CHAT_MSG_WHISPER_INFORM (0x07) is the local player's own outgoing whisper echo
            // (core sets the recipient GUID as sender); never tap it as bot/other speech.
            if (IsOutgoingWhisperEchoChatMsgType(msgType)) return true;

            VoiceIntegrationModule& module = VoiceIntegrationModule::Instance();
            if (!module.IsEnabled()) return true;
            if (!module.IsSpeechScopeEnabled(scope)) return true;

            WorldPacket packet(original);
            packet.rpos(5u);

            ObjectGuid senderGuid;
            std::string senderName;
            std::string channelName;

            if (kind == KIND_SAY_YELL_PARTY) {
                ObjectGuid duplicateSenderGuid;
                packet >> senderGuid >> duplicateSenderGuid;
            } else if (kind == KIND_MONSTER) {
                uint32 nameLen = 0;
                packet >> senderGuid >> nameLen;
                if (nameLen == 0 || nameLen > 256) return true;
                std::vector<uint8> nameBuf(nameLen);
                packet.read(&nameBuf[0], nameLen);
                std::size_t actual = 0;
                while (actual < nameLen && nameBuf[actual] != 0) ++actual;
                senderName.assign(reinterpret_cast<char const*>(&nameBuf[0]), actual);
                ObjectGuid targetGuid;
                packet >> targetGuid;
            } else if (kind == KIND_CHANNEL) {
                packet >> channelName;
                uint32 playerRank = 0;
                packet >> playerRank;
                packet >> senderGuid;
            } else {
                packet >> senderGuid;
            }

            // Skip the player's own outgoing chat echo unless self-voice is enabled for this listener.
            if (senderGuid == session->GetPlayer()->GetObjectGuid() &&
                !module.IsSelfVoiceEnabledForListener(senderGuid.GetRawValue())) {
                return true;
            }

            uint32 textLen = 0;
            packet >> textLen;
            if (textLen == 0 || textLen > 2048) return true;
            if (packet.rpos() + textLen > packet.size()) return true;
            std::vector<uint8> textBuf(textLen);
            packet.read(&textBuf[0], textLen);
            std::size_t actualText = 0;
            while (actualText < textLen && textBuf[actualText] != 0) ++actualText;
            if (actualText == 0) return true;

            TappedChatLine line;
            line.chatMsgType = msgType;
            line.scope = scope;
            line.senderGuid = senderGuid.GetRawValue();
            line.senderName = senderName;
            line.text.assign(reinterpret_cast<char const*>(&textBuf[0]), actualText);
            line.channelName = channelName;
            line.language = language;
            if (senderGuid.IsPlayer()) {
                line.speakerKey = "player:" + std::to_string(senderGuid.GetCounter());
                if (Player* speaker = ObjectAccessor::FindPlayer(senderGuid)) {
                    line.raceId = speaker->GetRace();
                    line.gender = speaker->GetGender();
                    line.hasRaceGender = 1u;
                }
            } else if (senderGuid.IsAnyTypeCreature()) {
                line.creatureEntry = senderGuid.GetEntry();
                if (line.creatureEntry != 0) {
                    line.speakerKey = "creature:" + std::to_string(line.creatureEntry);
                }
                if (Map* map = session->GetPlayer()->FindMap()) {
                    if (Creature* npc = map->GetCreature(senderGuid)) {
                        std::uint8_t npcRaceId = 0u;
                        std::uint8_t npcGender = 0u;
                        bool hasRaceGender = false;
                        ResolveNpcRaceGender(npc, npcRaceId, npcGender, hasRaceGender);
                        line.raceId = npcRaceId;
                        line.gender = (npcGender <= 1u) ? npcGender : 0u;
                        line.hasRaceGender = hasRaceGender ? 1u : 0u;
                        if (line.creatureEntry != 0) {
                            line.speakerKey = "creature:" + std::to_string(line.creatureEntry) +
                                              ":r" + std::to_string(static_cast<unsigned>(npcRaceId)) +
                                              ":g" + std::to_string(static_cast<unsigned>(line.gender));
                        }
                    }
                }
            }

            module.OnOutboundChatTap(session->GetPlayer()->GetObjectGuid().GetRawValue(), line);
        } catch (ByteBufferException const&) {
            // Malformed chat packet: leave normal core handling untouched.
        } catch (...) {
            // Observe-only hook must never throw into core packet dispatch or drop the packet.
        }
        return true;
    }
};

class VoiceIntegrationCommandScript final : public AllCommandScript {
public:
    VoiceIntegrationCommandScript() : AllCommandScript("TwowVoiceIntegrationCommandScript") {}

    bool CanExecuteCommand(ChatHandler* /*handler*/, char const* command, char const* /*arguments*/) override {
        if (command && std::strcmp(command, "vnoop") == 0) return false; // consume silently
        return true;
    }
};

} // namespace

// VoiceIntegrationModule facade ---------------------------------------------

VoiceIntegrationModule::VoiceIntegrationModule()
    : m_enabled(true),
      m_commandModeEnabled(true),
      m_initialized(false),
      m_nextSessionEpoch(0),
      m_nextNonce(0),
      m_policyPreset(VoicePreset::Hybrid),
      m_cloudOptInRequired(true),
      m_disclosureVersion("1"),
      m_catalogVersion("v1"),
      m_policyFlagsBase(POLICY_FLAG_NONE) {}

VoiceIntegrationModule::~VoiceIntegrationModule() {
    ServerAudioBus::Instance().ClearSttReceiver();
    ServerAudioBus::Instance().ClearAvReplyListenerSink();
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    std::uint64_t standaloneBusToken = 0;
    std::vector<std::uint64_t> modeGuids;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        cloud = m_cloud;
        offload = m_serverAudio;
        standalone = m_standaloneRelay;
        standaloneBusToken = m_standaloneBusToken;
        m_cloud.reset();
        m_serverAudio.reset();
        m_standaloneRelay.reset();
        m_standaloneBusToken = 0;
        for (std::unordered_map<std::uint64_t, PlayerVoiceModeState>::const_iterator it =
                 m_playerVoiceModes.begin(); it != m_playerVoiceModes.end(); ++it) {
            modeGuids.push_back(it->first);
        }
        m_playerVoiceModes.clear();
        m_playerVoicePrefs.clear();
        m_playerSttLangModes.clear();
        m_playerPartyVoiceEnabled.clear();
        m_playerSelfVoiceEnabled.clear();
        m_playerProxHumanVoices.clear();
        m_playerVitsProfile.clear();
        m_pendingSoundOnly.clear();
        m_playerSpatialTtsCapable.clear();
        m_playerSpeakingIndCapable.clear();
        m_pendingSpeakingFrames.clear();
        m_activeSpatialSpeakers.clear();
        m_lastSpatialUpdateMs = 0;
    }
    for (std::size_t i = 0; i < modeGuids.size(); ++i) {
        ServerAudioBus::Instance().ClearPlayerVoiceMode(modeGuids[i]);
    }
    if (standaloneBusToken != 0) ServerAudioBus::Instance().ReleaseTtsSender(standaloneBusToken);
    if (standalone) standalone->Stop();
    if (offload) offload->Stop();
    if (cloud) cloud->Stop();
}

VoiceIntegrationModule& VoiceIntegrationModule::Instance() {
    static VoiceIntegrationModule instance;
    return instance;
}

bool VoiceIntegrationModule::IsEnabled() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_enabled;
}

bool VoiceIntegrationModule::IsCommandModeEnabled() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_enabled && m_commandModeEnabled;
}

bool VoiceIntegrationModule::IsWorldChatAudioEnabled() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_enabled && m_worldChatAudioEnabled;
}

bool VoiceIntegrationModule::IsSpeechScopeEnabled(SpeechScope scope) const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (!m_enabled) return false;
    switch (scope) {
        case SpeechScope::Say:     return m_sayVoiceEnabled;
        case SpeechScope::Party:   return m_partyVoiceEnabled;
        case SpeechScope::Yell:    return m_yellVoiceEnabled;
        case SpeechScope::Whisper: return m_whisperVoiceEnabled;
        case SpeechScope::Raid:    return m_raidVoiceEnabled;
        case SpeechScope::Guild:   return m_guildVoiceEnabled;
        case SpeechScope::Officer: return m_officerVoiceEnabled;
        case SpeechScope::NpcSay:  return m_npcSayVoiceEnabled;
        case SpeechScope::NpcYell: return m_npcYellVoiceEnabled;
        case SpeechScope::World:   return m_worldChatAudioEnabled;
        default:                   return false;
    }
}

bool VoiceIntegrationModule::IsSpeechScopeEnabledForListenerLocked(SpeechScope scope,
                                                                   std::uint64_t listenerGuid) const {
    if (!m_enabled) return false;
    switch (scope) {
        case SpeechScope::Say:     return m_sayVoiceEnabled;
        case SpeechScope::Party:   return IsPartyVoiceEnabledForListenerLocked(listenerGuid);
        case SpeechScope::Yell:    return m_yellVoiceEnabled;
        case SpeechScope::Whisper: return m_whisperVoiceEnabled;
        case SpeechScope::Raid:    return m_raidVoiceEnabled;
        case SpeechScope::Guild:   return m_guildVoiceEnabled;
        case SpeechScope::Officer: return m_officerVoiceEnabled;
        case SpeechScope::NpcSay:  return m_npcSayVoiceEnabled;
        case SpeechScope::NpcYell: return m_npcYellVoiceEnabled;
        case SpeechScope::World:   return m_worldChatAudioEnabled;
        default:                   return false;
    }
}

bool VoiceIntegrationModule::IsSttAutoAllChannelsEnabled() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_enabled && m_sttAutoAllChannels;
}

std::uint32_t VoiceIntegrationModule::ComputePolicyFlagsLocked(bool accountOptIn) const {
    std::uint32_t flags = m_policyFlagsBase;
    if (accountOptIn) flags |= POLICY_FLAG_CLOUD_AUDIO_OPT_IN;

    // Advertise cloud-disabled/text-only when cloud audio cannot be used under current policy
    // (Hybrid local-only, disabled cap/fallback, missing cloud adapter or Custom opt-out).
    bool cloudDisabled = false;
    if (m_policyPreset == VoicePreset::Hybrid) {
        cloudDisabled = true;
    } else if (m_policyPreset == VoicePreset::Cloud || m_policyPreset == VoicePreset::Custom) {
        if (!m_cloud) {
            cloudDisabled = true;
        } else {
            const CloudAudioConfig cloudCfg = m_cloud->ConfigSnapshot();
            VoiceError policyErr = VoiceError::Ok;
            std::string policyDetail;
            cloudDisabled = CloudAudioConfigFailClosedReason(cloudCfg, policyErr, policyDetail);
            if (m_policyPreset == VoicePreset::Custom && !cloudCfg.customCloudAudioEnabled)
                cloudDisabled = true;
            if (cloudCfg.sttModel.empty() || cloudCfg.ttsModel.empty() || cloudCfg.ttsVoice.empty())
                cloudDisabled = true;
            if (cloudCfg.sttRatePerMinuteUsd <= 0.0 || cloudCfg.ttsRatePer1kCharsUsd <= 0.0)
                cloudDisabled = true;
        }
    } else {
        cloudDisabled = true;
    }
    if (cloudDisabled) flags |= EXT_POLICY_FLAG_CLOUD_DISABLED;
    const bool sttDisabled = !m_serverOffloadEnabled || m_sttBackend == ServerAiBackendKind::Off;
    const bool ttsDisabled = !m_serverOffloadEnabled || m_ttsBackend == ServerAiBackendKind::Off;
    if (sttDisabled) flags |= EXT_POLICY_FLAG_STT_DISABLED;
    if (ttsDisabled) flags |= EXT_POLICY_FLAG_TTS_DISABLED;
    if (sttDisabled && ttsDisabled) flags |= EXT_POLICY_FLAG_TEXT_ONLY;
    if (m_serverOffloadEnabled) {
        flags |= EXT_POLICY_FLAG_SERVER_OFFLOAD;
        flags |= kPolicyHumanVoiceProximity;
    }
    if (m_sttAutoAllChannels) flags |= EXT_POLICY_FLAG_STT_AUTO_ALL_CHANNELS;
    if (m_allowBotVoice && m_serverOffloadEnabled && m_sttBackend != ServerAiBackendKind::Off) {
        flags |= EXT_POLICY_FLAG_ALLOW_BOT_VOICE;
    }
    return flags;
}

PlayerVoiceModeSnapshot VoiceIntegrationModule::ComputeVoiceModeSnapshotLocked(
    std::uint64_t playerGuid,
    VoiceMode requested,
    bool hideBotChat,
    std::uint8_t activeScope,
    std::uint32_t revision,
    std::string* outReason) const {
    VoiceModeInput in;
    in.requested = requested;
    in.requestedHideBotChat = hideBotChat;
    in.allowBotVoice = m_enabled && m_allowBotVoice;
    in.sttAvailable = m_enabled && m_serverOffloadEnabled && m_sttBackend != ServerAiBackendKind::Off;
    in.ttsAvailable = m_enabled && m_serverOffloadEnabled &&
                      m_ttsBackend != ServerAiBackendKind::Off &&
                      ServerAudioBus::Instance().IsTtsReady();
    if (ServerAudioBus::Instance().CurrentOwner() == TransportOwner::ProximityEmbedded) {
        in.proximityOptedIn = ServerAudioBus::Instance().GetPlayerProximityOptIn(playerGuid, false);
    } else {
        in.proximityOptedIn = true;
    }
    in.hasBotVoiceConsent = true;
    const VoiceModeEffective eff = ComputeEffectiveVoiceMode(in);

    PlayerVoiceModeSnapshot snap;
    snap.requested = eff.requested;
    snap.effective = eff.effective;
    snap.p2pTxAllowed = eff.p2pTxAllowed;
    snap.sttTxAllowed = eff.sttTxAllowed;
    snap.directTranscriptToAv = eff.directTranscriptToAv;
    snap.chatTypingStt = eff.chatTypingStt;
    snap.hideBotChat = hideBotChat;
    snap.hideBotChatEffective = eff.hideBotChatEffective;
    snap.activeScope = activeScope;
    snap.revision = revision;
    if (outReason) *outReason = eff.reason ? eff.reason : "ok";
    return snap;
}

void VoiceIntegrationModule::InitializeDefaultPlayerVoiceMode(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    PlayerVoiceModeSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        PlayerVoiceModeState state;
        state.requested = kDefaultVoiceMode;
        state.hideBotChat = true;
        state.activeScope = static_cast<std::uint8_t>(SpeechScope::Say);
        state.revision = 0;
        state.snapshot = ComputeVoiceModeSnapshotLocked(playerGuid, state.requested,
                                                        state.hideBotChat, state.activeScope,
                                                        state.revision, &state.reason);
        m_playerVoiceModes[playerGuid] = state;
        snap = state.snapshot;
    }
    ServerAudioBus::Instance().SetPlayerVoiceMode(playerGuid, snap);
}

void VoiceIntegrationModule::RecomputeAndPublishAllVoiceModes() {
    std::vector<std::pair<std::uint64_t, PlayerVoiceModeSnapshot> > updates;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        updates.reserve(m_playerVoiceModes.size());
        for (std::unordered_map<std::uint64_t, PlayerVoiceModeState>::iterator it =
                 m_playerVoiceModes.begin(); it != m_playerVoiceModes.end(); ++it) {
            PlayerVoiceModeState& state = it->second;
            state.snapshot = ComputeVoiceModeSnapshotLocked(it->first, state.requested,
                                                            state.hideBotChat, state.activeScope,
                                                            state.revision, &state.reason);
            updates.push_back(std::make_pair(it->first, state.snapshot));
        }
    }
    for (std::size_t i = 0; i < updates.size(); ++i) {
        ServerAudioBus::Instance().SetPlayerVoiceMode(updates[i].first, updates[i].second);
    }
}

bool VoiceIntegrationModule::IsPartyVoiceEnabledForListenerLocked(std::uint64_t listenerGuid) const {
    if (!m_partyVoiceEnabled) return false;
    std::unordered_map<std::uint64_t, bool>::const_iterator it =
        m_playerPartyVoiceEnabled.find(listenerGuid);
    if (it != m_playerPartyVoiceEnabled.end()) return it->second;
    return true;
}

bool VoiceIntegrationModule::IsSelfVoiceEnabledForListenerLocked(std::uint64_t listenerGuid) const {
    if (!m_selfVoiceEnabled) return false;
    std::unordered_map<std::uint64_t, bool>::const_iterator it =
        m_playerSelfVoiceEnabled.find(listenerGuid);
    if (it != m_playerSelfVoiceEnabled.end()) return it->second;
    return true;
}

bool VoiceIntegrationModule::IsSelfVoiceEnabledForListener(std::uint64_t listenerGuid) const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return IsSelfVoiceEnabledForListenerLocked(listenerGuid);
}

bool VoiceIntegrationModule::IsProxHumanVoicesEnabledForListenerLocked(std::uint64_t playerGuid) const {
    std::unordered_map<std::uint64_t, bool>::const_iterator it =
        m_playerProxHumanVoices.find(playerGuid);
    if (it != m_playerProxHumanVoices.end()) return it->second;
    return m_proximityHumanVoicesDefault;
}

std::string VoiceIntegrationModule::GetVitsProfileOverrideForListenerLocked(std::uint64_t playerGuid) const {
    std::unordered_map<std::uint64_t, std::string>::const_iterator it =
        m_playerVitsProfile.find(playerGuid);
    if (it != m_playerVitsProfile.end()) return it->second;
    return std::string();
}

bool VoiceIntegrationModule::HandleAvReplyForListener(const VoiceReplyRecipientEvent& evt) {
    // Only handle direct replies to spoken proximity-voice transcripts.
    // Normal typed chat replies must always remain visible in chat and obey scope toggles.
    if (!evt.voiceTranscript) return false;
    if (evt.intendedRecipientGuid == 0 || evt.text.empty()) return false;
    if (evt.scope > static_cast<std::uint8_t>(SpeechScope::World)) return false;
    const SpeechScope scope = static_cast<SpeechScope>(evt.scope);
    bool partyReplyBypass = false;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (scope == SpeechScope::Party) {
            if (!m_enabled) return false;
            if (!IsPartyVoiceEnabledForListenerLocked(evt.intendedRecipientGuid)) {
                // Exact reply-to bypass: this reply directly answers a spoken PTT transcript
                // in Party chat, so synthesize voice even when PartyVoiceEnabled is off in
                // the addon or server .conf. Ambient/unsolicited party lines never enter here.
                partyReplyBypass = true;
            }
        } else if (!IsSpeechScopeEnabledForListenerLocked(scope, evt.intendedRecipientGuid)) {
            return false;
        }
    }

    PlayerVoiceModeSnapshot snap;
    if (!ServerAudioBus::Instance().GetPlayerVoiceMode(evt.intendedRecipientGuid, snap)) {
        return false;
    }
    if (snap.effective == VoiceMode::Players) return false;
    const bool visibleChatBypass = partyReplyBypass && !snap.hideBotChatEffective;
    if (!snap.hideBotChatEffective && !visibleChatBypass) return false;
    if (!ServerAudioBus::Instance().IsTtsReady()) return false;

    const std::uint64_t nowMs = NowEpochMs();
    std::string msgId = evt.msgId;
    if (!msgId.empty() && !IsSafeAddonToken(msgId, 32)) return false;

    std::shared_ptr<ServerAudioPipeline> offload;
    std::uint64_t spatialRouteId = 0;
    bool emitSpeakingFallback = false;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (!m_enabled || !m_allowBotVoice) return false;
        if (!m_serverOffloadEnabled || m_ttsBackend == ServerAiBackendKind::Off) return false;
        offload = m_serverAudio;
        if (msgId.empty()) {
            ++m_nextSoundOnlyMsgSeq;
            if (m_nextSoundOnlyMsgSeq == 0) ++m_nextSoundOnlyMsgSeq;
            std::ostringstream oss;
            oss << "av" << nowMs << "-" << m_nextSoundOnlyMsgSeq;
            msgId = oss.str();
            if (msgId.size() > 32) msgId.resize(32);
        }
        ResolveSpatialRouteForListenerLocked(evt.intendedRecipientGuid, scope, evt.speakerGuid,
                                             spatialRouteId);
        if ((spatialRouteId == 0 || twow_voice::IsSynthetic2dTtsRouteId(spatialRouteId)) &&
            m_speakingIndicatorsEnabled) {
            std::unordered_map<std::uint64_t, bool>::const_iterator sit =
                m_playerSpeakingIndCapable.find(evt.intendedRecipientGuid);
            if (sit != m_playerSpeakingIndCapable.end() && sit->second) {
                emitSpeakingFallback = true;
            }
        }
    }
    if (!offload || !offload->IsRunning()) return false;
    if (!IsSafeAddonToken(msgId, 32)) return false;

    Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(evt.intendedRecipientGuid));
    if (!listener) return false;
    if (PlayerSocial* social = listener->FindSocial()) {
        if (social->HasIgnore(ObjectGuid(evt.speakerGuid))) return false;
    }
    WorldSession* session = listener->GetSession();
    if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
        session->GetPlayer() != listener) {
        return false;
    }

    const std::string sanitized = SanitizeVoiceText(evt.text);
    if (sanitized.empty()) return false;

    std::string speakerKey = evt.speakerKey;
    std::uint8_t resolvedRaceId = evt.raceId;
    std::uint8_t resolvedGender = evt.gender;
    bool hasRaceGender = evt.hasRaceGender || evt.isNpc || evt.isBot ||
                         (evt.raceId != 0u) || (evt.gender != 0u);
    if (evt.isNpc) {
        std::uint32_t creatureEntry = evt.creatureEntry;
        if (creatureEntry == 0u && evt.speakerGuid != 0u) {
            creatureEntry = ObjectGuid(evt.speakerGuid).GetEntry();
        }
        if (Map* listenerMap = listener->FindMap()) {
            if (Creature* npc = listenerMap->GetCreature(ObjectGuid(evt.speakerGuid))) {
                std::uint8_t npcRaceId = 0u;
                std::uint8_t npcGender = 0u;
                bool npcHasRaceGender = false;
                ResolveNpcRaceGender(npc, npcRaceId, npcGender, npcHasRaceGender);
                resolvedRaceId = npcRaceId;
                resolvedGender = (npcGender <= 1u) ? npcGender : 0u;
                hasRaceGender = npcHasRaceGender;
                if (creatureEntry != 0u) {
                    speakerKey = "creature:" + std::to_string(creatureEntry) +
                                 ":r" + std::to_string(static_cast<unsigned>(resolvedRaceId)) +
                                 ":g" + std::to_string(static_cast<unsigned>(resolvedGender));
                }
            }
        }
        if (speakerKey.empty() && creatureEntry != 0u) {
            speakerKey = "creature:" + std::to_string(creatureEntry);
        }
    } else if (speakerKey.empty()) {
        if (evt.creatureEntry != 0u) {
            speakerKey = "creature:" + std::to_string(evt.creatureEntry);
        } else if (evt.speakerGuid != 0u) {
            speakerKey = "player:" + std::to_string(ObjectGuid(evt.speakerGuid).GetCounter());
        }
    }
    std::string voiceKey = m_engine.EnsureSpeakerProfile(
        speakerKey, evt.speakerGuid, resolvedRaceId, resolvedGender, hasRaceGender);
    bool useHumanVoice = false;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        useHumanVoice = m_forceHumanVoices ||
                        IsProxHumanVoicesEnabledForListenerLocked(evt.intendedRecipientGuid);
    }
    if (useHumanVoice) {
        voiceKey = FormatEffectiveHumanVoiceKey(evt.speakerGuid, speakerKey, resolvedGender);
    }
    if (voiceKey.size() > 32) voiceKey.resize(32);

    std::string lang = evt.lang.empty() ? std::string("en") : evt.lang;
    if (!IsSafeAddonLang(lang)) lang = "en";

    std::vector<std::string> frames;
    const std::string pendingKey = MakePendingSoundOnlyKey(evt.intendedRecipientGuid, msgId);
    if (!visibleChatBypass) {
        VoiceLineMetadata meta;
        meta.version = kProtocolVersion;
        meta.msgId = msgId;
        meta.speakerGuid = evt.speakerGuid;
        meta.scope = scope;
        meta.voiceKey = voiceKey;
        meta.lang = lang;
        meta.tsMs = nowMs;
        meta.expiryMs = kDefaultUtteranceExpiryMs;
        std::uint16_t lineFlags = static_cast<std::uint16_t>(LINE_FLAG_SOUND_ONLY);
        if (evt.isNpc || scope == SpeechScope::NpcSay || scope == SpeechScope::NpcYell) {
            lineFlags = static_cast<std::uint16_t>(lineFlags | LINE_FLAG_IS_NPC);
        } else {
            lineFlags = static_cast<std::uint16_t>(lineFlags | LINE_FLAG_IS_BOT);
        }
        meta.flags = lineFlags;
        meta.text = sanitized;

        VoiceError encodeErr = VoiceError::Ok;
        if (!EncodeVoiceLineAddonFrames(meta, frames, encodeErr) || frames.empty()) return false;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].size() + 4 > kMaxAddonFrameBytes) return false;
        }

        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (m_pendingSoundOnly.find(pendingKey) != m_pendingSoundOnly.end()) {
                return true;
            }
            if (m_pendingSoundOnly.size() >= kMaxPendingSoundOnlyTransactions) {
                // Bounded fail-open: let AV deliver the reply visibly to chat instead.
                return false;
            }
            PendingSoundOnlyTransaction tx;
            tx.msgId = msgId;
            tx.recipientGuid = evt.intendedRecipientGuid;
            tx.speakerGuid = evt.speakerGuid;
            tx.speakerName = evt.speakerName;
            tx.scope = scope;
            tx.text = sanitized;
            tx.deadlineMs = nowMs + static_cast<std::uint64_t>(m_soundOnlyAckTimeoutMs);
            tx.state = SoundOnlyTransactionState::PendingStart;
            m_pendingSoundOnly[pendingKey] = tx;
        }

        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (!SendFrameToPlayer(listener, frames[i])) {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                m_pendingSoundOnly.erase(pendingKey);
                return false;
            }
        }
    }

    std::string listenerVitsOverride;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        listenerVitsOverride = GetVitsProfileOverrideForListenerLocked(evt.intendedRecipientGuid);
    }
    ServerTtsJobRequest req;
    req.msgId = msgId;
    req.speakerGuid = evt.speakerGuid;
    req.voiceKey = listenerVitsOverride.empty() ? voiceKey : listenerVitsOverride;
    req.lang = lang;
    req.text = sanitized;
    req.listenerGuids.push_back(evt.intendedRecipientGuid);
    req.cacheEligible = true;
    req.spatialRouteId = spatialRouteId;
    const std::uint16_t replyFlags = static_cast<std::uint16_t>(
        (evt.isNpc || scope == SpeechScope::NpcSay || scope == SpeechScope::NpcYell)
            ? LINE_FLAG_IS_NPC
            : LINE_FLAG_IS_BOT);
    req.priority = ComputeTtsJobPriority(scope, replyFlags);
    req.raceId = hasRaceGender ? resolvedRaceId : 0u;
    req.sex = hasRaceGender ? WowGenderToSpeakSex(resolvedGender) : 0u;
    req.speakerName = evt.speakerName;
    if (!offload->SubmitTtsLine(req)) {
        if (!visibleChatBypass) {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_pendingSoundOnly.erase(pendingKey);
        }
        return false;
    }
    if (visibleChatBypass && m_debugLogging) {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                 "[mod-twow-voice-integration][DBG] Party PTT reply-to TTS msgId=%s recipient=%llu voiceKey=%s textBytes=%u (visibleChat, partyVoice=off bypass)",
                 req.msgId.c_str(),
                 static_cast<unsigned long long>(evt.intendedRecipientGuid),
                 req.voiceKey.c_str(),
                 static_cast<unsigned>(req.text.size()));
    }
    const bool isSpatial3d = (spatialRouteId != 0 && !twow_voice::IsSynthetic2dTtsRouteId(spatialRouteId));
    if (isSpatial3d) {
        std::vector<std::uint64_t> evictedRoutes;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            const bool isYell = (scope == SpeechScope::Yell || scope == SpeechScope::NpcYell);
            TrackSpatialTtsLocked(evt.intendedRecipientGuid, evt.speakerGuid, spatialRouteId,
                                  isYell, sanitized, nowMs, &evictedRoutes);
        }
        for (std::size_t i = 0; i < evictedRoutes.size(); ++i) {
            SendFrameToPlayer(listener, FormatSpatialDropFrame(evictedRoutes[i]));
        }
    } else if (emitSpeakingFallback) {
        std::string speakerName = evt.speakerName;
        if (speakerName.empty() && evt.speakerGuid != 0) {
            const ObjectGuid speakerObjGuid(evt.speakerGuid);
            if (Player* speakerPlayer = ObjectAccessor::FindPlayer(speakerObjGuid)) {
                speakerName = speakerPlayer->GetName();
            } else if (!speakerObjGuid.IsPlayer()) {
                if (Map* listenerMap = listener->FindMap()) {
                    if (Creature* speakerCreature = listenerMap->GetCreature(speakerObjGuid)) {
                        speakerName = speakerCreature->GetName();
                    }
                }
            }
        }
        const std::uint32_t ttlMs = ComputeSpeakingTtlMs(sanitized.size());
        const std::string speakingFrame = FormatSpeakingFrame(
            evt.speakerGuid, ttlMs, speakerName);
        if (!speakingFrame.empty()) {
            SendFrameToPlayer(listener, speakingFrame);
        }
    }
    // Return false in visible-chat bypass mode so AV still prints the chat line normally
    // (OnOutboundChatTap skips double-TTS because PartyVoiceEnabled is off).
    return !visibleChatBypass;
}

bool VoiceIntegrationModule::HandlePlayAck(Player* player,
                                           const std::string& msgId,
                                           const std::string& action) {
    if (!player || msgId.empty() || !IsSafeAddonToken(msgId, 32)) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    if (playerGuid == 0) return false;
    if (action != "start" && action != "done" && action != "fail") return false;

    const std::string key = MakePendingSoundOnlyKey(playerGuid, msgId);
    bool restore = false;
    PendingSoundOnlyTransaction restoreTx;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        std::unordered_map<std::string, PendingSoundOnlyTransaction>::iterator it =
            m_pendingSoundOnly.find(key);
        if (it == m_pendingSoundOnly.end()) return false;
        PendingSoundOnlyTransaction& tx = it->second;
        if (tx.state == SoundOnlyTransactionState::Committed ||
            tx.state == SoundOnlyTransactionState::Restored) {
            return true;
        }
        if (action == "start") {
            // Client confirmed playback started: commit and erase immediately so timeout/logout
            // sweeps can never duplicate the sound-only reply into visible chat later.
            tx.state = SoundOnlyTransactionState::Committed;
            m_pendingSoundOnly.erase(it);
            return true;
        }
        if (action == "done") {
            tx.state = SoundOnlyTransactionState::Committed;
            m_pendingSoundOnly.erase(it);
            return true;
        }
        tx.state = SoundOnlyTransactionState::Restored;
        restoreTx = tx;
        m_pendingSoundOnly.erase(it);
        restore = true;
    }
    if (restore) RestoreVisibleSoundOnlyReply(restoreTx);
    return restore;
}

void VoiceIntegrationModule::SweepExpiredSoundOnlyTransactions(std::uint64_t nowMs) {
    std::vector<PendingSoundOnlyTransaction> expired;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        for (std::unordered_map<std::string, PendingSoundOnlyTransaction>::iterator it =
                 m_pendingSoundOnly.begin();
             it != m_pendingSoundOnly.end();) {
            const PendingSoundOnlyTransaction& tx = it->second;
            if (tx.state == SoundOnlyTransactionState::PendingStart &&
                tx.deadlineMs <= nowMs) {
                PendingSoundOnlyTransaction expiredTx = tx;
                expiredTx.state = SoundOnlyTransactionState::Restored;
                expired.push_back(expiredTx);
                it = m_pendingSoundOnly.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (std::size_t i = 0; i < expired.size(); ++i) {
        RestoreVisibleSoundOnlyReply(expired[i]);
    }
}

void VoiceIntegrationModule::RestoreVisibleSoundOnlyReply(
    const PendingSoundOnlyTransaction& tx) {
    if (tx.recipientGuid == 0 || tx.text.empty()) return;
    Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(tx.recipientGuid));
    if (!listener) return;
    WorldSession* session = listener->GetSession();
    if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
        session->GetPlayer() != listener) {
        return;
    }

    ChatMsg msgType = CHAT_MSG_SAY;
    bool needsSenderName = false;
    switch (tx.scope) {
        case SpeechScope::Say:     msgType = CHAT_MSG_SAY; break;
        case SpeechScope::Yell:    msgType = CHAT_MSG_YELL; break;
        case SpeechScope::Party:   msgType = CHAT_MSG_PARTY; break;
        case SpeechScope::Raid:    msgType = CHAT_MSG_RAID; break;
        case SpeechScope::Guild:   msgType = CHAT_MSG_GUILD; break;
        case SpeechScope::Officer: msgType = CHAT_MSG_OFFICER; break;
        case SpeechScope::Whisper: msgType = CHAT_MSG_WHISPER; break;
        case SpeechScope::NpcSay:  msgType = CHAT_MSG_MONSTER_SAY; needsSenderName = true; break;
        case SpeechScope::NpcYell: msgType = CHAT_MSG_MONSTER_YELL; needsSenderName = true; break;
        default:                   msgType = CHAT_MSG_SAY; break;
    }
    std::string speakerName = tx.speakerName;
    if (speakerName.empty() && needsSenderName) speakerName = "Bot";
    if (tx.speakerGuid == 0) {
        const std::string sys =
            (speakerName.empty() ? std::string("Bot") : speakerName) + ": " + tx.text;
        listener->SendSysMessage(sys.c_str());
        return;
    }
    WorldPacket data;
    ChatHandler::BuildChatPacket(data, msgType, tx.text.c_str(), LANG_UNIVERSAL, CHAT_TAG_NONE,
                                 ObjectGuid(tx.speakerGuid),
                                 speakerName.empty() ? nullptr : speakerName.c_str());
    listener->SendDirectMessage(&data);
}

void VoiceIntegrationModule::DeliverSttTranscriptToSpeaker(std::uint64_t speakerGuid,
                                                           std::uint8_t flags,
                                                           const std::string& lang,
                                                           const std::string& text) {
    if (speakerGuid == 0 || text.empty()) return;
    PlayerVoiceModeSnapshot snap;
    if (!ServerAudioBus::Instance().GetPlayerVoiceMode(speakerGuid, snap)) {
        return;
    }
    if (!snap.sttTxAllowed) return; // Option 1 (players): discard silently.

    Player* speaker = ObjectAccessor::FindPlayer(ObjectGuid(speakerGuid));
    if (!speaker) return;
    const std::string safeLang = IsSafeAddonLang(lang) ? lang : std::string("en");
    const bool tainted = (flags & 0x08u) != 0u;
    const std::uint8_t baseFlags = static_cast<std::uint8_t>(flags & 0x08u);

    if (snap.directTranscriptToAv) {
        // Direct-to-AV transcripts are allowed ONLY for Say/Party. Any other active scope
        // (Whisper/Guild/Officer/Raid/World) fails closed instead of being coerced to Say.
        if (snap.activeScope != static_cast<std::uint8_t>(SpeechScope::Say) &&
            snap.activeScope != static_cast<std::uint8_t>(SpeechScope::Party)) {
            return;
        }
        VoiceTranscriptEvent evt;
        evt.speakerPlayerGuid = speakerGuid;
        evt.scope = snap.activeScope;
        evt.flags = static_cast<std::uint8_t>(flags);
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            const float hardMax = std::max(8.0f, std::min(100.0f,
                std::max(m_spatialMaxRangeYards, m_spatialYellMaxRangeYards)));
            std::unordered_map<std::uint64_t, PlayerVoicePrefs>::const_iterator pit =
                m_playerVoicePrefs.find(speakerGuid);
            if (pit != m_playerVoicePrefs.end()) {
                float hr = pit->second.botsHearRadiusYards;
                if (hr < 1.0f) hr = 1.0f;
                if (hr > hardMax) hr = hardMax;
                evt.hearingRadiusYards = hr;
            } else {
                evt.hearingRadiusYards = ClampBotsHearRadius(m_botsHearRadius);
            }
        }
        evt.lang = safeLang;
        evt.text = text;
        evt.voiceProximity = snap.hideBotChatEffective &&
            ServerAudioBus::Instance().IsTtsReady() &&
            (evt.scope == static_cast<std::uint8_t>(SpeechScope::Say) ||
             evt.scope == static_cast<std::uint8_t>(SpeechScope::Yell) ||
             evt.scope == static_cast<std::uint8_t>(SpeechScope::Party));
        if (!tainted) {
            ServerAudioBus::Instance().NotifyAvTranscript(evt);
        }

        std::string sttFrame;
        const std::uint8_t displayOnlyFlags = static_cast<std::uint8_t>(
            baseFlags | 0x04u | (tainted ? 0x08u : 0u));
        const bool encoded = EncodeServerSttFrame(displayOnlyFlags, safeLang, text, sttFrame);
        const bool sent = encoded ? SendFrameToPlayer(speaker, sttFrame) : false;
        if (m_debugLogging) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][DBG] SendStt(displayOnly) guid=%llu flags=%u encoded=%d sent=%d frameLen=%u",
                     static_cast<unsigned long long>(speakerGuid),
                     static_cast<unsigned>(displayOnlyFlags),
                     encoded ? 1 : 0, sent ? 1 : 0,
                     static_cast<unsigned>(sttFrame.size()));
        }
        return;
    }

    if (snap.chatTypingStt) {
        std::string sttFrame;
        if (EncodeServerSttFrame(baseFlags, safeLang, text, sttFrame)) {
            SendFrameToPlayer(speaker, sttFrame);
        }
    }
}

bool VoiceIntegrationModule::ResolveSpatialRouteForListenerLocked(
    std::uint64_t listenerGuid,
    SpeechScope scope,
    std::uint64_t speakerGuid,
    std::uint64_t& outRouteId) const {
    outRouteId = 0;
    if (listenerGuid == 0 || speakerGuid == 0) return false;
    std::unordered_map<std::uint64_t, bool>::const_iterator capIt =
        m_playerSpatialTtsCapable.find(listenerGuid);
    if (capIt == m_playerSpatialTtsCapable.end() || !capIt->second) return false;

    bool useSpatial3d = false;
    if (m_spatialAudioEnabled) {
        bool includeParty = m_spatialIncludeParty;
        std::unordered_map<std::uint64_t, PlayerVoicePrefs>::const_iterator pit =
            m_playerVoicePrefs.find(listenerGuid);
        if (pit != m_playerVoicePrefs.end()) {
            includeParty = pit->second.includeParty;
        }
        useSpatial3d = IsSpatialSpeechScope(scope, includeParty);
    }

    if (useSpatial3d) {
        outRouteId = MakeSyntheticTtsRouteId(speakerGuid);
        return outRouteId != 0;
    }

    if (m_multiVoice2dParty && m_offloadConfig.allowMultiVoice) {
        outRouteId = twow_voice::MakeSynthetic2dTtsRouteId(speakerGuid);
        return outRouteId != 0;
    }

    return false;
}

void VoiceIntegrationModule::TrackSpatialTtsLocked(
    std::uint64_t listenerGuid,
    std::uint64_t speakerGuid,
    std::uint64_t routeId,
    bool isYell,
    const std::string& text,
    std::uint64_t nowMs,
    std::vector<std::uint64_t>* outEvictedRoutes) {
    if (listenerGuid == 0 || speakerGuid == 0 || routeId == 0) return;
    if (twow_voice::IsSynthetic2dTtsRouteId(routeId)) return;
    std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>& perListener =
        m_activeSpatialSpeakers[listenerGuid];
    if (perListener.find(routeId) == perListener.end() &&
        perListener.size() >= kMaxSpatialSpeakersPerListener) {
        std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator victim =
            perListener.end();
        for (std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator it =
                 perListener.begin();
             it != perListener.end(); ++it) {
            if (victim == perListener.end() ||
                it->second.expiresAtMs < victim->second.expiresAtMs) {
                victim = it;
            }
        }
        if (victim != perListener.end()) {
            if (outEvictedRoutes) outEvictedRoutes->push_back(victim->first);
            perListener.erase(victim);
        }
    }
    const std::uint64_t estSpeechMs = std::min<std::uint64_t>(
        static_cast<std::uint64_t>(text.size()) * 70ULL, 20000ULL);
    const std::uint64_t newExpiresAtMs = nowMs + kSpatialTtsTailMs + estSpeechMs;
    std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator existingIt =
        perListener.find(routeId);
    if (existingIt != perListener.end()) {
        SpatialTrackedSpeaker& existing = existingIt->second;
        existing.speakerGuid = speakerGuid;
        existing.isYell = isYell;
        existing.expiresAtMs = std::max(existing.expiresAtMs, newExpiresAtMs);
        // Preserve talkerMetaSent, speakerName, lastSentMs, lastDistYards, lastBearingRad.
    } else {
        SpatialTrackedSpeaker tracked;
        tracked.speakerGuid = speakerGuid;
        tracked.isYell = isYell;
        tracked.lastDistYards = -1.0f;
        tracked.lastBearingRad = 0.0f;
        tracked.lastSentMs = 0;
        tracked.expiresAtMs = newExpiresAtMs;
        perListener[routeId] = tracked;
    }
}

void VoiceIntegrationModule::UpdateSpatialTtsState(std::uint64_t nowMs) {
    struct PendingSpatialFrame {
        std::uint64_t listenerGuid;
        std::string frame;
    };
    std::vector<PendingSpatialFrame> out;
    std::vector<std::pair<std::uint64_t, std::uint64_t> > expiredCandidates;
    std::shared_ptr<ServerAudioPipeline> offload;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (m_spatialUpdateMs != 0 && m_lastSpatialUpdateMs != 0 &&
            nowMs >= m_lastSpatialUpdateMs &&
            (nowMs - m_lastSpatialUpdateMs) < static_cast<std::uint64_t>(m_spatialUpdateMs)) {
            return;
        }
        m_lastSpatialUpdateMs = nowMs;
        if (m_activeSpatialSpeakers.empty()) return;
        offload = m_serverAudio;
        if (!m_spatialAudioEnabled) {
            for (std::unordered_map<std::uint64_t,
                     std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> >::const_iterator lit =
                         m_activeSpatialSpeakers.begin();
                 lit != m_activeSpatialSpeakers.end(); ++lit) {
                for (std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::const_iterator rit =
                         lit->second.begin(); rit != lit->second.end(); ++rit) {
                    PendingSpatialFrame pf;
                    pf.listenerGuid = lit->first;
                    pf.frame = FormatSpatialDropFrame(rit->first);
                    out.push_back(pf);
                }
            }
            m_activeSpatialSpeakers.clear();
        } else {
        const bool defaultStereoPan = m_spatialStereoPan;
        const double defaultMinRange = static_cast<double>(m_spatialMinRangeYards);
        const double defaultMaxRange = static_cast<double>(m_spatialMaxRangeYards);
        const double defaultYellMaxRange = static_cast<double>(m_spatialYellMaxRangeYards);
        const double hardCapMax = std::max(8.0, std::min(100.0,
            std::max(defaultMaxRange, defaultYellMaxRange)));
        const bool speakingIndicatorsEnabled = m_speakingIndicatorsEnabled;
        for (std::unordered_map<std::uint64_t,
                 std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> >::iterator lit =
                     m_activeSpatialSpeakers.begin();
             lit != m_activeSpatialSpeakers.end();) {
            const std::uint64_t listenerGuid = lit->first;
            bool listenerSpeakingIndCapable = false;
            if (speakingIndicatorsEnabled) {
                std::unordered_map<std::uint64_t, bool>::const_iterator sit =
                    m_playerSpeakingIndCapable.find(listenerGuid);
                if (sit != m_playerSpeakingIndCapable.end() && sit->second) {
                    listenerSpeakingIndCapable = true;
                }
            }
            bool stereoPan = defaultStereoPan;
            double minRange = defaultMinRange;
            double maxRange = defaultMaxRange;
            double yellMaxRange = defaultYellMaxRange;
            std::unordered_map<std::uint64_t, PlayerVoicePrefs>::const_iterator pit =
                m_playerVoicePrefs.find(listenerGuid);
            if (pit != m_playerVoicePrefs.end()) {
                stereoPan = defaultStereoPan && pit->second.stereoPan;
                maxRange = std::max(8.0, std::min(hardCapMax,
                    static_cast<double>(pit->second.maxRangeYards)));
                minRange = std::max(1.0, std::min(maxRange,
                    static_cast<double>(pit->second.minRangeYards)));
                yellMaxRange = std::max(defaultYellMaxRange, maxRange);
            }
            Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(listenerGuid));
            bool listenerOk = false;
            if (listener) {
                WorldSession* session = listener->GetSession();
                listenerOk = listener->IsInWorld() && session && !session->IsHeadless() &&
                             session->HasNetworkTransport() && session->GetPlayer() == listener;
            }
            if (!listenerOk) {
                lit = m_activeSpatialSpeakers.erase(lit);
                continue;
            }
            const float lx = listener->GetPositionX();
            const float ly = listener->GetPositionY();
            const float lz = listener->GetPositionZ();
            const double listenerOrientation = static_cast<double>(listener->GetOrientation());
            const std::uint32_t listenerMapId = listener->GetMapId();
            const std::uint32_t listenerInstanceId = listener->GetInstanceId();
            Map* listenerMap = listener->FindMap();
            std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>& routes = lit->second;
            for (std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator rit =
                     routes.begin();
                 rit != routes.end();) {
                const std::uint64_t routeId = rit->first;
                SpatialTrackedSpeaker& tracked = rit->second;
                bool drop = false;
                bool needSend = false;
                float nextDist = tracked.lastDistYards;
                float nextBearing = tracked.lastBearingRad;
                std::string frame;
                if (nowMs >= tracked.expiresAtMs) {
                    if (offload) {
                        // Defer active/recent stream check until m_stateMutex is released.
                        expiredCandidates.push_back(std::make_pair(listenerGuid, routeId));
                        ++rit;
                        continue;
                    }
                    drop = true;
                } else {
                    bool speakerOk = false;
                    float sx = 0.0f, sy = 0.0f, sz = 0.0f;
                    const ObjectGuid speakerObjectGuid(tracked.speakerGuid);
                    if (Player* speakerPlayer = ObjectAccessor::FindPlayer(speakerObjectGuid)) {
                        if (speakerPlayer->IsInWorld() &&
                            speakerPlayer->GetMapId() == listenerMapId &&
                            speakerPlayer->GetInstanceId() == listenerInstanceId) {
                            sx = speakerPlayer->GetPositionX();
                            sy = speakerPlayer->GetPositionY();
                            sz = speakerPlayer->GetPositionZ();
                            if (tracked.speakerName.empty()) {
                                tracked.speakerName = speakerPlayer->GetName();
                            }
                            speakerOk = true;
                        }
                    } else if (!speakerObjectGuid.IsPlayer() && listenerMap) {
                        if (Creature* speakerCreature = listenerMap->GetCreature(speakerObjectGuid)) {
                            if (speakerCreature->IsInWorld() &&
                                speakerCreature->GetMapId() == listenerMapId &&
                                speakerCreature->GetInstanceId() == listenerInstanceId) {
                                sx = speakerCreature->GetPositionX();
                                sy = speakerCreature->GetPositionY();
                                sz = speakerCreature->GetPositionZ();
                                if (tracked.speakerName.empty()) {
                                    tracked.speakerName = speakerCreature->GetName();
                                }
                                speakerOk = true;
                            }
                        }
                    }
                    if (!speakerOk) {
                        drop = true;
                    } else {
                        const double dx = static_cast<double>(sx) - static_cast<double>(lx);
                        const double dy = static_cast<double>(sy) - static_cast<double>(ly);
                        const double dz = static_cast<double>(sz) - static_cast<double>(lz);
                        double distYd = std::sqrt(dx * dx + dy * dy + dz * dz);
                        const double worldAngle = std::atan2(dy, dx);
                        const double rel = WrapSpatialAnglePi(worldAngle - listenerOrientation);
                        const double bearingRad = stereoPan ? WrapSpatialAnglePi(-rel) : 0.0;
                        if (!std::isfinite(distYd) || !std::isfinite(bearingRad)) {
                            drop = true;
                        } else {
                            if (tracked.isYell && yellMaxRange > 0.0 && maxRange >= minRange) {
                                double t = distYd / yellMaxRange;
                                if (t < 0.0) t = 0.0;
                                if (t > 1.0) t = 1.0;
                                const double yellFloorMax = std::max(minRange, maxRange - 2.0);
                                distYd = minRange + t * (yellFloorMax - minRange);
                            }
                            if (distYd < 0.0) distYd = 0.0;
                            if (distYd > 100.0) distYd = 100.0;
                            if (tracked.lastSentMs == 0 || tracked.lastDistYards < 0.0f) {
                                needSend = true;
                            } else {
                                const double moved = std::fabs(
                                    distYd - static_cast<double>(tracked.lastDistYards));
                                const double rotated = std::fabs(WrapSpatialAnglePi(
                                    bearingRad - static_cast<double>(tracked.lastBearingRad)));
                                const std::uint64_t elapsed = (nowMs >= tracked.lastSentMs)
                                    ? (nowMs - tracked.lastSentMs)
                                    : kSpatialKeepaliveMs;
                                if (moved >= kSpatialMoveYardsThreshold ||
                                    rotated >= kSpatialRotateRadThreshold ||
                                    elapsed >= kSpatialKeepaliveMs) {
                                    needSend = true;
                                }
                            }
                            if (needSend) {
                                double bearingWire = bearingRad;
                                if (std::fabs(bearingWire) < 0.005) bearingWire = 0.0;
                                frame = FormatSpatialFrame(routeId, distYd, bearingWire);
                                nextDist = static_cast<float>(distYd);
                                nextBearing = static_cast<float>(bearingRad);
                            }
                        }
                    }
                }
                if (drop) {
                    PendingSpatialFrame pf;
                    pf.listenerGuid = listenerGuid;
                    pf.frame = FormatSpatialDropFrame(routeId);
                    out.push_back(pf);
                } else if (needSend) {
                    if (listenerSpeakingIndCapable && !tracked.talkerMetaSent &&
                        !tracked.speakerName.empty()) {
                        const std::string talkerFrame = FormatTalkerFrame(
                            routeId, tracked.speakerGuid, tracked.speakerName);
                        if (!talkerFrame.empty()) {
                            PendingSpatialFrame talkerPf;
                            talkerPf.listenerGuid = listenerGuid;
                            talkerPf.frame = talkerFrame;
                            out.push_back(talkerPf);
                            tracked.talkerMetaSent = true;
                        }
                    }
                    PendingSpatialFrame pf;
                    pf.listenerGuid = listenerGuid;
                    pf.frame = frame;
                    out.push_back(pf);
                    tracked.lastDistYards = nextDist;
                    tracked.lastBearingRad = nextBearing;
                    tracked.lastSentMs = nowMs;
                }
                if (drop) {
                    rit = routes.erase(rit);
                } else {
                    ++rit;
                }
            }
            if (routes.empty()) {
                lit = m_activeSpatialSpeakers.erase(lit);
            } else {
                ++lit;
            }
        }
        }
    }
    if (!expiredCandidates.empty() && offload) {
        static const std::uint64_t kSpatialActiveGraceMs = 4000ULL;
        std::vector<std::pair<std::uint64_t, std::uint64_t> > keepAlive;
        std::vector<std::pair<std::uint64_t, std::uint64_t> > toDrop;
        keepAlive.reserve(expiredCandidates.size());
        toDrop.reserve(expiredCandidates.size());
        for (std::size_t i = 0; i < expiredCandidates.size(); ++i) {
            const std::uint64_t listenerGuid = expiredCandidates[i].first;
            const std::uint64_t routeId = expiredCandidates[i].second;
            if (offload->HasActiveOrRecentStream(listenerGuid, routeId, nowMs, kSpatialActiveGraceMs)) {
                keepAlive.push_back(expiredCandidates[i]);
            } else {
                toDrop.push_back(expiredCandidates[i]);
            }
        }
        if (!keepAlive.empty() || !toDrop.empty()) {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            for (std::size_t i = 0; i < keepAlive.size(); ++i) {
                std::unordered_map<std::uint64_t,
                    std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> >::iterator lit =
                        m_activeSpatialSpeakers.find(keepAlive[i].first);
                if (lit == m_activeSpatialSpeakers.end()) continue;
                std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator rit =
                    lit->second.find(keepAlive[i].second);
                if (rit == lit->second.end()) continue;
                rit->second.expiresAtMs = std::max(rit->second.expiresAtMs, nowMs + kSpatialActiveGraceMs);
            }
            for (std::size_t i = 0; i < toDrop.size(); ++i) {
                std::unordered_map<std::uint64_t,
                    std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> >::iterator lit =
                        m_activeSpatialSpeakers.find(toDrop[i].first);
                if (lit == m_activeSpatialSpeakers.end()) continue;
                std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::iterator rit =
                    lit->second.find(toDrop[i].second);
                if (rit == lit->second.end()) continue;
                // Re-check deadline in case a new utterance extended it while unlocked.
                if (nowMs < rit->second.expiresAtMs) continue;
                PendingSpatialFrame pf;
                pf.listenerGuid = toDrop[i].first;
                pf.frame = FormatSpatialDropFrame(toDrop[i].second);
                out.push_back(pf);
                lit->second.erase(rit);
                if (lit->second.empty()) {
                    m_activeSpatialSpeakers.erase(lit);
                }
            }
        }
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
        Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(out[i].listenerGuid));
        if (!listener) continue;
        SendFrameToPlayer(listener, out[i].frame);
    }
}

void VoiceIntegrationModule::FlushPendingSpeakingIndicators() {
    std::vector<PendingSpeakingIndicator> pending;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (!m_speakingIndicatorsEnabled) {
            m_pendingSpeakingFrames.clear();
            return;
        }
        if (m_pendingSpeakingFrames.empty()) return;
        pending.swap(m_pendingSpeakingFrames);
    }
    for (std::size_t i = 0; i < pending.size(); ++i) {
        const PendingSpeakingIndicator& item = pending[i];
        Player* listener = ObjectAccessor::FindPlayer(ObjectGuid(item.listenerGuid));
        if (!listener) continue;
        WorldSession* session = listener->GetSession();
        if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
            !listener->IsInWorld() || session->GetPlayer() != listener) {
            continue;
        }
        std::string speakerName = item.speakerName;
        if (speakerName.empty() && item.speakerGuid != 0) {
            const ObjectGuid speakerObjGuid(item.speakerGuid);
            if (Player* speakerPlayer = ObjectAccessor::FindPlayer(speakerObjGuid)) {
                speakerName = speakerPlayer->GetName();
            } else if (!speakerObjGuid.IsPlayer()) {
                if (Map* listenerMap = listener->FindMap()) {
                    if (Creature* speakerCreature = listenerMap->GetCreature(speakerObjGuid)) {
                        speakerName = speakerCreature->GetName();
                    }
                }
            }
        }
        const std::string frame = FormatSpeakingFrame(item.speakerGuid, item.ttlMs, speakerName);
        if (!frame.empty()) {
            SendFrameToPlayer(listener, frame);
        }
    }
}

bool VoiceIntegrationModule::SendFrameToPlayer(Player* player, const std::string& frame) {
    if (!player || frame.empty()) return false;
    if (frame.size() + 4 > kMaxAddonFrameBytes) return false;
    WorldSession* session = player->GetSession();
    if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
        session->GetPlayer() != player) {
        return false;
    }
    player->SendAddonMessage(kAddonPrefix, frame);
    return true;
}

bool VoiceIntegrationModule::SendCapsToPlayer(Player* player) {
    if (!player) return false;
    std::uint32_t accountId = 0;
    if (WorldSession* session = player->GetSession()) accountId = session->GetAccountId();
    std::string frame;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        bool optedIn = false;
        std::unordered_map<std::uint32_t, AccountConsentState>::const_iterator it =
            m_accountConsent.find(accountId);
        if (it != m_accountConsent.end()) optedIn = it->second.cloudAudioOptIn;
        if (!EncodeServerCapsFrame(m_policyPreset, ComputePolicyFlagsLocked(optedIn),
                                   m_catalogVersion, m_cloudOptInRequired, frame)) {
            return false;
        }
    }
    const bool sent = SendFrameToPlayer(player, frame);
    if (m_debugLogging && player->GetSession() && !player->GetSession()->IsHeadless()) {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                 "[mod-twow-voice-integration][DBG] SendCapsToPlayer guid=%llu account=%u sent=%d frame=%s",
                 static_cast<unsigned long long>(player->GetObjectGuid().GetRawValue()),
                 static_cast<unsigned>(accountId),
                 sent ? 1 : 0,
                 frame.c_str());
    }
    return sent;
}

bool VoiceIntegrationModule::SendVoicePrefsAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const float hardCapMax = std::max(8.0f, std::min(100.0f,
            std::max(m_spatialMaxRangeYards, m_spatialYellMaxRangeYards)));
        const float defMin = std::max(1.0f, std::min(hardCapMax, m_spatialMinRangeYards));
        const float defMax = std::max(8.0f, std::min(hardCapMax, m_spatialMaxRangeYards));
        const float defHear = ClampBotsHearRadius(m_botsHearRadius);
        const bool defPan = m_spatialStereoPan;
        const bool defParty = m_spatialIncludeParty;

        float appMin = defMin;
        float appMax = defMax;
        float appHear = defHear;
        bool appPan = defPan;
        bool appParty = defParty;
        std::unordered_map<std::uint64_t, PlayerVoicePrefs>::const_iterator pit =
            m_playerVoicePrefs.find(playerGuid);
        if (pit != m_playerVoicePrefs.end()) {
            appMax = std::max(8.0f, std::min(hardCapMax, pit->second.maxRangeYards));
            appMin = std::max(1.0f, std::min(appMax, pit->second.minRangeYards));
            appHear = std::max(1.0f, std::min(hardCapMax, pit->second.botsHearRadiusYards));
            appPan = defPan && pit->second.stereoPan;
            appParty = pit->second.includeParty;
        }
        auto toInt = [](float v) -> int {
            if (!std::isfinite(v) || v < 0.0f) return 0;
            return static_cast<int>(v + 0.5f);
        };
        oss << "V1|VOICE_PREFS_ACK|"
            << toInt(appMin) << "|" << toInt(appMax) << "|" << toInt(appHear) << "|"
            << (appPan ? 1 : 0) << "|" << (appParty ? 1 : 0) << "|"
            << toInt(defMin) << "|" << toInt(defMax) << "|" << toInt(defHear) << "|"
            << (defPan ? 1 : 0) << "|" << (defParty ? 1 : 0) << "|"
            << toInt(hardCapMax);
    }
    return SendFrameToPlayer(player, oss.str());
}

bool VoiceIntegrationModule::SendSttLangAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const bool allowAuto =
            m_offloadConfig.sttAllowAutoDetect &&
            !IsEnglishOnlySttModelVariant(m_offloadConfig.sttModelVariant);
        std::string primary = SanitizeSttLanguageCode(m_offloadConfig.sttLanguage);
        if (primary.empty()) primary = "en";
        const std::string secondary = SanitizeSttLanguageCode(m_offloadConfig.sttSecondaryLanguage);
        std::uint8_t requestedMode = 0u;
        std::unordered_map<std::uint64_t, std::uint8_t>::const_iterator it =
            m_playerSttLangModes.find(playerGuid);
        if (it != m_playerSttLangModes.end()) requestedMode = it->second;
        const std::uint8_t effectiveMode = ComputeEffectiveSttLangMode(
            requestedMode, primary, secondary, allowAuto);
        const char* modeStr = (effectiveMode == 1u)
            ? "pair"
            : ((effectiveMode == 2u) ? "auto" : "primary");
        const std::string secondaryWire = secondary.empty() ? std::string("none") : secondary;
        oss << "V1|STT_LANG_ACK|" << modeStr
            << "|" << primary
            << "|" << secondaryWire
            << "|" << (allowAuto ? 1 : 0);
    }
    return SendFrameToPlayer(player, oss.str());
}

bool VoiceIntegrationModule::SendPartyVoiceAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const bool serverDefault = m_partyVoiceEnabled;
        const bool effective = IsPartyVoiceEnabledForListenerLocked(playerGuid);
        oss << "V1|PARTY_VOICE_ACK|"
            << (effective ? 1 : 0) << "|"
            << (serverDefault ? 1 : 0);
    }
    return SendFrameToPlayer(player, oss.str());
}

bool VoiceIntegrationModule::SendSelfVoiceAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const bool serverDefault = m_selfVoiceEnabled;
        const bool effective = IsSelfVoiceEnabledForListenerLocked(playerGuid);
        oss << "V1|SELF_VOICE_ACK|"
            << (effective ? 1 : 0) << "|"
            << (serverDefault ? 1 : 0);
    }
    return SendFrameToPlayer(player, oss.str());
}

bool VoiceIntegrationModule::SendProxHumanAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const bool forcedGlobal = m_forceHumanVoices;
        const bool serverDefault = m_proximityHumanVoicesDefault;
        const bool effective = forcedGlobal || IsProxHumanVoicesEnabledForListenerLocked(playerGuid);
        oss << "V1|PROX_HUMAN_ACK|"
            << (effective ? 1 : 0) << "|"
            << (serverDefault ? 1 : 0) << "|"
            << (forcedGlobal ? 1 : 0);
    }
    return SendFrameToPlayer(player, oss.str());
}

bool VoiceIntegrationModule::SendVoiceProfileAckToPlayer(Player* player) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    std::string effective = "auto";
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        const std::string vitsKey = GetVitsProfileOverrideForListenerLocked(playerGuid);
        if (!vitsKey.empty()) {
            effective = vitsKey;
        }
    }
    return SendFrameToPlayer(player, std::string("V1|VOICE_PROFILE_ACK|") + effective);
}

bool VoiceIntegrationModule::SendCancelToPlayer(Player* player, const std::string& reason) {
    if (!player) return false;
    const std::string target = FormatGuidToken(player->GetObjectGuid().GetRawValue());
    std::string frame;
    if (!EncodeVoiceCancelFrame(target, reason, frame)) return false;
    const bool sent = SendFrameToPlayer(player, frame);
    if (m_debugLogging && player->GetSession() && !player->GetSession()->IsHeadless()) {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                 "[mod-twow-voice-integration][DBG] SendCancelToPlayer guid=%llu sent=%d reason=%s",
                 static_cast<unsigned long long>(player->GetObjectGuid().GetRawValue()),
                 sent ? 1 : 0,
                 reason.c_str());
    }
    return sent;
}

void VoiceIntegrationModule::LoadAccountConsentFromDb(std::uint32_t accountId) {
    if (accountId == 0) return;
    bool found = false;
    bool optedIn = false;
    std::string disclosureVersion;
    if (CharacterDatabase) {
        std::unique_ptr<QueryResult> result = CharacterDatabase.PQuery(
            "SELECT `cloud_audio_opt_in`, `disclosure_version` FROM `twow_voice_account_prefs` "
            "WHERE `account_id` = %u LIMIT 1", accountId);
        if (result && result->GetRowCount() > 0) {
            Field* fields = result->Fetch();
            if (fields) {
                found = true;
                optedIn = fields[0].GetUInt32() != 0;
                disclosureVersion = fields[1].GetCppString();
            }
        }
    }
    std::lock_guard<std::mutex> lock(m_stateMutex);
    if (found) {
        if (disclosureVersion.size() > 32) disclosureVersion.resize(32);
        AccountConsentState state;
        state.cloudAudioOptIn = optedIn;
        state.disclosureVersion = optedIn ? disclosureVersion : std::string();
        m_accountConsent[accountId] = state;
    } else if (m_accountConsent.find(accountId) == m_accountConsent.end()) {
        m_accountConsent[accountId] = AccountConsentState();
    }
}

void VoiceIntegrationModule::PersistAccountConsent(std::uint32_t accountId,
                                                   bool optedIn,
                                                   const std::string& disclosureVersion) {
    if (accountId == 0 || !CharacterDatabase) return;
    if (optedIn) {
        std::string version = disclosureVersion;
        if (version.size() > 32) version.resize(32);
        const std::string escaped = EscapeSqlLiteral(version);
        CharacterDatabase.PExecute(
            "INSERT INTO `twow_voice_account_prefs` (`account_id`, `cloud_audio_opt_in`, `disclosure_version`, `opted_in_at`) "
            "VALUES (%u, 1, '%s', NOW()) ON DUPLICATE KEY UPDATE `cloud_audio_opt_in` = 1, "
            "`disclosure_version` = '%s', `opted_in_at` = NOW()",
            accountId, escaped.c_str(), escaped.c_str());
    } else {
        CharacterDatabase.PExecute(
            "INSERT INTO `twow_voice_account_prefs` (`account_id`, `cloud_audio_opt_in`, `disclosure_version`, `opted_in_at`) "
            "VALUES (%u, 0, '', NULL) ON DUPLICATE KEY UPDATE `cloud_audio_opt_in` = 0, "
            "`disclosure_version` = '', `opted_in_at` = NULL",
            accountId);
    }
}

void VoiceIntegrationModule::LoadSpeakerProfilesFromDb() {
    if (!CharacterDatabase) return;
    std::unique_ptr<QueryResult> result = CharacterDatabase.Query(
        "SELECT `speaker_key`, `slot_id`, `variant_id`, `catalog_version` "
        "FROM `twow_voice_speaker_profiles`");
    if (!result) {
        std::unique_ptr<QueryResult> probe = CharacterDatabase.Query(
            "SELECT COUNT(`speaker_key`), COUNT(`slot_id`), COUNT(`variant_id`), COUNT(`catalog_version`) "
            "FROM `twow_voice_speaker_profiles`");
        if (!probe) {
            sLog.outError("[mod-twow-voice-integration] twow_voice_speaker_profiles unavailable; using in-memory speaker voice pins.");
            return;
        }
    }

    std::vector<SpeakerVoiceProfile> profiles;
    if (result && result->GetRowCount() > 0) {
        do {
            Field* fields = result->Fetch();
            if (!fields) break;
            SpeakerVoiceProfile p;
            p.speakerKey = fields[0].GetCppString();
            p.slotId = fields[1].GetCppString();
            p.variantId = static_cast<std::uint8_t>(fields[2].GetUInt32());
            p.catalogVersion = static_cast<std::uint16_t>(fields[3].GetUInt32());
            profiles.push_back(p);
        } while (result->NextRow());
    }
    m_engine.LoadSpeakerProfiles(profiles);

    // Ensure every existing character/bot has a permanent SQL-backed voice matching its race & gender.
    std::unique_ptr<QueryResult> charsResult = CharacterDatabase.Query(
        "SELECT `guid`, `race`, `gender` FROM `characters`");
    if (charsResult && charsResult->GetRowCount() > 0) {
        do {
            Field* fields = charsResult->Fetch();
            if (!fields) break;
            const std::uint32_t lowGuid = fields[0].GetUInt32();
            if (lowGuid == 0) continue;
            const std::uint8_t raceId = static_cast<std::uint8_t>(fields[1].GetUInt32());
            const std::uint8_t gender = static_cast<std::uint8_t>(fields[2].GetUInt32());
            m_engine.EnsureSpeakerProfile(
                "player:" + std::to_string(lowGuid),
                static_cast<std::uint64_t>(lowGuid),
                raceId,
                gender,
                true);
        } while (charsResult->NextRow());
    }
    FlushPendingSpeakerProfileSaves(2500);
    sLog.outString("[mod-twow-voice-integration] Loaded %u persistent speaker voice profiles from SQL.",
        static_cast<unsigned>(m_engine.SpeakerProfileCount()));
}

void VoiceIntegrationModule::FlushPendingSpeakerProfileSaves(std::size_t maxItems) {
    if (!CharacterDatabase) return;
    const std::vector<SpeakerVoiceProfile> saves =
        m_engine.DequeuePendingSpeakerProfileSaves(maxItems);
    for (std::size_t i = 0; i < saves.size(); ++i) {
        const SpeakerVoiceProfile& p = saves[i];
        if (p.speakerKey.empty() || !IsSafeSpeakerSlotId(p.slotId)) continue;
        const std::string escapedKey = EscapeSqlLiteral(p.speakerKey);
        const std::string escapedSlot = EscapeSqlLiteral(p.slotId);
        CharacterDatabase.PExecute(
            "INSERT IGNORE INTO `twow_voice_speaker_profiles` "
            "(`speaker_key`, `slot_id`, `variant_id`, `catalog_version`) "
            "VALUES ('%s', '%s', %u, %u)",
            escapedKey.c_str(),
            escapedSlot.c_str(),
            static_cast<unsigned>(p.variantId % 3u),
            static_cast<unsigned>(p.catalogVersion == 0 ? 1u : p.catalogVersion));
    }
}

void VoiceIntegrationModule::RefreshOnlinePlayersPolicy(bool sendCaps, bool sendOverrideCancel) {
    if (!sendCaps && !sendOverrideCancel) return;
    World::SessionMap sessions = sWorld.GetAllSessions();
    for (World::SessionMap::const_iterator it = sessions.begin(); it != sessions.end(); ++it) {
        WorldSession* session = it->second;
        if (!session || session->IsHeadless()) continue;
        Player* player = session->GetPlayer();
        if (!player || session->GetPlayer() != player) continue;
        if (sendOverrideCancel) SendCancelToPlayer(player, "policy_override");
        if (sendCaps) SendCapsToPlayer(player);
    }
}

void VoiceIntegrationModule::Initialize() {
    if (m_initialized) return;
    ModuleRuntimeConfig cfg = LoadModuleConfig();
    std::shared_ptr<CloudAudioAdapter> cloud =
        std::make_shared<CloudAudioAdapter>(cfg.cloud, CreateDefaultCloudAudioProvider());
    std::shared_ptr<ServerAudioPipeline> offload = std::make_shared<ServerAudioPipeline>();
    offload->Configure(cfg.offload);
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_enabled = cfg.enabled;
        m_commandModeEnabled = cfg.commandModeEnabled;
        m_debugLogging = cfg.debugLogging;
        m_policyPreset = cfg.cloud.preset;
        m_cloudOptInRequired = cfg.cloud.cloudAudioOptInRequired;
        m_worldChatAudioEnabled = cfg.worldChatAudioEnabled;
        m_sayVoiceEnabled = cfg.sayVoiceEnabled;
        m_partyVoiceEnabled = cfg.partyVoiceEnabled;
        m_selfVoiceEnabled = cfg.selfVoiceEnabled;
        m_forceHumanVoices = cfg.forceHumanVoices;
        m_proximityHumanVoicesDefault = cfg.proximityHumanVoicesDefault;
        m_yellVoiceEnabled = cfg.yellVoiceEnabled;
        m_whisperVoiceEnabled = cfg.whisperVoiceEnabled;
        m_raidVoiceEnabled = cfg.raidVoiceEnabled;
        m_guildVoiceEnabled = cfg.guildVoiceEnabled;
        m_officerVoiceEnabled = cfg.officerVoiceEnabled;
        m_npcSayVoiceEnabled = cfg.npcSayVoiceEnabled;
        m_npcYellVoiceEnabled = cfg.npcYellVoiceEnabled;
        m_sttAutoAllChannels = cfg.sttAutoAllChannels;
        m_allowBotVoice = cfg.allowBotVoice;
        m_botsHearRadius = cfg.botsHearRadius;
        m_serverOffloadEnabled = cfg.offload.enabled;
        m_ttsBackend = cfg.offload.ttsBackend;
        m_sttBackend = cfg.offload.sttBackend;
        m_offloadConfig = cfg.offload;
        m_standaloneEnabled = cfg.standalone.enabled;
        m_standaloneMediaBindHost = cfg.standalone.mediaBindHost;
        m_standaloneMediaBindPort = cfg.standalone.mediaBindPort;
        m_standaloneAdvertiseHost = cfg.standalone.advertiseHost;
        m_standaloneTicketBindHost = cfg.standalone.ticketBindHost;
        m_standaloneTicketBindPort = cfg.standalone.ticketBindPort;
        m_standaloneInitAttempted = false;
        m_spatialAudioEnabled = cfg.spatialAudioEnabled;
        m_spatialStereoPan = cfg.spatialStereoPan;
        m_spatialMinRangeYards = cfg.spatialMinRangeYards;
        m_spatialMaxRangeYards = cfg.spatialMaxRangeYards;
        m_spatialYellMaxRangeYards = cfg.spatialYellMaxRangeYards;
        m_spatialUpdateMs = cfg.spatialUpdateMs;
        m_spatialIncludeParty = cfg.spatialIncludeParty;
        m_speakingIndicatorsEnabled = cfg.speakingIndicatorsEnabled;
        m_maxConcurrentVoices = cfg.offload.allowMultiVoice ? cfg.offload.maxConcurrentVoices : 1u;
        m_multiVoice2dParty = cfg.multiVoice2dParty;
        m_soundOnlyAckTimeoutMs = cfg.soundOnlyAckTimeoutMs;
        m_lastSpatialUpdateMs = 0;
        m_playerSpatialTtsCapable.clear();
        m_playerSpeakingIndCapable.clear();
        m_playerPartyVoiceEnabled.clear();
        m_playerSelfVoiceEnabled.clear();
        m_playerProxHumanVoices.clear();
        m_playerVitsProfile.clear();
        m_pendingSpeakingFrames.clear();
        m_activeSpatialSpeakers.clear();
        m_disclosureVersion = cfg.cloud.disclosureVersion;
        m_catalogVersion = cfg.catalogVersion;
        m_policyFlagsBase = ComputeBasePolicyFlags(cfg.enabled, cfg.serverOverridesClient,
                                                   cfg.proximityEnabled, cfg.worldChatAudioEnabled,
                                                   cfg.commandModeEnabled);
        m_cloud = cloud;
        m_serverAudio = offload;
        m_initialized = true;
    }
    offload->SetCloudHandlers(
        [this](const ServerTtsJobRequest& req) -> bool {
            if (req.listenerGuids.empty()) return false;
            CloudAudioRequest cloudReq;
            cloudReq.requesterGuid = req.listenerGuids.front();
            cloudReq.kind = CloudAudioJobKind::Tts;
            cloudReq.text = req.text;
            cloudReq.responseFormat = "pcm";
            std::uint64_t cid = 0;
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                cid = ++m_nextOffloadCloudId;
                if (cid == 0) cid = ++m_nextOffloadCloudId;
                PendingCloudOffloadJob job;
                job.isTts = true;
                job.cacheKey = req.voiceKey + "|" + req.lang + "|" + req.text;
                job.listeners = req.listenerGuids;
                job.cacheEligible = req.cacheEligible;
                job.playerGuid = req.listenerGuids.front();
                job.spatialRouteId = req.spatialRouteId;
                m_pendingCloudOffload[cid] = job;
            }
            cloudReq.requestId = cid;
            std::string detail;
            if (SubmitCloudAudioJob(cloudReq, &detail) != VoiceError::Ok) {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                m_pendingCloudOffload.erase(cid);
                return false;
            }
            return true;
        },
        [this](std::uint64_t playerGuid, const std::string& wavBytes) -> bool {
            CloudAudioRequest cloudReq;
            cloudReq.requesterGuid = playerGuid;
            cloudReq.kind = CloudAudioJobKind::Stt;
            cloudReq.audioBytes = wavBytes;
            cloudReq.audioFilename = "ptt.wav";
            cloudReq.audioContentType = "audio/wav";
            std::uint64_t cid = 0;
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                cid = ++m_nextOffloadCloudId;
                if (cid == 0) cid = ++m_nextOffloadCloudId;
                PendingCloudOffloadJob job;
                job.isTts = false;
                job.playerGuid = playerGuid;
                m_pendingCloudOffload[cid] = job;
            }
            cloudReq.requestId = cid;
            std::string detail;
            if (SubmitCloudAudioJob(cloudReq, &detail) != VoiceError::Ok) {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                m_pendingCloudOffload.erase(cid);
                return false;
            }
            return true;
        });
    m_router.SetAllowCommandsInCombat(cfg.allowCommandsInCombat);
    m_router.SetCommandCooldownMs(cfg.commandCooldownMs);
    m_engine.Configure(cfg.engine);
    if (cfg.enabled) LoadSpeakerProfilesFromDb();
    if (cfg.enabled && cfg.cloud.preset != VoicePreset::Hybrid) cloud->Start();
    if (cfg.enabled && cfg.offload.enabled) {
        offload->SetDebugLogger([](const std::string& msg) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][OffloadDBG] %s", msg.c_str());
        });
        offload->Start();
        ServerAudioBus::Instance().RegisterSttReceiver(
            [this, offload](std::uint64_t playerGuid, std::uint64_t seq,
                            const std::uint8_t* opus, std::size_t opusLen, bool isEos) {
                if (m_debugLogging && (isEos || seq <= 3u)) {
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[mod-twow-voice-integration][DBG] SttRx guid=%llu seq=%llu bytes=%u eos=%d",
                             static_cast<unsigned long long>(playerGuid),
                             static_cast<unsigned long long>(seq),
                             static_cast<unsigned>(opusLen),
                             isEos ? 1 : 0);
                }
                offload->OnClientSttOpus(playerGuid, seq, opus, opusLen, isEos);
            });
    }
    ServerAudioBus::Instance().RegisterAvReplyListenerSink(
        [this](const VoiceReplyRecipientEvent& evt) -> bool {
            return HandleAvReplyForListener(evt);
        });

    sLog.outString("[mod-twow-voice-integration] initialized: enabled=%d commandMode=%d addonTap=%d offload=%d sttAutoAll=%d allowBotVoice=%d botsHearRadius=%.1f forceHuman=%d proxHuman=%d debug=%d preset=%u dailySpendCapUsd=%.2f",
        cfg.enabled ? 1 : 0,
        cfg.commandModeEnabled ? 1 : 0,
        cfg.engine.tapEnabled ? 1 : 0,
        cfg.offload.enabled ? 1 : 0,
        cfg.sttAutoAllChannels ? 1 : 0,
        cfg.allowBotVoice ? 1 : 0,
        static_cast<double>(cfg.botsHearRadius),
        cfg.forceHumanVoices ? 1 : 0,
        cfg.proximityHumanVoicesDefault ? 1 : 0,
        cfg.debugLogging ? 1 : 0,
        static_cast<unsigned>(cfg.cloud.preset),
        cfg.cloud.dailySpendCapUsd);
}

void VoiceIntegrationModule::Reload() {
    ModuleRuntimeConfig cfg = LoadModuleConfig();
    const std::uint32_t newBaseFlags = ComputeBasePolicyFlags(
        cfg.enabled, cfg.serverOverridesClient, cfg.proximityEnabled,
        cfg.worldChatAudioEnabled, cfg.commandModeEnabled);
    const bool shouldStopCloud = !cfg.enabled || cfg.cloud.preset == VoicePreset::Hybrid;
    bool policyChanged = false;
    bool voiceModePolicyChanged = false;
    bool partyVoicePolicyChanged = false;
    bool selfVoicePolicyChanged = false;
    bool proxHumanPolicyChanged = false;
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    std::uint64_t standaloneBusToken = 0;
    ServerOffloadConfig oldOffloadConfig;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        oldOffloadConfig = m_offloadConfig;
        const std::string oldMediaBindHost = m_standaloneMediaBindHost;
        const std::uint16_t oldMediaBindPort = m_standaloneMediaBindPort;
        const std::string oldAdvertiseHost = m_standaloneAdvertiseHost;
        const std::string oldTicketBindHost = m_standaloneTicketBindHost;
        const std::uint16_t oldTicketBindPort = m_standaloneTicketBindPort;
        voiceModePolicyChanged =
            (m_enabled != cfg.enabled) ||
            (m_allowBotVoice != cfg.allowBotVoice) ||
            (m_botsHearRadius != cfg.botsHearRadius) ||
            (m_serverOffloadEnabled != cfg.offload.enabled) ||
            (m_ttsBackend != cfg.offload.ttsBackend) ||
            (m_sttBackend != cfg.offload.sttBackend);
        partyVoicePolicyChanged = (m_partyVoiceEnabled != cfg.partyVoiceEnabled);
        selfVoicePolicyChanged = (m_selfVoiceEnabled != cfg.selfVoiceEnabled);
        proxHumanPolicyChanged =
            (m_forceHumanVoices != cfg.forceHumanVoices) ||
            (m_proximityHumanVoicesDefault != cfg.proximityHumanVoicesDefault);
        policyChanged = (m_enabled != cfg.enabled) ||
                        (m_commandModeEnabled != cfg.commandModeEnabled) ||
                        (m_policyPreset != cfg.cloud.preset) ||
                        (m_policyFlagsBase != newBaseFlags) ||
                        (m_worldChatAudioEnabled != cfg.worldChatAudioEnabled) ||
                        (m_sttAutoAllChannels != cfg.sttAutoAllChannels) ||
                        (m_allowBotVoice != cfg.allowBotVoice) ||
                        (m_serverOffloadEnabled != cfg.offload.enabled) ||
                        (m_ttsBackend != cfg.offload.ttsBackend) ||
                        (m_sttBackend != cfg.offload.sttBackend) ||
                        (m_cloudOptInRequired != cfg.cloud.cloudAudioOptInRequired) ||
                        (m_disclosureVersion != cfg.cloud.disclosureVersion) ||
                        (m_catalogVersion != cfg.catalogVersion);
        m_enabled = cfg.enabled;
        m_commandModeEnabled = cfg.commandModeEnabled;
        m_policyPreset = cfg.cloud.preset;
        m_cloudOptInRequired = cfg.cloud.cloudAudioOptInRequired;
        m_worldChatAudioEnabled = cfg.worldChatAudioEnabled;
        m_sayVoiceEnabled = cfg.sayVoiceEnabled;
        m_partyVoiceEnabled = cfg.partyVoiceEnabled;
        m_selfVoiceEnabled = cfg.selfVoiceEnabled;
        m_forceHumanVoices = cfg.forceHumanVoices;
        m_proximityHumanVoicesDefault = cfg.proximityHumanVoicesDefault;
        m_yellVoiceEnabled = cfg.yellVoiceEnabled;
        m_whisperVoiceEnabled = cfg.whisperVoiceEnabled;
        m_raidVoiceEnabled = cfg.raidVoiceEnabled;
        m_guildVoiceEnabled = cfg.guildVoiceEnabled;
        m_officerVoiceEnabled = cfg.officerVoiceEnabled;
        m_npcSayVoiceEnabled = cfg.npcSayVoiceEnabled;
        m_npcYellVoiceEnabled = cfg.npcYellVoiceEnabled;
        m_sttAutoAllChannels = cfg.sttAutoAllChannels;
        m_allowBotVoice = cfg.allowBotVoice;
        m_botsHearRadius = cfg.botsHearRadius;
        m_serverOffloadEnabled = cfg.offload.enabled;
        m_ttsBackend = cfg.offload.ttsBackend;
        m_sttBackend = cfg.offload.sttBackend;
        m_offloadConfig = cfg.offload;
        m_standaloneEnabled = cfg.standalone.enabled;
        m_standaloneMediaBindHost = cfg.standalone.mediaBindHost;
        m_standaloneMediaBindPort = cfg.standalone.mediaBindPort;
        m_standaloneAdvertiseHost = cfg.standalone.advertiseHost;
        m_standaloneTicketBindHost = cfg.standalone.ticketBindHost;
        m_standaloneTicketBindPort = cfg.standalone.ticketBindPort;
        m_standaloneInitAttempted = false;
        m_spatialAudioEnabled = cfg.spatialAudioEnabled;
        m_spatialStereoPan = cfg.spatialStereoPan;
        m_spatialMinRangeYards = cfg.spatialMinRangeYards;
        m_spatialMaxRangeYards = cfg.spatialMaxRangeYards;
        m_spatialYellMaxRangeYards = cfg.spatialYellMaxRangeYards;
        m_spatialUpdateMs = cfg.spatialUpdateMs;
        m_spatialIncludeParty = cfg.spatialIncludeParty;
        m_speakingIndicatorsEnabled = cfg.speakingIndicatorsEnabled;
        m_maxConcurrentVoices = cfg.offload.allowMultiVoice ? cfg.offload.maxConcurrentVoices : 1u;
        m_multiVoice2dParty = cfg.multiVoice2dParty;
        m_soundOnlyAckTimeoutMs = cfg.soundOnlyAckTimeoutMs;
        m_lastSpatialUpdateMs = 0;
        const bool standaloneConfigChanged =
            oldMediaBindHost != cfg.standalone.mediaBindHost ||
            oldMediaBindPort != cfg.standalone.mediaBindPort ||
            oldAdvertiseHost != cfg.standalone.advertiseHost ||
            oldTicketBindHost != cfg.standalone.ticketBindHost ||
            oldTicketBindPort != cfg.standalone.ticketBindPort;
        if (m_standaloneRelay &&
            (!cfg.enabled || !cfg.offload.enabled || !cfg.standalone.enabled || standaloneConfigChanged)) {
            standalone = m_standaloneRelay;
            standaloneBusToken = m_standaloneBusToken;
            m_standaloneRelay.reset();
            m_standaloneBusToken = 0;
        }
        m_debugLogging = cfg.debugLogging;
        m_disclosureVersion = cfg.cloud.disclosureVersion;
        m_catalogVersion = cfg.catalogVersion;
        m_policyFlagsBase = newBaseFlags;
        if (!m_cloud) {
            m_cloud = std::make_shared<CloudAudioAdapter>(cfg.cloud, CreateDefaultCloudAudioProvider());
        }
        cloud = m_cloud;
        offload = m_serverAudio;
    }
    if (standaloneBusToken != 0) ServerAudioBus::Instance().ReleaseTtsSender(standaloneBusToken);
    if (standalone) standalone->Stop();
    const bool offloadConfigChanged = !ServerOffloadConfigEquals(oldOffloadConfig, cfg.offload);
    const bool sttLangPolicyChanged =
        oldOffloadConfig.sttLanguage != cfg.offload.sttLanguage ||
        oldOffloadConfig.sttSecondaryLanguage != cfg.offload.sttSecondaryLanguage ||
        oldOffloadConfig.sttAllowAutoDetect != cfg.offload.sttAllowAutoDetect ||
        oldOffloadConfig.sttModelVariant != cfg.offload.sttModelVariant ||
        oldOffloadConfig.enabled != cfg.offload.enabled ||
        oldOffloadConfig.sttBackend != cfg.offload.sttBackend;
    m_router.SetAllowCommandsInCombat(cfg.allowCommandsInCombat);
    m_router.SetCommandCooldownMs(cfg.commandCooldownMs);
    m_engine.Configure(cfg.engine);
    if (!cfg.enabled) {
        m_engine.Clear();
        m_router.Clear();
    } else {
        LoadSpeakerProfilesFromDb();
    }
    if (offload) {
        const bool shouldRunOffload = cfg.enabled && cfg.offload.enabled;
        if (offloadConfigChanged) {
            offload->Stop();
            offload->Configure(cfg.offload);
        }
        if (shouldRunOffload) {
            if (!offload->IsRunning()) offload->Start();
            ServerAudioBus::Instance().RegisterSttReceiver(
                [offload](std::uint64_t playerGuid, std::uint64_t seq,
                          const std::uint8_t* opus, std::size_t opusLen, bool isEos) {
                    offload->OnClientSttOpus(playerGuid, seq, opus, opusLen, isEos);
                });
        } else {
            if (offload->IsRunning()) offload->Stop();
            ServerAudioBus::Instance().ClearSttReceiver();
        }
        std::vector<std::pair<std::uint64_t, std::uint8_t> > sttLangUpdates;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            const bool allowAuto =
                m_offloadConfig.sttAllowAutoDetect &&
                !IsEnglishOnlySttModelVariant(m_offloadConfig.sttModelVariant);
            std::string primary = SanitizeSttLanguageCode(m_offloadConfig.sttLanguage);
            if (primary.empty()) primary = "en";
            const std::string secondary = SanitizeSttLanguageCode(m_offloadConfig.sttSecondaryLanguage);
            sttLangUpdates.reserve(m_playerSttLangModes.size());
            for (std::unordered_map<std::uint64_t, std::uint8_t>::const_iterator it =
                     m_playerSttLangModes.begin();
                 it != m_playerSttLangModes.end(); ++it) {
                const std::uint8_t effectiveMode = ComputeEffectiveSttLangMode(
                    it->second, primary, secondary, allowAuto);
                sttLangUpdates.push_back(std::make_pair(it->first, effectiveMode));
            }
        }
        for (std::size_t i = 0; i < sttLangUpdates.size(); ++i) {
            offload->SetPlayerSttLangMode(sttLangUpdates[i].first, sttLangUpdates[i].second);
        }
    }
    if (cloud) {
        cloud->Configure(cfg.cloud);
        if (shouldStopCloud) {
            // Disabled or switched to Hybrid: stop workers and cancel queued/in-flight cloud jobs.
            cloud->Stop();
        } else if (!cloud->IsRunning()) {
            cloud->Start();
        }
    }
    // Emit CAPS on every policy reload (when enabled) and CANCEL when policy overrides playback.
    if (voiceModePolicyChanged) {
        RecomputeAndPublishAllVoiceModes();
    }
    RefreshOnlinePlayersPolicy(cfg.enabled, policyChanged);
    if (cfg.enabled && (sttLangPolicyChanged || partyVoicePolicyChanged ||
                        selfVoicePolicyChanged || proxHumanPolicyChanged)) {
        World::SessionMap sessions = sWorld.GetAllSessions();
        for (World::SessionMap::const_iterator it = sessions.begin(); it != sessions.end(); ++it) {
            WorldSession* session = it->second;
            if (!session || session->IsHeadless()) continue;
            Player* player = session->GetPlayer();
            if (!player || session->GetPlayer() != player) continue;
            if (sttLangPolicyChanged) SendSttLangAckToPlayer(player);
            if (partyVoicePolicyChanged) SendPartyVoiceAckToPlayer(player);
            if (selfVoicePolicyChanged) SendSelfVoiceAckToPlayer(player);
            if (proxHumanPolicyChanged) SendProxHumanAckToPlayer(player);
        }
    }

    sLog.outString("[mod-twow-voice-integration] configuration reloaded: enabled=%d preset=%u forceHuman=%d proxHuman=%d dailySpendCapUsd=%.2f",
        cfg.enabled ? 1 : 0,
        static_cast<unsigned>(cfg.cloud.preset),
        cfg.forceHumanVoices ? 1 : 0,
        cfg.proximityHumanVoicesDefault ? 1 : 0,
        cfg.cloud.dailySpendCapUsd);
}

void VoiceIntegrationModule::Shutdown() {
    ServerAudioBus::Instance().ClearSttReceiver();
    ServerAudioBus::Instance().ClearAvReplyListenerSink();
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    std::uint64_t standaloneBusToken = 0;
    std::vector<std::uint64_t> modeGuids;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        cloud = m_cloud;
        offload = m_serverAudio;
        standalone = m_standaloneRelay;
        standaloneBusToken = m_standaloneBusToken;
        m_cloud.reset();
        m_serverAudio.reset();
        m_standaloneRelay.reset();
        m_standaloneBusToken = 0;
        m_standaloneInitAttempted = false;
        m_pendingCloudOffload.clear();
        m_sessionEpochs.clear();
        m_playerAccounts.clear();
        m_accountConsent.clear();
        m_controlLastMs.clear();
        for (std::unordered_map<std::uint64_t, PlayerVoiceModeState>::const_iterator it =
                 m_playerVoiceModes.begin(); it != m_playerVoiceModes.end(); ++it) {
            modeGuids.push_back(it->first);
        }
        m_playerVoiceModes.clear();
        m_playerVoicePrefs.clear();
        m_playerSttLangModes.clear();
        m_playerPartyVoiceEnabled.clear();
        m_playerSelfVoiceEnabled.clear();
        m_playerProxHumanVoices.clear();
        m_playerVitsProfile.clear();
        m_pendingSoundOnly.clear();
        m_playerSpatialTtsCapable.clear();
        m_playerSpeakingIndCapable.clear();
        m_pendingSpeakingFrames.clear();
        m_activeSpatialSpeakers.clear();
        m_lastSpatialUpdateMs = 0;
        m_cloudResultHandler = std::function<void(const CloudAudioResult&)>();
        m_enabled = false;
        m_commandModeEnabled = false;
        m_initialized = false;
    }
    for (std::size_t i = 0; i < modeGuids.size(); ++i) {
        ServerAudioBus::Instance().ClearPlayerVoiceMode(modeGuids[i]);
    }
    if (standaloneBusToken != 0) ServerAudioBus::Instance().ReleaseTtsSender(standaloneBusToken);
    if (standalone) standalone->Stop();
    if (offload) offload->Stop();
    if (cloud) cloud->Stop();
    m_engine.Clear();
    m_router.Clear();
    sLog.outString("[mod-twow-voice-integration] shutdown complete.");
}

void VoiceIntegrationModule::Update(std::uint32_t /*diffMs*/) {
    const std::uint64_t sweepNowMs = NowEpochMs();
    SweepExpiredSoundOnlyTransactions(sweepNowMs);
    if (!IsEnabled()) return;

    {
        std::shared_ptr<ServerAudioPipeline> offloadForCheck;
        bool tryInitStandalone = false;
        StandaloneOffloadConfig saCfg;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (!m_standaloneInitAttempted && m_serverOffloadEnabled && m_standaloneEnabled &&
                m_standaloneBusToken == 0 && !ServerAudioBus::Instance().HasTtsSender()) {
                // Only latch the attempt once the bus slot is actually free; otherwise retry on a
                // later tick after mod-twow-proximity-voice releases its transport slot.
                m_standaloneInitAttempted = true;
                tryInitStandalone = true;
                saCfg.enabled = true;
                saCfg.mediaBindHost = m_standaloneMediaBindHost;
                saCfg.mediaBindPort = m_standaloneMediaBindPort;
                saCfg.advertiseHost = m_standaloneAdvertiseHost;
                saCfg.ticketBindHost = m_standaloneTicketBindHost;
                saCfg.ticketBindPort = m_standaloneTicketBindPort;
                saCfg.ticketTtlMs = 3600000u;
                saCfg.claimTtlMs = 15000u;
                offloadForCheck = m_serverAudio;
            }
        }
        if (tryInitStandalone && offloadForCheck && offloadForCheck->IsRunning()) {
            std::shared_ptr<StandaloneOffloadServer> standalone = std::make_shared<StandaloneOffloadServer>();
            std::string saErr;
            if (standalone->Start(saCfg, &saErr)) {
                standalone->SetClientSttCallback(
                    [offloadForCheck](std::uint64_t playerGuid, std::uint64_t seq,
                                      const std::uint8_t* opus, std::size_t opusLen, bool isEos) {
                        offloadForCheck->OnClientSttOpus(playerGuid, seq, opus, opusLen, isEos);
                    });
                const std::uint64_t busToken = ServerAudioBus::Instance().TryClaimTtsSender(
                    TransportOwner::IntegrationStandalone,
                    ServerAudioBus::kPriorityIntegrationStandalone,
                    TransportState::Ready,
                    [standalone](std::uint64_t listenerPlayerGuid, std::uint16_t flags,
                                 const std::uint8_t* opus, std::size_t opusLen) -> bool {
                        return standalone->SendServerTtsOpus(listenerPlayerGuid, flags, opus, opusLen);
                    });
                if (busToken == 0) {
                    standalone->Stop();
                    sLog.Out(LOG_BASIC, LOG_LVL_ERROR,
                             "[mod-twow-voice-integration] Standalone offload relay could not claim the TTS sender slot (another transport owner is active).");
                } else {
                    {
                        std::lock_guard<std::mutex> lock(m_stateMutex);
                        m_standaloneRelay = standalone;
                        m_standaloneBusToken = busToken;
                    }
                    sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                             "[mod-twow-voice-integration] Standalone offload relay active on %s:%u / ticket %s:%u (proximity relay absent/disabled).",
                             saCfg.mediaBindHost.c_str(), static_cast<unsigned>(saCfg.mediaBindPort),
                             saCfg.ticketBindHost.c_str(), static_cast<unsigned>(saCfg.ticketBindPort));
                }
            } else {
                sLog.Out(LOG_BASIC, LOG_LVL_ERROR,
                         "[mod-twow-voice-integration] Standalone offload relay failed to start: %s",
                         saErr.c_str());
            }
        }
    }

    FlushPendingSpeakerProfileSaves(128);

    // 0. Push throttled V1|SPATIAL / V1|SPATIAL_DROP updates for spatial bot/NPC TTS routes.
    UpdateSpatialTtsState(sweepNowMs);
    FlushPendingSpeakingIndicators();

    // 1. Flush bounded TWV addon frames queued by the packet tap/sink on the world thread.
    //    Engine lock is released before SendAddonMessage, which re-enters CanPacketSend for the
    //    LANG_ADDON packet and returns true immediately without touching the engine lock.
    const std::uint64_t nowMs = sweepNowMs;
    std::vector<VoiceIntegrationEngine::OutboundFrame> frames =
        m_engine.DequeueFramesForFlush(nowMs, m_engine.ConfigSnapshot().maxFramesPerFlush);
    for (std::size_t i = 0; i < frames.size(); ++i) {
        Player* recipient = ObjectAccessor::FindPlayer(ObjectGuid(frames[i].recipientGuid));
        if (!recipient) continue;
        WorldSession* session = recipient->GetSession();
        if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
            !recipient->IsInWorld() || session->GetPlayer() != recipient) {
            continue;
        }
        recipient->SendAddonMessage(kAddonPrefix, frames[i].frame);
    }

    // 2. Drain explicit voice commands on the world thread, re-resolving live player/bot/target.
    m_router.DrainQueued([this](const QueuedVoiceCommand& command) {
        Player* requester = ObjectAccessor::FindPlayer(ObjectGuid(command.requesterGuid));
        if (!requester) {
            sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
                "[mod-twow-voice-integration] voice command dropped for missing requester guid=%llu",
                static_cast<unsigned long long>(command.requesterGuid));
            return;
        }
        const std::uint64_t currentEpoch = CurrentSessionEpoch(command.requesterGuid);
        const CoreVoiceCommandResolution resolution =
            ResolveCoreVoiceCommandContext(requester, command, currentEpoch);
        const VoiceCommandDecision decision =
            m_router.EvaluateTranscript(command.transcript, resolution.context, NowEpochMs());

        if (!decision.accepted) {
            const std::string ack = std::string("Voice command refused: ") + decision.reason;
            requester->SendSysMessage(ack.c_str());
            std::string ackFrame;
            if (EncodeCmdAckFrame("vc" + std::to_string(command.nonce), "rejected",
                                  VoiceIntentName(decision.intent), decision.reason, ackFrame)) {
                SendFrameToPlayer(requester, ackFrame);
            }
            sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
                "[mod-twow-voice-integration] voice command denied requester=%llu intent=%s reason=%s",
                static_cast<unsigned long long>(command.requesterGuid),
                VoiceIntentName(decision.intent),
                decision.reason.c_str());
            return;
        }

        WorldSession* session = requester->GetSession();
        if (!session) return;

        // Sensitive intents (AttackTarget) require an explicit 15-second confirmation prompt
        // before any canonical .bot dispatch (V1|CMD_ACK|<promptId>|pending|attack|confirm_required).
        if (IsConfirmationRequiredVoiceIntent(decision.intent)) {
            std::string promptId;
            if (!m_router.CreatePendingConfirmation(resolution.context, decision.intent,
                                                    decision.canonicalArgs, NowEpochMs(), promptId)) {
                std::string ackFrame;
                if (EncodeCmdAckFrame("vc" + std::to_string(command.nonce), "rejected",
                                      VoiceIntentName(decision.intent), "confirmation_store_full",
                                      ackFrame)) {
                    SendFrameToPlayer(requester, ackFrame);
                }
                requester->SendSysMessage("Voice command refused: confirmation prompt unavailable.");
                sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
                    "[mod-twow-voice-integration] voice command confirmation failed requester=%llu intent=%s reason=confirmation_store_full",
                    static_cast<unsigned long long>(command.requesterGuid),
                    VoiceIntentName(decision.intent));
                return;
            }
            std::string ackFrame;
            if (EncodeCmdAckFrame(promptId, "confirm", VoiceIntentName(decision.intent),
                                  "confirm_required", ackFrame)) {
                SendFrameToPlayer(requester, ackFrame);
            }
            requester->SendSysMessage("Voice command requires confirmation. Use /twv confirm or /twv decline within 15 seconds.");
            sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
                "[mod-twow-voice-integration] voice command pending confirmation requester=%llu intent=%s prompt=%s",
                static_cast<unsigned long long>(command.requesterGuid),
                VoiceIntentName(decision.intent), promptId.c_str());
            return;
        }

        const bool dispatched = DispatchCanonicalBotCommandWorldThread(requester, decision.canonicalArgs);
        if (!dispatched) {
            requester->SendSysMessage("Voice command refused: dispatcher rejected command.");
        }
        std::string ackFrame;
        if (EncodeCmdAckFrame("vc" + std::to_string(command.nonce),
                              dispatched ? "ok" : "rejected",
                              VoiceIntentName(decision.intent),
                              dispatched ? "queued" : "dispatcher_rejected",
                              ackFrame)) {
            SendFrameToPlayer(requester, ackFrame);
        }
        // Audit line: requester guid, intent, canonical verb, outcome. Never logs raw transcript/audio.
        sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
            "[mod-twow-voice-integration] voice command requester=%llu intent=%s canonical=%s outcome=%s",
            static_cast<unsigned long long>(command.requesterGuid),
            VoiceIntentName(decision.intent),
            decision.canonicalArgs.c_str(),
            dispatched ? "queued" : "refused");
    });

    // 3. Drain server-offloaded local STT completions and route them by per-player VoiceMode:
    //    Option 1 (players): discard silently; Option 2 (both): notify AV + display-only V1|STT
    //    (flag 0x04); Option 3 (bots): normal V1|STT typing via addon `auto` active-chat mode.
    std::shared_ptr<ServerAudioPipeline> offload;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        offload = m_serverAudio;
    }
    if (offload) {
        std::vector<ServerSttCompletion> sttDone;
        offload->DrainSttCompletions(sttDone, 32);
        for (std::size_t i = 0; i < sttDone.size(); ++i) {
            DeliverSttTranscriptToSpeaker(sttDone[i].playerGuid, sttDone[i].flags,
                                          sttDone[i].lang, sttDone[i].text);
            if (m_debugLogging) {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                         "[mod-twow-voice-integration][DBG] DrainStt -> guid=%llu lang=%s len=%u",
                         static_cast<unsigned long long>(sttDone[i].playerGuid),
                         sttDone[i].lang.c_str(),
                         static_cast<unsigned>(sttDone[i].text.size()));
            }
        }
    }

    // 4. Drain cloud audio completions on the world thread (no audio/transcript logging here).
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::function<void(const CloudAudioResult&)> handler;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        cloud = m_cloud;
        handler = m_cloudResultHandler;
    }
    if (cloud) {
        cloud->DrainCompleted([this, &handler, offload](const CloudAudioResult& result) {
            PendingCloudOffloadJob offloadJob;
            bool isOffloadJob = false;
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                std::unordered_map<std::uint64_t, PendingCloudOffloadJob>::iterator it =
                    m_pendingCloudOffload.find(result.requestId);
                if (it != m_pendingCloudOffload.end()) {
                    offloadJob = it->second;
                    m_pendingCloudOffload.erase(it);
                    isOffloadJob = true;
                }
            }
            if (!result.ok) {
                EmitCloudTextFallbackNotice(result.requesterGuid,
                    result.detail.empty() ? std::string("cloud_unavailable") : result.detail);
            } else if (isOffloadJob && offload) {
                if (offloadJob.isTts && result.audio.size() >= 2u) {
                    const std::size_t sampleCount = result.audio.size() / sizeof(std::int16_t);
                    std::vector<std::int16_t> samples(sampleCount);
                    std::memcpy(samples.data(), result.audio.data(),
                                sampleCount * sizeof(std::int16_t));
                    offload->EnqueuePcm24kForListeners(
                        offloadJob.cacheKey, samples.data(), sampleCount,
                        offloadJob.listeners, offloadJob.cacheEligible,
                        offloadJob.spatialRouteId);
                } else if (!offloadJob.isTts && !result.text.empty()) {
                    DeliverSttTranscriptToSpeaker(offloadJob.playerGuid, 0u, "en", result.text);
                }
            }
            if (handler) handler(result);
        });
    }

    // 5. Periodically refresh standalone V1|TCAP tickets for online network players.
    //    Throttled to every 30 s (never every world tick) and only while the standalone
    //    relay is active with a claimed TTS sender token.
    {
        std::shared_ptr<StandaloneOffloadServer> standalone;
        std::uint64_t standaloneBusToken = 0;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            standalone = m_standaloneRelay;
            standaloneBusToken = m_standaloneBusToken;
        }
        static std::uint64_t s_lastStandaloneTicketRefreshMs = 0;
        if (standalone && standaloneBusToken != 0 && standalone->IsRunning()) {
            const std::uint64_t nowRefreshMs = NowEpochMs();
            if (s_lastStandaloneTicketRefreshMs == 0 ||
                nowRefreshMs < s_lastStandaloneTicketRefreshMs ||
                nowRefreshMs - s_lastStandaloneTicketRefreshMs >= kStandaloneTicketRefreshIntervalMs) {
                s_lastStandaloneTicketRefreshMs = nowRefreshMs;
                World::SessionMap sessions = sWorld.GetAllSessions();
                for (World::SessionMap::const_iterator it = sessions.begin(); it != sessions.end(); ++it) {
                    WorldSession* session = it->second;
                    if (!session || session->IsHeadless() || !session->HasNetworkTransport()) continue;
                    Player* player = session->GetPlayer();
                    if (!player || session->GetPlayer() != player) continue;
                    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
                    if (playerGuid == 0 || !standalone->NeedsTicketRefresh(playerGuid)) continue;
                    std::string tcapFrame;
                    const std::uint32_t accountId = session->GetAccountId();
                    if (standalone->IssuePlayerTicketCap(playerGuid, accountId, 1u, tcapFrame)) {
                        SendFrameToPlayer(player, tcapFrame);
                    }
                }
            }
        } else {
            s_lastStandaloneTicketRefreshMs = 0;
        }
    }
}

void VoiceIntegrationModule::OnPlayerLogin(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    if (Player* player = ObjectAccessor::FindPlayer(ObjectGuid(playerGuid))) {
        OnPlayerLogin(player);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        ++m_nextSessionEpoch;
        if (m_nextSessionEpoch == 0) ++m_nextSessionEpoch;
        m_sessionEpochs[playerGuid] = m_nextSessionEpoch;
        m_controlLastMs.erase(playerGuid);
    }
    InitializeDefaultPlayerVoiceMode(playerGuid);
}

void VoiceIntegrationModule::OnPlayerLogin(Player* player) {
    if (!player) return;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    if (playerGuid == 0) return;
    std::uint32_t accountId = 0;
    if (WorldSession* session = player->GetSession()) accountId = session->GetAccountId();
    LoadAccountConsentFromDb(accountId);
    std::shared_ptr<CloudAudioAdapter> cloud;
    AccountConsentState consentState;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        ++m_nextSessionEpoch;
        if (m_nextSessionEpoch == 0) ++m_nextSessionEpoch;
        m_sessionEpochs[playerGuid] = m_nextSessionEpoch;
        if (accountId != 0) m_playerAccounts[playerGuid] = accountId;
        m_controlLastMs.erase(playerGuid);
        std::unordered_map<std::uint32_t, AccountConsentState>::const_iterator cit =
            m_accountConsent.find(accountId);
        if (cit != m_accountConsent.end()) consentState = cit->second;
        cloud = m_cloud;
    }
    InitializeDefaultPlayerVoiceMode(playerGuid);
    if (cloud && accountId != 0) {
        cloud->SetAccountConsent(accountId, consentState.cloudAudioOptIn,
                                 consentState.disclosureVersion);
    }
    if (IsEnabled()) {
        m_engine.EnsureSpeakerProfile(
            "player:" + std::to_string(player->GetObjectGuid().GetCounter()),
            player->GetObjectGuid().GetRawValue(),
            player->GetRace(),
            player->GetGender(),
            true);
        SendCapsToPlayer(player);
        std::shared_ptr<StandaloneOffloadServer> standalone;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            standalone = m_standaloneRelay;
        }
        if (standalone && standalone->IsRunning()) {
            std::string tcap;
            if (standalone->IssuePlayerTicketCap(player->GetObjectGuid().GetRawValue(), accountId, 1u, tcap)) {
                SendFrameToPlayer(player, tcap);
            }
        }
    }
}

void VoiceIntegrationModule::OnPlayerLogout(std::uint64_t playerGuid) {
    if (playerGuid == 0) return;
    if (Player* player = ObjectAccessor::FindPlayer(ObjectGuid(playerGuid))) {
        OnPlayerLogout(player);
        return;
    }
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_sessionEpochs.erase(playerGuid);
        m_playerAccounts.erase(playerGuid);
        m_controlLastMs.erase(playerGuid);
        m_playerVoiceModes.erase(playerGuid);
        m_playerVoicePrefs.erase(playerGuid);
        m_playerSttLangModes.erase(playerGuid);
        m_playerPartyVoiceEnabled.erase(playerGuid);
        m_playerSelfVoiceEnabled.erase(playerGuid);
        m_playerProxHumanVoices.erase(playerGuid);
        m_playerVitsProfile.erase(playerGuid);
        m_playerSpatialTtsCapable.erase(playerGuid);
        m_playerSpeakingIndCapable.erase(playerGuid);
        for (std::vector<PendingSpeakingIndicator>::iterator sit = m_pendingSpeakingFrames.begin();
             sit != m_pendingSpeakingFrames.end();) {
            if (sit->listenerGuid == playerGuid) {
                sit = m_pendingSpeakingFrames.erase(sit);
            } else {
                ++sit;
            }
        }
        m_activeSpatialSpeakers.erase(playerGuid);
        for (std::unordered_map<std::string, PendingSoundOnlyTransaction>::iterator it =
                 m_pendingSoundOnly.begin();
             it != m_pendingSoundOnly.end();) {
            if (it->second.recipientGuid == playerGuid) {
                it = m_pendingSoundOnly.erase(it);
            } else {
                ++it;
            }
        }
        cloud = m_cloud;
        offload = m_serverAudio;
        standalone = m_standaloneRelay;
    }
    ServerAudioBus::Instance().ClearPlayerVoiceMode(playerGuid);
    m_router.CancelRequester(playerGuid);
    m_engine.DropPendingForRecipient(playerGuid);
    if (standalone) standalone->RevokePlayer(playerGuid);
    if (offload) {
        offload->ClearPlayerSttLangMode(playerGuid);
        offload->CancelForPlayer(playerGuid);
    }
    if (cloud) cloud->CancelQueuedForRequester(playerGuid);
}

void VoiceIntegrationModule::OnPlayerLogout(Player* player) {
    if (!player) return;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    if (playerGuid == 0) return;
    SendCancelToPlayer(player, "logout");
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_sessionEpochs.erase(playerGuid);
        m_playerAccounts.erase(playerGuid);
        m_controlLastMs.erase(playerGuid);
        m_playerVoiceModes.erase(playerGuid);
        m_playerVoicePrefs.erase(playerGuid);
        m_playerSttLangModes.erase(playerGuid);
        m_playerPartyVoiceEnabled.erase(playerGuid);
        m_playerSelfVoiceEnabled.erase(playerGuid);
        m_playerProxHumanVoices.erase(playerGuid);
        m_playerVitsProfile.erase(playerGuid);
        m_playerSpatialTtsCapable.erase(playerGuid);
        m_playerSpeakingIndCapable.erase(playerGuid);
        for (std::vector<PendingSpeakingIndicator>::iterator sit = m_pendingSpeakingFrames.begin();
             sit != m_pendingSpeakingFrames.end();) {
            if (sit->listenerGuid == playerGuid) {
                sit = m_pendingSpeakingFrames.erase(sit);
            } else {
                ++sit;
            }
        }
        m_activeSpatialSpeakers.erase(playerGuid);
        for (std::unordered_map<std::string, PendingSoundOnlyTransaction>::iterator it =
                 m_pendingSoundOnly.begin();
             it != m_pendingSoundOnly.end();) {
            if (it->second.recipientGuid == playerGuid) {
                it = m_pendingSoundOnly.erase(it);
            } else {
                ++it;
            }
        }
        cloud = m_cloud;
        offload = m_serverAudio;
        standalone = m_standaloneRelay;
    }
    ServerAudioBus::Instance().ClearPlayerVoiceMode(playerGuid);
    m_router.CancelRequester(playerGuid);
    m_engine.DropPendingForRecipient(playerGuid);
    if (standalone) standalone->RevokePlayer(playerGuid);
    if (offload) {
        offload->ClearPlayerSttLangMode(playerGuid);
        offload->CancelForPlayer(playerGuid);
    }
    if (cloud) cloud->CancelQueuedForRequester(playerGuid);
}

void VoiceIntegrationModule::OnPlayerMapChanged(Player* player) {
    if (!player) return;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    if (playerGuid == 0) return;
    SendCancelToPlayer(player, "map_change");
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::shared_ptr<ServerAudioPipeline> offload;
    std::shared_ptr<StandaloneOffloadServer> standalone;
    std::vector<std::uint64_t> spatialDropRoutes;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        // Rotate the session epoch and cancel queued voice commands/lines so a pre-teleport
        // request can never drain/execute after the map change.
        ++m_nextSessionEpoch;
        if (m_nextSessionEpoch == 0) ++m_nextSessionEpoch;
        m_sessionEpochs[playerGuid] = m_nextSessionEpoch;
        m_controlLastMs.erase(playerGuid);
        // Drop pending sound-only transactions and spatial TTS tracking for this listener so a
        // pre-teleport reply can never restore or pan across maps.
        for (std::unordered_map<std::string, PendingSoundOnlyTransaction>::iterator it =
                 m_pendingSoundOnly.begin();
             it != m_pendingSoundOnly.end();) {
            if (it->second.recipientGuid == playerGuid) {
                it = m_pendingSoundOnly.erase(it);
            } else {
                ++it;
            }
        }
        std::unordered_map<std::uint64_t,
            std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> >::iterator spIt =
                m_activeSpatialSpeakers.find(playerGuid);
        if (spIt != m_activeSpatialSpeakers.end()) {
            for (std::unordered_map<std::uint64_t, SpatialTrackedSpeaker>::const_iterator it =
                     spIt->second.begin();
                 it != spIt->second.end(); ++it) {
                spatialDropRoutes.push_back(it->first);
            }
            m_activeSpatialSpeakers.erase(spIt);
        }
        for (std::vector<PendingSpeakingIndicator>::iterator sit = m_pendingSpeakingFrames.begin();
             sit != m_pendingSpeakingFrames.end();) {
            if (sit->listenerGuid == playerGuid) {
                sit = m_pendingSpeakingFrames.erase(sit);
            } else {
                ++sit;
            }
        }
        cloud = m_cloud;
        offload = m_serverAudio;
        standalone = m_standaloneRelay;
    }
    for (std::size_t i = 0; i < spatialDropRoutes.size(); ++i) {
        SendFrameToPlayer(player, FormatSpatialDropFrame(spatialDropRoutes[i]));
    }
    m_router.CancelRequester(playerGuid);
    m_engine.DropPendingForRecipient(playerGuid);
    if (standalone) standalone->RevokePlayer(playerGuid);
    if (offload) offload->CancelForPlayer(playerGuid);
    if (cloud) cloud->CancelQueuedForRequester(playerGuid);
    if (standalone && standalone->IsRunning()) {
        std::string tcap;
        const std::uint32_t accountId = player->GetSession() ? player->GetSession()->GetAccountId() : 0u;
        if (standalone->IssuePlayerTicketCap(playerGuid, accountId, 1u, tcap)) {
            SendFrameToPlayer(player, tcap);
        }
    }
}

std::uint64_t VoiceIntegrationModule::CurrentSessionEpoch(std::uint64_t playerGuid) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    std::unordered_map<std::uint64_t, std::uint64_t>::iterator it = m_sessionEpochs.find(playerGuid);
    if (it != m_sessionEpochs.end()) return it->second;
    ++m_nextSessionEpoch;
    if (m_nextSessionEpoch == 0) ++m_nextSessionEpoch;
    m_sessionEpochs[playerGuid] = m_nextSessionEpoch;
    return m_nextSessionEpoch;
}

void VoiceIntegrationModule::OnOutboundChatTap(std::uint64_t recipientGuid, const TappedChatLine& line) {
    if (!IsEnabled()) return;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (!IsSpeechScopeEnabledForListenerLocked(line.scope, recipientGuid)) {
            return;
        }
        if (line.senderGuid != 0 && recipientGuid == line.senderGuid &&
            !IsSelfVoiceEnabledForListenerLocked(recipientGuid)) {
            return;
        }
    }
    PlayerVoiceModeSnapshot snap;
    if (!ServerAudioBus::Instance().GetPlayerVoiceMode(recipientGuid, snap) ||
        snap.effective == VoiceMode::Players) {
        return;
    }
    const std::uint64_t nowMs = NowEpochMs();
    VoiceLineMetadata acceptedMeta;
    if (!m_engine.OnOutboundChatTap(recipientGuid, line, nowMs, &acceptedMeta)) {
        return;
    }
    std::shared_ptr<ServerAudioPipeline> offload;
    std::uint64_t spatialRouteId = 0;
    bool queueSpeakingFallback = false;
    bool forceHumanVoices = false;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (acceptedMeta.scope == SpeechScope::Party &&
            !IsPartyVoiceEnabledForListenerLocked(recipientGuid)) {
            return;
        }
        forceHumanVoices = m_forceHumanVoices;
        offload = m_serverAudio;
        ResolveSpatialRouteForListenerLocked(recipientGuid, acceptedMeta.scope,
                                             acceptedMeta.speakerGuid, spatialRouteId);
        if ((spatialRouteId == 0 || twow_voice::IsSynthetic2dTtsRouteId(spatialRouteId)) &&
            m_speakingIndicatorsEnabled) {
            std::unordered_map<std::uint64_t, bool>::const_iterator sit =
                m_playerSpeakingIndCapable.find(recipientGuid);
            if (sit != m_playerSpeakingIndCapable.end() && sit->second) {
                queueSpeakingFallback = true;
            }
        }
    }
    if (offload && offload->IsRunning()) {
        std::string listenerVitsOverride;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            listenerVitsOverride = GetVitsProfileOverrideForListenerLocked(recipientGuid);
        }
        ServerTtsJobRequest req;
        req.msgId = acceptedMeta.msgId;
        req.speakerGuid = acceptedMeta.speakerGuid;
        if (!listenerVitsOverride.empty()) {
            req.voiceKey = listenerVitsOverride;
        } else if (forceHumanVoices) {
            std::string effectiveSpeakerKey = line.speakerKey;
            if (effectiveSpeakerKey.empty()) {
                if (line.creatureEntry != 0u) {
                    effectiveSpeakerKey = "creature:" + std::to_string(line.creatureEntry);
                } else {
                    effectiveSpeakerKey = "guid:" + std::to_string(line.senderGuid);
                }
            }
            req.voiceKey = FormatEffectiveHumanVoiceKey(
                acceptedMeta.speakerGuid, effectiveSpeakerKey, line.gender);
        } else {
            req.voiceKey = acceptedMeta.voiceKey;
        }
        req.lang = acceptedMeta.lang;
        req.text = acceptedMeta.text;
        req.listenerGuids.push_back(recipientGuid);
        req.cacheEligible = (acceptedMeta.scope == SpeechScope::NpcSay ||
                             acceptedMeta.scope == SpeechScope::NpcYell);
        req.spatialRouteId = spatialRouteId;
        req.priority = ComputeTtsJobPriority(acceptedMeta.scope, acceptedMeta.flags);
        req.raceId = (line.hasRaceGender != 0u) ? line.raceId : 0u;
        req.sex = (line.hasRaceGender != 0u) ? WowGenderToSpeakSex(line.gender) : 0u;
        req.speakerName = line.senderName;
        const bool submitted = offload->SubmitTtsLine(req);
        if (m_debugLogging) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][DBG] SubmitTtsLine msgId=%s scope=%u recipient=%llu voiceKey=%s textBytes=%u ok=%d",
                     req.msgId.c_str(),
                     static_cast<unsigned>(acceptedMeta.scope),
                     static_cast<unsigned long long>(recipientGuid),
                     req.voiceKey.c_str(),
                     static_cast<unsigned>(req.text.size()),
                     submitted ? 1 : 0);
        }
        const bool isSpatial3d = (spatialRouteId != 0 && !twow_voice::IsSynthetic2dTtsRouteId(spatialRouteId));
        if (submitted && isSpatial3d) {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            const bool isYell = (acceptedMeta.scope == SpeechScope::Yell ||
                                 acceptedMeta.scope == SpeechScope::NpcYell);
            TrackSpatialTtsLocked(recipientGuid, acceptedMeta.speakerGuid, spatialRouteId,
                                  isYell, acceptedMeta.text, nowMs, nullptr);
        } else if (submitted && queueSpeakingFallback) {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (m_pendingSpeakingFrames.size() < kMaxPendingSpeakingFrames) {
                PendingSpeakingIndicator pending;
                pending.listenerGuid = recipientGuid;
                pending.speakerGuid = acceptedMeta.speakerGuid;
                pending.speakerName = line.senderName;
                pending.ttlMs = ComputeSpeakingTtlMs(acceptedMeta.text.size());
                m_pendingSpeakingFrames.push_back(pending);
            }
        }
    }
}

bool VoiceIntegrationModule::OnExplicitVcmd(std::uint64_t requesterGuid, const std::string& arguments) {
    if (!IsCommandModeEnabled() || requesterGuid == 0) return false;
    const std::uint64_t nowMs = NowEpochMs();
    std::uint64_t nonce = 0;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        nonce = ++m_nextNonce;
        if (nonce == 0) nonce = ++m_nextNonce;
    }
    QueuedVoiceCommand command;
    command.requesterGuid = requesterGuid;
    command.issuedAtMs = nowMs;
    command.sessionEpoch = CurrentSessionEpoch(requesterGuid);
    command.nonce = nonce;
    command.transcript = TrimAscii(arguments);
    std::string reason;
    const bool queued = m_router.EnqueueCommand(command, nowMs, &reason);
    if (!queued) {
        sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
            "[mod-twow-voice-integration] .vcmd rejected requester=%llu reason=%s",
            static_cast<unsigned long long>(requesterGuid),
            reason.c_str());
        if (Player* requester = ObjectAccessor::FindPlayer(ObjectGuid(requesterGuid))) {
            std::string ackFrame;
            const std::string status = (reason == "cooldown") ? "cooldown" : "rejected";
            if (EncodeCmdAckFrame("vc" + std::to_string(nonce), status, "unknown", reason, ackFrame)) {
                SendFrameToPlayer(requester, ackFrame);
            }
        }
    }
    return queued;
}

bool VoiceIntegrationModule::HandleClientControlFrame(Player* player, const std::string& frame) {
    if (!player) return false;
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    if (playerGuid == 0) return false;

    // Control frames (HELLO/CONSENT/CMD_CONFIRM) are only accepted from an authenticated real
    // network player session; headless bot sessions never mutate consent or persistence.
    WorldSession* session = player->GetSession();
    if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
        session->GetPlayer() != player) {
        return false;
    }

    const std::uint64_t nowMs = NowEpochMs();
    std::string normalizedFrame = frame;
    if (normalizedFrame.compare(0, 3, "V1~") == 0 &&
        normalizedFrame.find('|') == std::string::npos) {
        for (std::size_t i = 0; i < normalizedFrame.size(); ++i) {
            if (normalizedFrame[i] == '~') normalizedFrame[i] = '|';
        }
    }

    std::vector<std::string> parts;
    const bool splitOk = SplitRawPipeFields(normalizedFrame, parts, 8) && parts.size() >= 3 && parts[0] == "V1";
    const std::string rateKey = splitOk ? parts[1] : std::string("__raw__");
    bool rateLimited = false;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        std::unordered_map<std::string, std::uint64_t>& perType = m_controlLastMs[playerGuid];
        std::unordered_map<std::string, std::uint64_t>::iterator it = perType.find(rateKey);
        if (it != perType.end() && nowMs >= it->second && (nowMs - it->second) < 50) {
            rateLimited = true;
        } else if (it == perType.end() && perType.size() >= 16u) {
            rateLimited = true;
        } else {
            perType[rateKey] = nowMs;
        }
    }
    if (rateLimited) {
        if (m_debugLogging) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][DBG] Control frame rate-limited guid=%llu type=%s",
                     static_cast<unsigned long long>(playerGuid),
                     rateKey.c_str());
        }
        return false;
    }

    if (m_debugLogging) {
        sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                 "[mod-twow-voice-integration][DBG] Control frame from guid=%llu: %s",
                 static_cast<unsigned long long>(playerGuid),
                 normalizedFrame.c_str());
    }

    if (!splitOk) {
        if (m_debugLogging) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][DBG] Control frame split rejected guid=%llu.",
                     static_cast<unsigned long long>(playerGuid));
        }
        return false;
    }

    if (parts[1] == "HELLO") {
        if (parts.size() != 6) return false;
        std::uint64_t minProto = 0;
        std::uint64_t maxProto = 0;
        std::uint64_t clientBuild = 0;
        std::uint64_t capsMask = 0;
        if (!ParseDecimalUint(parts[2], 255, minProto) ||
            !ParseDecimalUint(parts[3], 255, maxProto) ||
            !ParseDecimalUint(parts[4], 999999, clientBuild) ||
            !ParseDecimalUint(parts[5], 0xFFFFFFFFULL, capsMask)) {
            if (m_debugLogging) {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                         "[mod-twow-voice-integration][DBG] HELLO field parse failed guid=%llu.",
                         static_cast<unsigned long long>(playerGuid));
            }
            return false;
        }
        if (minProto < 1 || maxProto < 1 || minProto > maxProto ||
            clientBuild != kSupportedClientBuild ||
            minProto > kProtocolVersion || maxProto < kProtocolVersion) {
            if (m_debugLogging) {
                sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                         "[mod-twow-voice-integration][DBG] HELLO version/build rejected guid=%llu build=%llu min=%llu max=%llu.",
                         static_cast<unsigned long long>(playerGuid),
                         static_cast<unsigned long long>(clientBuild),
                         static_cast<unsigned long long>(minProto),
                         static_cast<unsigned long long>(maxProto));
            }
            return false;
        }
        const bool spatialTtsCapable =
            (capsMask & static_cast<std::uint64_t>(CAP_SPATIAL_TTS)) != 0u;
        const bool speakingIndCapable =
            (capsMask & static_cast<std::uint64_t>(kCapSpeakingIndBit)) != 0u;
        const bool capsOk = SendCapsToPlayer(player);
        SendVoicePrefsAckToPlayer(player);
        SendSttLangAckToPlayer(player);
        SendPartyVoiceAckToPlayer(player);
        SendSelfVoiceAckToPlayer(player);
        SendProxHumanAckToPlayer(player);
        SendVoiceProfileAckToPlayer(player);
        std::shared_ptr<StandaloneOffloadServer> standalone;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_playerSpatialTtsCapable[playerGuid] = spatialTtsCapable;
            m_playerSpeakingIndCapable[playerGuid] = speakingIndCapable;
            standalone = m_standaloneRelay;
        }
        if (standalone && standalone->IsRunning()) {
            std::string tcap;
            const std::uint32_t accountId = session->GetAccountId();
            if (standalone->IssuePlayerTicketCap(playerGuid, accountId, 1u, tcap)) {
                SendFrameToPlayer(player, tcap);
            }
        }
        return capsOk;
    }

    if (parts[1] == "CONSENT") {
        if (parts.size() != 3) return false;
        if (parts[2] != "0" && parts[2] != "1") return false;
        const std::uint32_t accountId = session->GetAccountId();
        if (accountId == 0) return false;
        const bool optedIn = (parts[2] == "1");
        std::string disclosureVersion;
        std::shared_ptr<CloudAudioAdapter> cloud;
        std::vector<std::uint64_t> boundPlayers;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            AccountConsentState& state = m_accountConsent[accountId];
            state.cloudAudioOptIn = optedIn;
            state.disclosureVersion = optedIn ? m_disclosureVersion : std::string();
            disclosureVersion = state.disclosureVersion;
            cloud = m_cloud;
            if (!optedIn) {
                for (std::unordered_map<std::uint64_t, std::uint32_t>::const_iterator it =
                         m_playerAccounts.begin(); it != m_playerAccounts.end(); ++it) {
                    if (it->second == accountId) boundPlayers.push_back(it->first);
                }
            }
        }
        PersistAccountConsent(accountId, optedIn, disclosureVersion);
        if (cloud) {
            cloud->SetAccountConsent(accountId, optedIn, disclosureVersion);
            if (!optedIn) {
                cloud->CancelQueuedForRequester(playerGuid);
                for (std::size_t i = 0; i < boundPlayers.size(); ++i) {
                    cloud->CancelQueuedForRequester(boundPlayers[i]);
                }
            }
        }
        SendCapsToPlayer(player);
        return true;
    }

    if (parts[1] == "VOICE_MODE") {
        if (parts.size() != 5 && parts.size() != 6) return false;
        VoiceMode requested = kDefaultVoiceMode;
        if (!ParseVoiceModeToken(parts[2], requested)) return false;
        if (parts[3] != "0" && parts[3] != "1") return false;
        const bool hideBotChat = (parts[3] == "1");
        std::uint8_t activeScope = 0;
        if (!ParseSpeechScopeToken(parts[4], activeScope)) {
            return false;
        }
        std::uint64_t revisionVal = 0;
        bool hasRevision = false;
        if (parts.size() == 6) {
            if (!ParseDecimalUint(parts[5], 0xFFFFFFFFULL, revisionVal)) return false;
            hasRevision = true;
        }
        PlayerVoiceModeSnapshot snap;
        std::string reason = "ok";
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            std::unordered_map<std::uint64_t, PlayerVoiceModeState>::iterator it =
                m_playerVoiceModes.find(playerGuid);
            if (it == m_playerVoiceModes.end()) {
                PlayerVoiceModeState initial;
                initial.requested = kDefaultVoiceMode;
                initial.hideBotChat = true;
                initial.activeScope = static_cast<std::uint8_t>(SpeechScope::Say);
                initial.revision = 0;
                it = m_playerVoiceModes.insert(std::make_pair(playerGuid, initial)).first;
            }
            PlayerVoiceModeState& state = it->second;
            if (hasRevision) {
                state.revision = static_cast<std::uint32_t>(revisionVal);
            } else {
                ++state.revision;
                if (state.revision == 0) state.revision = 1;
            }
            state.requested = requested;
            state.hideBotChat = hideBotChat;
            state.activeScope = activeScope;
            state.snapshot = ComputeVoiceModeSnapshotLocked(playerGuid, requested, hideBotChat,
                                                            activeScope, state.revision, &reason);
            state.reason = reason;
            snap = state.snapshot;
        }
        ServerAudioBus::Instance().SetPlayerVoiceMode(playerGuid, snap);
        std::ostringstream oss;
        oss << "V1|VOICE_MODE_ACK|" << VoiceModeName(snap.requested)
            << "|" << VoiceModeName(snap.effective)
            << "|" << (snap.hideBotChatEffective ? 1 : 0)
            << "|" << snap.revision
            << "|" << reason;
        return SendFrameToPlayer(player, oss.str());
    }

    if (parts[1] == "VOICE_PREFS") {
        if (parts.size() == 3 && parts[2] == "default") {
            {
                std::lock_guard<std::mutex> lock(m_stateMutex);
                m_playerVoicePrefs.erase(playerGuid);
            }
            return SendVoicePrefsAckToPlayer(player);
        }
        if (parts.size() != 7) return false;
        std::uint64_t minVal = 0;
        std::uint64_t maxVal = 0;
        std::uint64_t hearVal = 0;
        if (!ParseDecimalUint(parts[2], 100, minVal) ||
            !ParseDecimalUint(parts[3], 100, maxVal) ||
            !ParseDecimalUint(parts[4], 100, hearVal)) {
            return false;
        }
        if ((parts[5] != "0" && parts[5] != "1") ||
            (parts[6] != "0" && parts[6] != "1")) {
            return false;
        }
        const bool reqPan = (parts[5] == "1");
        const bool reqParty = (parts[6] == "1");
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            const float hardCapMax = std::max(8.0f, std::min(100.0f,
                std::max(m_spatialMaxRangeYards, m_spatialYellMaxRangeYards)));
            PlayerVoicePrefs pref;
            pref.maxRangeYards = std::max(8.0f, std::min(hardCapMax, static_cast<float>(maxVal)));
            pref.minRangeYards = std::max(1.0f, std::min(pref.maxRangeYards, static_cast<float>(minVal)));
            pref.botsHearRadiusYards = std::max(1.0f, std::min(hardCapMax, static_cast<float>(hearVal)));
            pref.stereoPan = m_spatialStereoPan && reqPan;
            pref.includeParty = reqParty;
            m_playerVoicePrefs[playerGuid] = pref;
            // Force fresh spatial update on next tick with new per-player settings.
            m_lastSpatialUpdateMs = 0;
        }
        return SendVoicePrefsAckToPlayer(player);
    }

    if (parts[1] == "STT_LANG") {
        if (parts.size() != 3) return false;
        std::uint8_t requestedMode = 0u;
        if (parts[2] == "primary") {
            requestedMode = 0u;
        } else if (parts[2] == "pair") {
            requestedMode = 1u;
        } else if (parts[2] == "auto") {
            requestedMode = 2u;
        } else {
            return false;
        }
        std::uint8_t effectiveMode = 0u;
        std::shared_ptr<ServerAudioPipeline> offload;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_playerSttLangModes[playerGuid] = requestedMode;
            const bool allowAuto =
                m_offloadConfig.sttAllowAutoDetect &&
                !IsEnglishOnlySttModelVariant(m_offloadConfig.sttModelVariant);
            std::string primary = SanitizeSttLanguageCode(m_offloadConfig.sttLanguage);
            if (primary.empty()) primary = "en";
            const std::string secondary = SanitizeSttLanguageCode(m_offloadConfig.sttSecondaryLanguage);
            effectiveMode = ComputeEffectiveSttLangMode(
                requestedMode, primary, secondary, allowAuto);
            offload = m_serverAudio;
        }
        if (offload) {
            offload->SetPlayerSttLangMode(playerGuid, effectiveMode);
        }
        return SendSttLangAckToPlayer(player);
    }

    if (parts[1] == "PARTY_VOICE") {
        if (parts.size() != 3) return false;
        if (parts[2] != "0" && parts[2] != "1") return false;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_playerPartyVoiceEnabled[playerGuid] = (parts[2] == "1");
        }
        return SendPartyVoiceAckToPlayer(player);
    }

    if (parts[1] == "SELF_VOICE") {
        if (parts.size() != 3) return false;
        if (parts[2] != "0" && parts[2] != "1") return false;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_playerSelfVoiceEnabled[playerGuid] = (parts[2] == "1");
        }
        return SendSelfVoiceAckToPlayer(player);
    }

    if (parts[1] == "PROX_HUMAN") {
        if (parts.size() != 3) return false;
        if (parts[2] != "0" && parts[2] != "1") return false;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_playerProxHumanVoices[playerGuid] = (parts[2] == "1");
        }
        return SendProxHumanAckToPlayer(player);
    }

    if (parts[1] == "VOICE_PROFILE") {
        if (parts.size() != 3) return false;
        std::string vitsKey;
        std::string displayToken;
        if (!NormalizeClientVitsProfile(parts[2], vitsKey, displayToken)) return false;
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            if (vitsKey.empty()) {
                m_playerVitsProfile.erase(playerGuid);
            } else {
                m_playerVitsProfile[playerGuid] = vitsKey;
            }
        }
        if (m_debugLogging) {
            sLog.Out(LOG_BASIC, LOG_LVL_MINIMAL,
                     "[mod-twow-voice-integration][DBG] VOICE_PROFILE guid=%llu profile=%s",
                     static_cast<unsigned long long>(playerGuid),
                     displayToken.c_str());
        }
        return SendVoiceProfileAckToPlayer(player);
    }

    if (parts[1] == "PLAY_ACK") {
        if (parts.size() != 4) return false;
        if (!IsSafeAddonToken(parts[2], 32)) return false;
        if (parts[3] != "start" && parts[3] != "done" && parts[3] != "fail") return false;
        return HandlePlayAck(player, parts[2], parts[3]);
    }

    if (parts[1] == "CMD_CONFIRM") {
        if (parts.size() != 4) return false;
        if (!IsSafeAddonToken(parts[2], 32)) return false;
        if (parts[3] != "accept" && parts[3] != "decline") return false;

        const std::uint64_t currentEpoch = CurrentSessionEpoch(playerGuid);
        const VoiceConfirmResult confirmation = m_router.ResolvePendingConfirmation(
            parts[2], playerGuid, currentEpoch, parts[3], nowMs);

        std::string status = "expired";
        std::string detail = confirmation.detail.empty()
            ? std::string("no_pending_confirmation") : confirmation.detail;
        if (confirmation.outcome == VoiceConfirmOutcome::Accepted) {
            const bool dispatched = DispatchCanonicalBotCommandWorldThread(player, confirmation.canonicalArgs);
            status = dispatched ? "ok" : "rejected";
            detail = dispatched ? "confirmed" : "dispatcher_rejected";
            if (!dispatched) player->SendSysMessage("Voice command refused: dispatcher rejected confirmed command.");
            sLog.Out(LOG_BASIC, LOG_LVL_DETAIL,
                "[mod-twow-voice-integration] voice confirmation requester=%llu intent=%s prompt=%s outcome=%s",
                static_cast<unsigned long long>(playerGuid),
                VoiceIntentName(confirmation.intent), parts[2].c_str(),
                dispatched ? "confirmed_dispatched" : "confirmed_refused");
        } else if (confirmation.outcome == VoiceConfirmOutcome::Declined) {
            status = "rejected";
            detail = "confirmation_declined";
        } else if (confirmation.outcome == VoiceConfirmOutcome::Expired) {
            status = "expired";
            detail = "confirmation_expired";
        } else {
            status = "expired";
            detail = "no_pending_confirmation";
        }
        std::string ackFrame;
        if (!EncodeCmdAckFrame(parts[2], status, VoiceIntentName(confirmation.intent),
                               detail, ackFrame)) {
            return false;
        }
        return SendFrameToPlayer(player, ackFrame);
    }

    return false;
}

bool VoiceIntegrationModule::OnExplicitVtwv(Player* player, const std::string& frame) {
    if (!player || !IsEnabled()) return false;
    if (frame.empty() || frame.size() > 251) return false;
    return HandleClientControlFrame(player, frame);
}

bool VoiceIntegrationModule::OnAddonMessage(Player* player, const std::string& message) {
    if (!player) return false;
    if (message.size() < 4 || message.compare(0, 4, "TWV\t") != 0) return false;
    if (!IsEnabled()) return true;
    const std::string frame = message.substr(4);
    if (frame.empty()) return true;
    HandleClientControlFrame(player, frame);
    return true;
}

void VoiceIntegrationModule::SetCloudResultHandler(std::function<void(const CloudAudioResult&)> handler) {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    m_cloudResultHandler = handler;
}

void VoiceIntegrationModule::EmitCloudTextFallbackNotice(std::uint64_t requesterGuid,
                                                         const std::string& detail) {
    if (requesterGuid == 0) return;
    Player* player = ObjectAccessor::FindPlayer(ObjectGuid(requesterGuid));
    if (!player) return;
    WorldSession* session = player->GetSession();
    if (!session || session->IsHeadless() || !session->HasNetworkTransport() ||
        session->GetPlayer() != player) {
        return;
    }

    std::string safeDetail;
    for (std::size_t i = 0; i < detail.size() && safeDetail.size() < 64; ++i) {
        const unsigned char ch = static_cast<unsigned char>(detail[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-';
        if (ok) safeDetail.push_back(static_cast<char>(ch));
    }
    if (safeDetail.empty()) safeDetail = "cloud_unavailable";

    VoicePreset preset = VoicePreset::Hybrid;
    std::uint32_t flags = 0;
    std::string catalog;
    bool optInRequired = true;
    const std::uint32_t accountId = session->GetAccountId();
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        preset = m_policyPreset;
        catalog = m_catalogVersion;
        optInRequired = m_cloudOptInRequired;
        bool optedIn = false;
        std::unordered_map<std::uint32_t, AccountConsentState>::const_iterator it =
            m_accountConsent.find(accountId);
        if (it != m_accountConsent.end()) optedIn = it->second.cloudAudioOptIn;
        flags = ComputePolicyFlagsLocked(optedIn);
    }
    flags |= EXT_POLICY_FLAG_CLOUD_DISABLED | EXT_POLICY_FLAG_TEXT_ONLY;

    // Emit an explicit V1|POLICY notice (accepted by the client as an alias for V1|CAPS) so the
    // client deterministically shows text fallback; never silently falls back to paid cloud calls.
    std::string capsFrame;
    if (EncodeServerCapsFrame(preset, flags, catalog, optInRequired, capsFrame) &&
        capsFrame.compare(0, 8, "V1|CAPS|") == 0) {
        const std::string policyFrame = std::string("V1|POLICY|") + capsFrame.substr(8);
        if (policyFrame.size() + 4 <= kMaxAddonFrameBytes)
            SendFrameToPlayer(player, policyFrame);
    }
    const std::string notice = "Voice audio unavailable (" + safeDetail + "); using text chat.";
    player->SendSysMessage(notice.c_str());
}

bool VoiceIntegrationModule::RequestCloudAudio(Player* player,
                                               const CloudAudioRequest& request,
                                               std::string* outDetail) {
    if (!player) {
        if (outDetail) *outDetail = "requester_missing";
        return false;
    }
    const std::uint64_t playerGuid = player->GetObjectGuid().GetRawValue();
    WorldSession* session = player->GetSession();
    if (playerGuid == 0 || !session || session->IsHeadless() ||
        !session->HasNetworkTransport() || session->GetPlayer() != player) {
        if (outDetail) *outDetail = "requester_session_invalid";
        return false;
    }
    if (!IsEnabled()) {
        if (outDetail) *outDetail = "module_disabled";
        EmitCloudTextFallbackNotice(playerGuid, "module_disabled");
        return false;
    }

    // Bounded caller-side guards before handing to the async adapter (which re-validates all
    // policy, consent, spend cap, model and rate gates under its own lock).
    if (request.kind == CloudAudioJobKind::Stt &&
        request.audioBytes.size() > 64u * 1024u * 1024u) {
        if (outDetail) *outDetail = "stt_audio_too_large";
        EmitCloudTextFallbackNotice(playerGuid, "stt_audio_too_large");
        return false;
    }
    if (request.kind == CloudAudioJobKind::Tts && request.text.size() > 4096u) {
        if (outDetail) *outDetail = "tts_text_too_long";
        EmitCloudTextFallbackNotice(playerGuid, "tts_text_too_long");
        return false;
    }

    CloudAudioRequest bound = request;
    bound.requesterGuid = playerGuid;
    std::string detail;
    const VoiceError error = SubmitCloudAudioJob(bound, &detail);
    if (outDetail) *outDetail = detail;
    if (error != VoiceError::Ok) {
        EmitCloudTextFallbackNotice(playerGuid,
            detail.empty() ? std::string("cloud_unavailable") : detail);
        return false;
    }
    return true;
}

VoiceError VoiceIntegrationModule::SubmitCloudAudioJob(const CloudAudioRequest& request, std::string* outDetail) {
    std::shared_ptr<CloudAudioAdapter> cloud;
    std::uint32_t accountId = 0;
    bool accountOptIn = false;
    std::string disclosureVersion;
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        if (!m_enabled) {
            if (outDetail) *outDetail = "module_disabled";
            return VoiceError::DisallowedByServerPolicy;
        }
        std::unordered_map<std::uint64_t, std::uint32_t>::const_iterator accountIt =
            m_playerAccounts.find(request.requesterGuid);
        if (accountIt == m_playerAccounts.end() || accountIt->second == 0) {
            if (outDetail) *outDetail = "account_not_bound";
            return VoiceError::UnauthorizedSession;
        }
        accountId = accountIt->second;
        std::unordered_map<std::uint32_t, AccountConsentState>::const_iterator consentIt =
            m_accountConsent.find(accountId);
        if (consentIt != m_accountConsent.end()) {
            accountOptIn = consentIt->second.cloudAudioOptIn;
            disclosureVersion = consentIt->second.disclosureVersion;
        }
        cloud = m_cloud;
    }
    if (!cloud) {
        if (outDetail) *outDetail = "cloud_adapter_not_initialized";
        return VoiceError::ProviderUnavailable;
    }
    CloudAudioRequest bound = request;
    bound.accountId = accountId;
    bound.accountOptIn = accountOptIn;
    bound.optInDisclosureVersion = accountOptIn ? disclosureVersion : std::string();
    return cloud->Submit(bound, outDetail);
}

VoiceIntegrationEngine& VoiceIntegrationModule::Engine() {
    return m_engine;
}

VoiceCommandRouter& VoiceIntegrationModule::Router() {
    return m_router;
}

void RegisterVoiceIntegrationScripts() {
    new VoiceIntegrationWorldScript();
    new VoiceIntegrationPlayerScript();
    new VoiceIntegrationServerScript();
    new VoiceIntegrationCommandScript();
}

} // namespace twow_voice

// Module script loader expected by core modules/CMakeLists.txt for `mod-twow-voice-integration`.
void Addmod_twow_voice_integrationScripts() {
    twow_voice::RegisterVoiceIntegrationScripts();
}
