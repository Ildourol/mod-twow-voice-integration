#pragma once
// mod-twow-voice-integration - Azeroth Voices Tap, TWV Addon Metadata Push, and module facade.
// C++14-clean. The engine part of this header has no core dependencies so unit tests can include
// it standalone; the thin core script adapters live in VoiceIntegrationModule.cpp.

#include "TwowVoice/VoiceProtocol.hpp"
#include "VoiceParityHelpers.h"
#include "TwowVoice/VoiceConfig.hpp"
#include "TwowVoice/AddonFrameCodec.hpp"
#include "TwowVoice/ServerAudioBus.hpp"
#include "CloudAudioAdapter.h"
#include "ServerAudioPipeline.h"
#include "VoiceCommandRouter.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

class Player;

namespace twow_voice {

class StandaloneOffloadServer;

// SERVERHOOK_CAN_PACKET_SEND contract (core WorldSession::SendPacket):
// returning false makes the core treat the packet as handled by a script and DROP it. The
// integration tap is observe-only and MUST return true unconditionally in every path.
inline bool CanPacketSendMustReturnTrue() noexcept { return true; }

// Client -> server control transport fallback: `.vtwv <frame>` chat-command-shaped SAY line.
// Distinct from mod-twow-proximity-voice's `.voice` command (no collision). Case-insensitive
// prefix followed by whitespace or end of message.
inline bool IsVtwvChatControlPrefix(const std::string& message) {
    static const char kPrefix[] = ".vtwv";
    static const std::size_t kPrefixLen = 5;
    if (message.size() < kPrefixLen) return false;
    for (std::size_t i = 0; i < kPrefixLen; ++i) {
        const unsigned char a = static_cast<unsigned char>(message[i]);
        const unsigned char b = static_cast<unsigned char>(kPrefix[i]);
        const unsigned char la = (a >= 'A' && a <= 'Z') ? static_cast<unsigned char>(a - 'A' + 'a') : a;
        if (la != b) return false;
    }
    if (message.size() == kPrefixLen) return true;
    return message[kPrefixLen] == ' ' || message[kPrefixLen] == '\t' ||
           message[kPrefixLen] == '\r' || message[kPrefixLen] == '\n';
}

inline std::string ExtractVtwvChatControlFrame(const std::string& message) {
    if (message.size() <= 5) return std::string();
    std::size_t begin = 5;
    while (begin < message.size() &&
           (message[begin] == ' ' || message[begin] == '\t' ||
            message[begin] == '\r' || message[begin] == '\n')) {
        ++begin;
    }
    std::size_t end = message.size();
    while (end > begin &&
           (message[end - 1] == ' ' || message[end - 1] == '\t' ||
            message[end - 1] == '\r' || message[end - 1] == '\n')) {
        --end;
    }
    return message.substr(begin, end - begin);
}

inline std::uint64_t NextAutoEngineBootEpoch() {
    static std::atomic<std::uint64_t> counter(0);
    const std::uint64_t tick = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    const std::uint64_t seq = counter.fetch_add(1) + 1;
    std::uint64_t epoch = (tick & 0x00FFFFFFFFFFFFFFULL) ^ (seq * 0x9E3779B97F4A7C15ULL);
    if (epoch == 0) epoch = seq ? seq : 1;
    // Keep decimal representation compact enough for b<epoch>-v<seq> within 32 chars.
    epoch %= 1000000000000000ULL;
    if (epoch == 0) epoch = 1;
    return epoch;
}

inline std::string LowerAsciiCopy(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(in[i]);
        out.push_back(static_cast<char>((ch >= 'A' && ch <= 'Z') ? (ch - 'A' + 'a') : ch));
    }
    return out;
}

inline bool EqualsIgnoreCaseAscii(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return true;
}

inline std::string StripControlCharsForVoice(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (std::size_t i = 0; i < in.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(in[i]);
        if (ch == '\r' || ch == '\n' || ch == '\t') {
            out.push_back(' ');
        } else if (ch < 0x20 || ch == 0x7F) {
            continue;
        } else {
            out.push_back(static_cast<char>(ch));
        }
    }
    return out;
}

// Truncate at a UTF-8 character boundary so we never emit a split multibyte sequence.
inline std::string TruncateUtf8Bytes(const std::string& in, std::size_t maxBytes) {
    if (in.size() <= maxBytes) return in;
    std::size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(in[cut]) & 0xC0) == 0x80) --cut;
    return in.substr(0, cut);
}

// Extended server policy flag bits documented by the client protocol (TwowVoiceProtocol.lua).
// The shared ServerPolicyFlags enum in AddonFrameCodec.hpp covers bits 0..5; these higher bits
// are emitted numerically in V1|CAPS / V1|POLICY when cloud audio is unavailable.
enum ExtendedVoicePolicyFlags : std::uint32_t {
    EXT_POLICY_FLAG_CLOUD_DISABLED = 0x0040,
    EXT_POLICY_FLAG_TEXT_ONLY      = 0x0080,
    EXT_POLICY_FLAG_STT_DISABLED   = 0x0100,
    EXT_POLICY_FLAG_TTS_DISABLED   = 0x0200,
    EXT_POLICY_FLAG_SERVER_OFFLOAD = 0x1000,
    EXT_POLICY_FLAG_STT_AUTO_ALL_CHANNELS = 0x2000,
    EXT_POLICY_FLAG_ALLOW_BOT_VOICE = 0x4000,
    EXT_POLICY_FLAG_HUMAN_VOICE_PROXIMITY = 0x8000
};
static constexpr std::uint32_t kPolicyHumanVoiceProximity = EXT_POLICY_FLAG_HUMAN_VOICE_PROXIMITY;

// Map WoW chat language enum (SharedDefines.h LANG_*) to a safe BCP-47-style language tag
// instead of hard-coding "en". Universal/Common and unknown ids fall back to "en"; fantasy
// languages use RFC 5646 private-use tags accepted by AddonFrameCodec IsSafeAddonLang.
inline std::string WowLangIdToBcp47(std::uint32_t langId) {
    switch (langId) {
        case 0u: return "en";              // LANG_UNIVERSAL
        case 1u: return "x-orc";           // LANG_ORCISH
        case 2u: return "x-darnassian";    // LANG_DARNASSIAN
        case 3u: return "x-taurahe";       // LANG_TAURAHE
        case 6u: return "x-dwarvish";      // LANG_DWARVISH
        case 7u: return "en";              // LANG_COMMON
        case 8u: return "x-demonic";       // LANG_DEMONIC
        case 9u: return "x-titan";         // LANG_TITAN
        case 10u: return "x-thalassian";   // LANG_THALASSIAN
        case 11u: return "x-draconic";     // LANG_DRACONIC
        case 12u: return "x-kalimag";      // LANG_KALIMAG
        case 13u: return "x-gnomish";      // LANG_GNOMISH
        case 14u: return "x-troll";        // LANG_TROLL
        case 33u: return "x-gutter";       // LANG_GUTTERSPEAK
        default: return "en";
    }
}

// Defense-in-depth boundary sanitizer for delivered LLM/NPC/bot text forwarded to metadata/TTS:
// strips control characters, bounds UTF-8 bytes, and applies the SanitizeCommandLikeChat guard
// (leading space before single '.'/'!' while preserving '..'/'!!').
inline std::string SanitizeVoiceText(const std::string& in) {
    std::string text = StripControlCharsForVoice(in);
    text = StripWowMarkupForVoice(text);
    text = SanitizeCommandLikeChat(text);
    text = TruncateUtf8Bytes(text, kMaxSpokenTextBytes);
    return text;
}

struct SpeakerVoiceProfile {
    std::string speakerKey;
    std::string slotId;
    std::uint8_t variantId = 0;
    std::uint16_t catalogVersion = 1;
};

inline bool IsSafeSpeakerSlotId(const std::string& slotId) {
    if (slotId.empty() || slotId.size() > 32) return false;
    for (std::size_t i = 0; i < slotId.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(slotId[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

inline std::string FormatSpeakerVoiceKey(const std::string& slotId, std::uint8_t variantId) {
    return slotId + ":v" + std::to_string(static_cast<unsigned>(variantId % 3u));
}

// Deterministically selects a canonical PocketTTS catalog take ("<take>:v<0..2>") matching
// the speaker's WoW race and gender (0=Male, 1=Female), so female bots/NPCs always get female
// voices and each race gets race-authentic takes aligned with TtsWorker VoiceCatalog::kBuckets.
inline void ResolveRaceGenderVoiceTake(std::uint64_t seedBasis,
                                       std::uint8_t raceId,
                                       std::uint8_t gender,
                                       bool hasRaceGender,
                                       std::string& outSlotId,
                                       std::uint8_t& outVariantId) {
    static const char* const kMaleTakesAll[] = {
        "r2_human_m_a", "r2_human_m_b",
        "r3_orc_m_a", "r3_orc_m_b", "r3_orc_m_c",
        "r3_dwarf_m_a", "r3_dwarf_m_b", "r3_dwarf_m_d",
        "r2_nightelf_m_a", "r2_nightelf_m_b",
        "r2_undead_m_a",
        "r2_tauren_m_a", "r2_tauren_m_b",
        "r2_gnome_m_a", "r2_gnome_m_b",
        "r2_troll_m_a", "r2_troll_m_b",
        "r2_bloodelf_m_a", "r2_bloodelf_m_b",
        "r2_draenei_m_b"
    };
    static const char* const kFemaleTakesAll[] = {
        "r2_human_f_a", "r2_human_f_b",
        "r2_orc_f_a", "r2_orc_f_b",
        "r2_dwarf_f_b",
        "r3_nightelf_f_a", "r3_nightelf_f_b", "r3_nightelf_f_c", "r3_nightelf_f_d",
        "r2_undead_f_a", "r2_undead_f_b",
        "r2_tauren_f_b",
        "r2_gnome_f_a", "r2_gnome_f_b",
        "r2_troll_f_a", "r2_troll_f_b",
        "r2_bloodelf_f_a", "r2_bloodelf_f_b",
        "r2_draenei_f_a", "r2_draenei_f_b"
    };
    static const char* const kHumanM[] = { "r2_human_m_a", "r2_human_m_b" };
    static const char* const kHumanF[] = { "r2_human_f_a", "r2_human_f_b" };
    static const char* const kOrcM[] = { "r3_orc_m_a", "r3_orc_m_b", "r3_orc_m_c" };
    static const char* const kOrcF[] = { "r2_orc_f_a", "r2_orc_f_b" };
    static const char* const kDwarfM[] = { "r3_dwarf_m_a", "r3_dwarf_m_b", "r3_dwarf_m_d" };
    static const char* const kDwarfF[] = { "r2_dwarf_f_b" };
    static const char* const kNightElfM[] = { "r2_nightelf_m_a", "r2_nightelf_m_b" };
    static const char* const kNightElfF[] = { "r3_nightelf_f_a", "r3_nightelf_f_b", "r3_nightelf_f_c", "r3_nightelf_f_d" };
    static const char* const kUndeadM[] = { "r2_undead_m_a" };
    static const char* const kUndeadF[] = { "r2_undead_f_a", "r2_undead_f_b" };
    static const char* const kTaurenM[] = { "r2_tauren_m_a", "r2_tauren_m_b" };
    static const char* const kTaurenF[] = { "r2_tauren_f_b" };
    static const char* const kGnomeM[] = { "r2_gnome_m_a", "r2_gnome_m_b" };
    static const char* const kGnomeF[] = { "r2_gnome_f_a", "r2_gnome_f_b" };
    static const char* const kTrollM[] = { "r2_troll_m_a", "r2_troll_m_b" };
    static const char* const kTrollF[] = { "r2_troll_f_a", "r2_troll_f_b" };
    static const char* const kGoblinM[] = { "r2_gnome_m_a", "r2_gnome_m_b", "r2_troll_m_a", "r2_troll_m_b" };
    static const char* const kGoblinF[] = { "r2_gnome_f_a", "r2_gnome_f_b", "r2_troll_f_a", "r2_troll_f_b" };
    static const char* const kBloodElfM[] = { "r2_bloodelf_m_a", "r2_bloodelf_m_b" };
    static const char* const kBloodElfF[] = { "r2_bloodelf_f_a", "r2_bloodelf_f_b" };
    static const char* const kDraeneiM[] = { "r2_draenei_m_b" };
    static const char* const kDraeneiF[] = { "r2_draenei_f_a", "r2_draenei_f_b" };

    std::uint8_t buf[10];
    for (int i = 0; i < 8; ++i) {
        buf[i] = static_cast<std::uint8_t>((seedBasis >> (i * 8)) & 0xFFu);
    }
    buf[8] = raceId;
    buf[9] = gender;
    const std::uint64_t h = Fnv1a64(reinterpret_cast<const char*>(buf), sizeof(buf));

    const bool female = (gender == 1u);
    const char* const* pool = nullptr;
    std::size_t count = 0;

    if (hasRaceGender) {
        switch (raceId) {
            case 1u:  pool = female ? kHumanF : kHumanM; count = female ? 2u : 2u; break;
            case 2u:  pool = female ? kOrcF : kOrcM; count = female ? 2u : 3u; break;
            case 3u:  pool = female ? kDwarfF : kDwarfM; count = female ? 1u : 3u; break;
            case 4u:  pool = female ? kNightElfF : kNightElfM; count = female ? 4u : 2u; break;
            case 5u:  pool = female ? kUndeadF : kUndeadM; count = female ? 2u : 1u; break;
            case 6u:  pool = female ? kTaurenF : kTaurenM; count = female ? 1u : 2u; break;
            case 7u:  pool = female ? kGnomeF : kGnomeM; count = female ? 2u : 2u; break;
            case 8u:  pool = female ? kTrollF : kTrollM; count = female ? 2u : 2u; break;
            case 9u:  pool = female ? kGoblinF : kGoblinM; count = female ? 4u : 4u; break;
            case 10u: pool = female ? kBloodElfF : kBloodElfM; count = female ? 2u : 2u; break;
            case 11u: pool = female ? kDraeneiF : kDraeneiM; count = female ? 2u : 1u; break;
            default: break;
        }
    }
    if (!pool || count == 0u) {
        if (hasRaceGender) {
            pool = female ? kFemaleTakesAll : kMaleTakesAll;
            count = 20u;
        } else {
            const bool pickFemale = ((h >> 8) & 1u) != 0u;
            pool = pickFemale ? kFemaleTakesAll : kMaleTakesAll;
            count = 20u;
        }
    }
    outSlotId = pool[static_cast<std::size_t>(h % count)];
    outVariantId = static_cast<std::uint8_t>((h >> 16) % 3u);
}

// Deterministically selects a Human PocketTTS catalog take ("r2_human_<m|f>_<a|b>:v<0..2>")
// using FNV-1a 64-bit over seedBasis (8 bytes) + clamped gender (1 byte). Never mutates
// m_speakerProfiles or twow_voice_speaker_profiles.
inline void ResolveHumanVoiceTake(std::uint64_t seedBasis,
                                  std::uint8_t gender,
                                  std::string& outSlotId,
                                  std::uint8_t& outVariantId) {
    static const char* const kHumanM[] = { "r2_human_m_a", "r2_human_m_b" };
    static const char* const kHumanF[] = { "r2_human_f_a", "r2_human_f_b" };
    const std::uint8_t clampedGender = (gender == 1u) ? 1u : 0u;
    std::uint8_t buf[9];
    for (int i = 0; i < 8; ++i) {
        buf[i] = static_cast<std::uint8_t>((seedBasis >> (i * 8)) & 0xFFu);
    }
    buf[8] = clampedGender;
    const std::uint64_t h = Fnv1a64(reinterpret_cast<const char*>(buf), sizeof(buf));
    const char* const* pool = (clampedGender == 1u) ? kHumanF : kHumanM;
    outSlotId = pool[static_cast<std::size_t>(h % 2u)];
    outVariantId = static_cast<std::uint8_t>((h >> 16) % 3u);
}

inline std::string FormatEffectiveHumanVoiceKey(std::uint64_t speakerGuid,
                                                const std::string& speakerKey,
                                                std::uint8_t gender) {
    const std::uint64_t seedBasis = (speakerGuid != 0)
        ? speakerGuid
        : Fnv1a64(speakerKey.data(), speakerKey.size());
    std::string slotId;
    std::uint8_t variantId = 0;
    ResolveHumanVoiceTake(seedBasis, gender, slotId, variantId);
    std::string voiceKey = FormatSpeakerVoiceKey(slotId, variantId);
    if (voiceKey.size() > 32) voiceKey.resize(32);
    return voiceKey;
}

struct TappedChatLine {
    std::uint32_t chatMsgType = 0;
    SpeechScope scope = SpeechScope::Say;
    std::uint64_t senderGuid = 0;
    std::string senderName;
    std::string text;
    std::string channelName;
    std::uint32_t language = 0;
    std::uint8_t raceId = 0;
    std::uint8_t gender = 0;
    std::uint8_t hasRaceGender = 0;
    std::uint32_t creatureEntry = 0;
    std::string speakerKey;
};

// CHAT_MSG_WHISPER_INFORM (0x07) is delivered to the whisperer with the RECIPIENT's GUID as the
// packet sender by core (MasterPlayer::Whisper). It is therefore the local player's own outgoing
// echo, never another speaker's speech, and must be excluded from the outbound tap.
inline bool IsOutgoingWhisperEchoChatMsgType(std::uint32_t chatMsgType) noexcept {
    return chatMsgType == 0x07u;
}

class VoiceIntegrationEngine {
public:
    struct Config {
        bool tapEnabled = true;
        bool sinkEnabled = true;
        // World chat audio is OFF by default (product requirement). World-scope lines are dropped
        // by the server tap and sink unless the operator explicitly enables this.
        bool worldChatAudioEnabled = false;
        std::string worldChannelName = "World";
        std::size_t maxPendingPerRecipient = 64;
        std::size_t maxPendingTotal = 512;
        std::size_t dedupeCapacity = 1024;
        std::uint64_t dedupeTtlMs = 1000;
        std::uint64_t pushTtlMs = 5000;
        std::size_t maxFramesPerFlush = 64;
        std::uint64_t bootEpoch = 0; // 0 => auto-assign unique per engine/boot
    };

    struct OutboundFrame {
        std::uint64_t recipientGuid = 0;
        std::string frame; // body only; Player::SendAddonMessage("TWV", frame) adds "TWV\t"
    };

    struct Stats {
        std::uint64_t tapped = 0;
        std::uint64_t deduped = 0;
        std::uint64_t queued = 0;
        std::uint64_t framesFlushed = 0;
        std::uint64_t droppedOverflow = 0;
        std::uint64_t droppedEncode = 0;
        std::uint64_t expired = 0;
    };

    VoiceIntegrationEngine() : m_bootEpoch(NextAutoEngineBootEpoch()) {}

    static bool CanPacketSendReturnValue() noexcept { return true; }

    std::uint64_t BootEpoch() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_bootEpoch;
    }

    void Configure(const Config& config) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_config = config;
        if (m_config.bootEpoch != 0) m_bootEpoch = m_config.bootEpoch;
        if (m_bootEpoch == 0) m_bootEpoch = NextAutoEngineBootEpoch();
        if (m_config.maxPendingPerRecipient == 0) m_config.maxPendingPerRecipient = 1;
        if (m_config.maxPendingTotal == 0) m_config.maxPendingTotal = 1;
        if (m_config.dedupeCapacity == 0) m_config.dedupeCapacity = 1;
        if (m_config.maxFramesPerFlush == 0) m_config.maxFramesPerFlush = 1;
    }

    Config ConfigSnapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_config;
    }

    // Thread-safe: may be called from CanPacketSend on any core thread (map, AsyncPackets,
    // ChannelBroadcaster, world). Never touches core objects, never calls SendAddonMessage.
    // Returns true when the line was accepted into the bounded push queue.
    bool OnOutboundChatTap(std::uint64_t recipientGuid, const TappedChatLine& line,
                           std::uint64_t nowMs, VoiceLineMetadata* outAccepted = nullptr) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_config.tapEnabled || recipientGuid == 0) return false;

        // LANG_ADDON is filtered in the core adapter before this call as a hard loop guard.
        if (line.scope < SpeechScope::Say || line.scope > SpeechScope::World) return false;
        if (line.scope == SpeechScope::World) {
            // World chat audio is off unless explicitly enabled by server config; reject before
            // dedupe/message-id allocation.
            if (!m_config.worldChatAudioEnabled) return false;
            if (!EqualsIgnoreCaseAscii(line.channelName, m_config.worldChannelName)) {
                return false;
            }
        }
        if (line.text.empty()) return false;

        const std::string sanitized = SanitizeVoiceText(line.text);
        if (sanitized.empty()) return false;

        const std::string dedupeKey = BuildTapDedupeKey(recipientGuid, line, sanitized);
        if (IsDuplicateOrRememberLocked(dedupeKey, nowMs)) {
            ++m_stats.deduped;
            return false;
        }
        ++m_stats.tapped;

        VoiceLineMetadata meta;
        meta.version = kProtocolVersion;
        meta.msgId = NextMsgIdLocked();
        meta.speakerGuid = line.senderGuid;
        if (meta.speakerGuid == 0) return false;
        meta.scope = line.scope;
        std::string speakerKey = line.speakerKey;
        if (speakerKey.empty()) {
            if (line.creatureEntry != 0) {
                speakerKey = "creature:" + std::to_string(line.creatureEntry);
            } else {
                speakerKey = "guid:" + std::to_string(line.senderGuid);
            }
        }
        std::string voiceKey;
        ResolveOrAssignVoiceKeyLocked(
            speakerKey,
            line.senderGuid,
            line.raceId,
            line.gender,
            line.hasRaceGender != 0u,
            voiceKey);
        if (voiceKey.size() > 32) voiceKey.resize(32);
        meta.voiceKey = voiceKey;
        meta.lang = WowLangIdToBcp47(line.language);
        meta.tsMs = nowMs;
        meta.expiryMs = kDefaultUtteranceExpiryMs;
        meta.flags = (line.scope == SpeechScope::NpcSay || line.scope == SpeechScope::NpcYell)
            ? static_cast<std::uint16_t>(LINE_FLAG_IS_NPC)
            : static_cast<std::uint16_t>(LINE_FLAG_NONE);
        meta.text = sanitized;

        const bool accepted = EnqueueMetadataLocked(recipientGuid, meta, nowMs);
        if (accepted && outAccepted != nullptr) {
            *outAccepted = meta;
        }
        return accepted;
    }

    // Optional direct sink entry point for the approval-gated AV observer patch. Callers pass the
    // final delivered text (after StripSpeakerPrefix) and the recipient player GUID. This method
    // still applies SanitizeVoiceText and bounded TWV encoding. Do not combine with the packet tap
    // for the same line (choose one source of truth to avoid duplicate TTS playback).
    bool PublishDeliveredLine(std::uint64_t recipientGuid,
                              const VoiceLineMetadata& input,
                              std::uint64_t nowMs) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_config.sinkEnabled || recipientGuid == 0) return false;

        VoiceLineMetadata meta = input;
        if (meta.version != kProtocolVersion) return false;
        if (meta.scope > SpeechScope::World) return false;
        if (meta.scope == SpeechScope::World && !m_config.worldChatAudioEnabled) return false;
        if (meta.speakerGuid == 0) return false;
        if (meta.msgId.empty() || meta.msgId.size() > 32) {
            meta.msgId = NextMsgIdLocked();
        } else if (!IsSafeMsgId(meta.msgId)) {
            return false;
        }
        if (meta.voiceKey.size() > 32) meta.voiceKey.resize(32);
        if (meta.lang.size() > 16) meta.lang.resize(16);
        meta.text = SanitizeVoiceText(meta.text);
        if (meta.text.empty()) return false;
        if (meta.expiryMs == 0 || meta.expiryMs > 30000) meta.expiryMs = kDefaultUtteranceExpiryMs;
        if (meta.tsMs == 0) meta.tsMs = nowMs;

        const std::string dedupeKey = "sink|" + std::to_string(recipientGuid) + "|" + meta.msgId;
        if (IsDuplicateOrRememberLocked(dedupeKey, nowMs)) {
            ++m_stats.deduped;
            return false;
        }
        ++m_stats.tapped;
        return EnqueueMetadataLocked(recipientGuid, meta, nowMs);
    }

    // World thread: pops at most maxFrames encoded frames without holding the lock during the
    // caller's Player::SendAddonMessage() calls (which re-enter SERVERHOOK_CAN_PACKET_SEND).
    std::vector<OutboundFrame> DequeueFramesForFlush(std::uint64_t nowMs, std::size_t maxFrames) {
        std::vector<OutboundFrame> out;
        std::lock_guard<std::mutex> lock(m_mutex);
        if (maxFrames == 0) maxFrames = m_config.maxFramesPerFlush;

        while (!m_pending.empty() && m_pending.front().expiresMs <= nowMs) {
            DropFrontPendingLocked();
            ++m_stats.expired;
        }

        while (!m_pending.empty() && out.size() < maxFrames) {
            PendingPush& push = m_pending.front();
            while (push.nextFrame < push.frames.size() && out.size() < maxFrames) {
                OutboundFrame frame;
                frame.recipientGuid = push.recipientGuid;
                frame.frame = push.frames[push.nextFrame++];
                out.push_back(frame);
                ++m_stats.framesFlushed;
            }
            if (push.nextFrame >= push.frames.size()) {
                DropFrontPendingLocked();
            } else {
                break; // frame budget exhausted mid-message; resume next tick in order
            }
        }
        return out;
    }

    Stats StatsSnapshot() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_stats;
    }

    std::size_t PendingPushCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pending.size();
    }

    // Drop queued TWV push lines for one recipient (logout/map change). Returns removed count.
    std::size_t DropPendingForRecipient(std::uint64_t recipientGuid) {
        if (recipientGuid == 0) return 0;
        std::lock_guard<std::mutex> lock(m_mutex);
        std::deque<PendingPush> kept;
        std::size_t removed = 0;
        for (std::deque<PendingPush>::const_iterator it = m_pending.begin(); it != m_pending.end(); ++it) {
            if (it->recipientGuid == recipientGuid) {
                ++removed;
            } else {
                kept.push_back(*it);
            }
        }
        m_pending.swap(kept);
        m_pendingPerRecipient.erase(recipientGuid);
        return removed;
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pending.clear();
        m_pendingPerRecipient.clear();
        m_dedupe.clear();
        m_dedupeOrder.clear();
        // Keep m_nextMsgSeq monotonic and m_bootEpoch stable: reload clears queues but must never
        // reissue msgIds that the client 60-second dedupe cache would still remember.
        // Preserve m_speakerProfiles so assigned/SQL-pinned bot voices never alter across reloads.
        m_stats = Stats();
    }

    void LoadSpeakerProfiles(const std::vector<SpeakerVoiceProfile>& profiles) {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (std::size_t i = 0; i < profiles.size(); ++i) {
            const SpeakerVoiceProfile& p = profiles[i];
            if (p.speakerKey.empty() || p.speakerKey.size() > 64 || !IsSafeSpeakerSlotId(p.slotId)) {
                continue;
            }
            SpeakerVoiceProfile clean;
            clean.speakerKey = p.speakerKey;
            clean.slotId = p.slotId;
            clean.variantId = static_cast<std::uint8_t>(p.variantId % 3u);
            clean.catalogVersion = p.catalogVersion == 0 ? 1u : p.catalogVersion;
            if (m_speakerProfiles.size() >= 100000u &&
                m_speakerProfiles.find(clean.speakerKey) == m_speakerProfiles.end()) {
                continue;
            }
            m_speakerProfiles[clean.speakerKey] = clean;
        }
    }

    std::string EnsureSpeakerProfile(const std::string& speakerKey,
                                     std::uint64_t seedGuid,
                                     std::uint8_t raceId,
                                     std::uint8_t gender,
                                     bool hasRaceGender) {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::string voiceKey;
        ResolveOrAssignVoiceKeyLocked(speakerKey, seedGuid, raceId, gender, hasRaceGender, voiceKey);
        return voiceKey;
    }

    std::vector<SpeakerVoiceProfile> DequeuePendingSpeakerProfileSaves(std::size_t maxItems) {
        std::vector<SpeakerVoiceProfile> out;
        if (maxItems == 0) maxItems = 128;
        std::lock_guard<std::mutex> lock(m_mutex);
        while (!m_pendingProfileSaves.empty() && out.size() < maxItems) {
            out.push_back(m_pendingProfileSaves.front());
            m_pendingProfileSaves.pop_front();
        }
        return out;
    }

    std::size_t SpeakerProfileCount() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_speakerProfiles.size();
    }

private:
    struct PendingPush {
        std::uint64_t recipientGuid = 0;
        std::vector<std::string> frames;
        std::size_t nextFrame = 0;
        std::uint64_t expiresMs = 0;
    };

    struct DedupeEntry {
        std::uint64_t expiresMs = 0;
        std::list<std::string>::iterator orderIt;
    };

    static bool IsSafeMsgId(const std::string& msgId) {
        if (msgId.empty() || msgId.size() > 32) return false;
        for (std::size_t i = 0; i < msgId.size(); ++i) {
            const unsigned char ch = static_cast<unsigned char>(msgId[i]);
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
            if (!ok) return false;
        }
        return true;
    }

    std::string BuildTapDedupeKey(std::uint64_t recipientGuid,
                                  const TappedChatLine& line,
                                  const std::string& sanitizedText) const {
        std::ostringstream oss;
        oss << recipientGuid << "|" << line.senderGuid << "|"
            << static_cast<unsigned>(line.scope) << "|" << line.chatMsgType << "|"
            << line.senderName << "|"
            << Fnv1a64(sanitizedText.data(), sanitizedText.size());
        return oss.str();
    }

    std::string NextMsgIdLocked() {
        ++m_nextMsgSeq;
        std::ostringstream oss;
        oss << "b" << m_bootEpoch << "-v" << m_nextMsgSeq;
        std::string id = oss.str();
        if (id.size() > 32) id.resize(32);
        return id;
    }

    bool IsDuplicateOrRememberLocked(const std::string& key, std::uint64_t nowMs) {
        std::unordered_map<std::string, DedupeEntry>::iterator it = m_dedupe.find(key);
        if (it != m_dedupe.end()) {
            if (it->second.expiresMs > nowMs) return true;
            std::list<std::string>::iterator orderIt = it->second.orderIt;
            if (orderIt != m_dedupeOrder.end()) m_dedupeOrder.erase(orderIt);
            m_dedupe.erase(it);
        }
        // Capacity eviction: oldest insertion at the back.
        while (m_dedupe.size() >= m_config.dedupeCapacity && !m_dedupeOrder.empty()) {
            const std::string oldestKey = m_dedupeOrder.back();
            m_dedupeOrder.pop_back();
            m_dedupe.erase(oldestKey);
        }
        m_dedupeOrder.push_front(key);
        DedupeEntry entry;
        entry.expiresMs = nowMs + m_config.dedupeTtlMs;
        entry.orderIt = m_dedupeOrder.begin();
        m_dedupe[key] = entry;
        return false;
    }

    bool EnqueueMetadataLocked(std::uint64_t recipientGuid,
                               const VoiceLineMetadata& meta,
                               std::uint64_t nowMs) {
        std::vector<std::string> frames;
        VoiceError encodeErr = VoiceError::Ok;
        if (!EncodeVoiceLineAddonFrames(meta, frames, encodeErr) || frames.empty()) {
            ++m_stats.droppedEncode;
            return false;
        }
        // EncodeVoiceLineAddonFrames already enforces body+4 <= 255 and <= 16 chunks; re-check
        // defensively because wire bytes are prefix("TWV") + '\t' + frame.
        const std::size_t prefixWithTab = std::string(kAddonPrefix).size() + 1;
        if (frames.size() > kMaxAddonMultipartChunks) {
            ++m_stats.droppedEncode;
            return false;
        }
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (frames[i].size() + prefixWithTab > kMaxAddonFrameBytes) {
                ++m_stats.droppedEncode;
                return false;
            }
        }

        std::unordered_map<std::uint64_t, std::size_t>::const_iterator capIt =
            m_pendingPerRecipient.find(recipientGuid);
        const std::size_t perRecipient = capIt == m_pendingPerRecipient.end() ? 0 : capIt->second;
        if (perRecipient >= m_config.maxPendingPerRecipient ||
            m_pending.size() >= m_config.maxPendingTotal) {
            ++m_stats.droppedOverflow;
            return false;
        }

        PendingPush push;
        push.recipientGuid = recipientGuid;
        push.frames.swap(frames);
        push.nextFrame = 0;
        push.expiresMs = nowMs + m_config.pushTtlMs;
        m_pending.push_back(push);
        ++m_pendingPerRecipient[recipientGuid];
        ++m_stats.queued;
        return true;
    }

    void DropFrontPendingLocked() {
        if (m_pending.empty()) return;
        const std::uint64_t recipientGuid = m_pending.front().recipientGuid;
        m_pending.pop_front();
        std::unordered_map<std::uint64_t, std::size_t>::iterator it =
            m_pendingPerRecipient.find(recipientGuid);
        if (it != m_pendingPerRecipient.end()) {
            if (it->second > 0) --it->second;
            if (it->second == 0) m_pendingPerRecipient.erase(it);
        }
    }

    void ResolveOrAssignVoiceKeyLocked(const std::string& speakerKey,
                                       std::uint64_t seedGuid,
                                       std::uint8_t raceId,
                                       std::uint8_t gender,
                                       bool hasRaceGender,
                                       std::string& outVoiceKey) {
        if (!speakerKey.empty() && speakerKey.size() <= 64) {
            std::unordered_map<std::string, SpeakerVoiceProfile>::const_iterator it =
                m_speakerProfiles.find(speakerKey);
            if (it != m_speakerProfiles.end()) {
                outVoiceKey = FormatSpeakerVoiceKey(it->second.slotId, it->second.variantId);
                return;
            }
        }
        const std::uint64_t keyHash = !speakerKey.empty()
            ? Fnv1a64(speakerKey.data(), speakerKey.size())
            : seedGuid;
        std::string slotId;
        std::uint8_t variantId = 0;
        ResolveRaceGenderVoiceTake(keyHash ^ (seedGuid * 0x9E3779B97F4A7C15ULL),
                                   raceId, gender, hasRaceGender, slotId, variantId);
        if (!speakerKey.empty() && speakerKey.size() <= 64 &&
            m_speakerProfiles.size() < 100000u && IsSafeSpeakerSlotId(slotId)) {
            SpeakerVoiceProfile profile;
            profile.speakerKey = speakerKey;
            profile.slotId = slotId;
            profile.variantId = variantId;
            profile.catalogVersion = 1u;
            m_speakerProfiles[speakerKey] = profile;
            if (m_pendingProfileSaves.size() < 16384u) {
                m_pendingProfileSaves.push_back(profile);
            }
        }
        outVoiceKey = FormatSpeakerVoiceKey(slotId, variantId);
    }

    mutable std::mutex m_mutex;
    Config m_config;
    Stats m_stats;
    std::uint64_t m_bootEpoch = 0;
    std::uint64_t m_nextMsgSeq = 0;

    std::list<std::string> m_dedupeOrder;
    std::unordered_map<std::string, DedupeEntry> m_dedupe;

    std::deque<PendingPush> m_pending;
    std::unordered_map<std::uint64_t, std::size_t> m_pendingPerRecipient;

    std::unordered_map<std::string, SpeakerVoiceProfile> m_speakerProfiles;
    std::deque<SpeakerVoiceProfile> m_pendingProfileSaves;
};

// Module facade used by the core script adapters. Methods are implemented in
// VoiceIntegrationModule.cpp (linking requires the core module build); unit tests exercise the
// engine/router/cloud components above directly.
class VoiceIntegrationModule {
public:
    static VoiceIntegrationModule& Instance();

    bool IsEnabled() const;
    bool IsCommandModeEnabled() const;
    bool IsWorldChatAudioEnabled() const;
    bool IsSpeechScopeEnabled(SpeechScope scope) const;
    bool IsSttAutoAllChannelsEnabled() const;
    bool IsSelfVoiceEnabledForListener(std::uint64_t listenerGuid) const;

    void Initialize();
    void Reload();
    void Shutdown();
    void Update(std::uint32_t diffMs);

    void OnPlayerLogin(std::uint64_t playerGuid);
    void OnPlayerLogin(Player* player);
    void OnPlayerLogout(std::uint64_t playerGuid);
    void OnPlayerLogout(Player* player);
    void OnPlayerMapChanged(Player* player);

    void OnOutboundChatTap(std::uint64_t recipientGuid, const TappedChatLine& line);
    bool OnExplicitVcmd(std::uint64_t requesterGuid, const std::string& arguments);
    bool OnExplicitVtwv(Player* player, const std::string& frame);
    bool OnAddonMessage(Player* player, const std::string& message);

    void SetCloudResultHandler(std::function<void(const CloudAudioResult&)> handler);
    VoiceError SubmitCloudAudioJob(const CloudAudioRequest& request, std::string* outDetail = nullptr);
    // Bounded world-thread caller path for cloud audio: validates the real network player
    // session, bounds request fields, submits through SubmitCloudAudioJob, and emits a
    // deterministic text-fallback V1|POLICY notice (plus chat notice) when cloud audio is
    // unavailable/capped/policy-denied (Hybrid never silently falls back to paid cloud audio).
    bool RequestCloudAudio(Player* player, const CloudAudioRequest& request,
                           std::string* outDetail = nullptr);

    VoiceIntegrationEngine& Engine();
    VoiceCommandRouter& Router();

    std::uint64_t CurrentSessionEpoch(std::uint64_t playerGuid);

private:
    enum class SoundOnlyTransactionState : std::uint8_t {
        PendingStart = 0,
        Started = 1,
        Committed = 2,
        Restored = 3
    };

    struct AccountConsentState {
        bool cloudAudioOptIn = false;
        std::string disclosureVersion;
    };

    struct PlayerVoiceModeState {
        VoiceMode requested = kDefaultVoiceMode;
        bool hideBotChat = true;
        std::uint8_t activeScope = 0; // SpeechScope cast
        std::uint32_t revision = 0;
        std::string reason = "ok";
        PlayerVoiceModeSnapshot snapshot;
    };

    // Per-player live proximity/spatial overrides (clamped inside server .conf hard caps).
    // When absent from m_playerVoicePrefs, server .conf defaults apply cleanly.
    struct PlayerVoicePrefs {
        float minRangeYards = 8.0f;
        float maxRangeYards = 40.0f;
        float botsHearRadiusYards = 40.0f;
        bool stereoPan = true;
        bool includeParty = false;
    };

    struct PendingSoundOnlyTransaction {
        std::string msgId;
        std::uint64_t recipientGuid = 0;
        std::uint64_t speakerGuid = 0;
        std::string speakerName;
        SpeechScope scope = SpeechScope::Say;
        std::string text;
        std::uint64_t deadlineMs = 0;
        SoundOnlyTransactionState state = SoundOnlyTransactionState::PendingStart;
    };

    struct SpatialTrackedSpeaker {
        std::uint64_t speakerGuid = 0;
        bool isYell = false;
        float lastDistYards = -1.0f;
        float lastBearingRad = 0.0f;
        std::uint64_t lastSentMs = 0;
        std::uint64_t expiresAtMs = 0;
        bool talkerMetaSent = false;
        std::string speakerName;
    };

    struct PendingSpeakingIndicator {
        std::uint64_t listenerGuid = 0;
        std::uint64_t speakerGuid = 0;
        std::string speakerName;
        std::uint32_t ttlMs = 1200u;
    };

    VoiceIntegrationModule();
    ~VoiceIntegrationModule();
    VoiceIntegrationModule(const VoiceIntegrationModule&) = delete;
    VoiceIntegrationModule& operator=(const VoiceIntegrationModule&) = delete;

    bool SendFrameToPlayer(Player* player, const std::string& frame);
    bool SendCapsToPlayer(Player* player);
    bool SendVoicePrefsAckToPlayer(Player* player);
    bool SendSttLangAckToPlayer(Player* player);
    bool SendPartyVoiceAckToPlayer(Player* player);
    bool SendSelfVoiceAckToPlayer(Player* player);
    bool SendProxHumanAckToPlayer(Player* player);
    bool SendVoiceProfileAckToPlayer(Player* player);
    bool SendCancelToPlayer(Player* player, const std::string& reason);
    bool HandleClientControlFrame(Player* player, const std::string& frame);
    void EmitCloudTextFallbackNotice(std::uint64_t requesterGuid, const std::string& detail);
    void LoadAccountConsentFromDb(std::uint32_t accountId);
    void PersistAccountConsent(std::uint32_t accountId, bool optedIn, const std::string& disclosureVersion);
    void LoadSpeakerProfilesFromDb();
    void FlushPendingSpeakerProfileSaves(std::size_t maxItems);
    void RefreshOnlinePlayersPolicy(bool sendCaps, bool sendOverrideCancel);
    std::uint32_t ComputePolicyFlagsLocked(bool accountOptIn) const;
    bool IsPartyVoiceEnabledForListenerLocked(std::uint64_t listenerGuid) const;
    bool IsSelfVoiceEnabledForListenerLocked(std::uint64_t listenerGuid) const;
    bool IsProxHumanVoicesEnabledForListenerLocked(std::uint64_t playerGuid) const;
    std::string GetVitsProfileOverrideForListenerLocked(std::uint64_t playerGuid) const;
    bool IsSpeechScopeEnabledForListenerLocked(SpeechScope scope, std::uint64_t listenerGuid) const;
    PlayerVoiceModeSnapshot ComputeVoiceModeSnapshotLocked(std::uint64_t playerGuid,
                                                           VoiceMode requested,
                                                           bool hideBotChat,
                                                           std::uint8_t activeScope,
                                                           std::uint32_t revision,
                                                           std::string* outReason = nullptr) const;
    void InitializeDefaultPlayerVoiceMode(std::uint64_t playerGuid);
    void RecomputeAndPublishAllVoiceModes();
    bool HandleAvReplyForListener(const VoiceReplyRecipientEvent& evt);
    bool HandlePlayAck(Player* player, const std::string& msgId, const std::string& action);
    void SweepExpiredSoundOnlyTransactions(std::uint64_t nowMs);
    void RestoreVisibleSoundOnlyReply(const PendingSoundOnlyTransaction& tx);
    void DeliverSttTranscriptToSpeaker(std::uint64_t speakerGuid,
                                       std::uint8_t flags,
                                       const std::string& lang,
                                       const std::string& text);
    bool ResolveSpatialRouteForListenerLocked(std::uint64_t listenerGuid,
                                              SpeechScope scope,
                                              std::uint64_t speakerGuid,
                                              std::uint64_t& outRouteId) const;
    void TrackSpatialTtsLocked(std::uint64_t listenerGuid,
                               std::uint64_t speakerGuid,
                               std::uint64_t routeId,
                               bool isYell,
                               const std::string& text,
                               std::uint64_t nowMs,
                               std::vector<std::uint64_t>* outEvictedRoutes);
    void UpdateSpatialTtsState(std::uint64_t nowMs);
    void FlushPendingSpeakingIndicators();

    bool m_enabled;
    bool m_commandModeEnabled;
    std::atomic<bool> m_debugLogging{false};
    bool m_initialized;

    VoiceIntegrationEngine m_engine;
    VoiceCommandRouter m_router;

    mutable std::mutex m_stateMutex;
    std::unordered_map<std::uint64_t, std::uint64_t> m_sessionEpochs;
    std::unordered_map<std::uint64_t, std::uint32_t> m_playerAccounts;
    std::unordered_map<std::uint32_t, AccountConsentState> m_accountConsent;
    // Per-player, per-control-frame-type last-seen timestamp (ms) so login bursts
    // (HELLO/VOICE_PREFS/STT_LANG/PARTY_VOICE/SELF_VOICE/VOICE_MODE) never drop each other.
    std::unordered_map<std::uint64_t, std::unordered_map<std::string, std::uint64_t> > m_controlLastMs;
    std::uint64_t m_nextSessionEpoch;
    std::uint64_t m_nextNonce;
    std::function<void(const CloudAudioResult&)> m_cloudResultHandler;

    VoicePreset m_policyPreset = VoicePreset::Hybrid;
    bool m_cloudOptInRequired = true;
    bool m_worldChatAudioEnabled = false;
    bool m_sayVoiceEnabled = true;
    bool m_partyVoiceEnabled = true;
    bool m_selfVoiceEnabled = true;
    bool m_forceHumanVoices = false;
    bool m_proximityHumanVoicesDefault = false;
    bool m_yellVoiceEnabled = true;
    bool m_whisperVoiceEnabled = false;
    bool m_raidVoiceEnabled = false;
    bool m_guildVoiceEnabled = false;
    bool m_officerVoiceEnabled = false;
    bool m_npcSayVoiceEnabled = true;
    bool m_npcYellVoiceEnabled = true;
    bool m_sttAutoAllChannels = false;
    bool m_allowBotVoice = true;
    float m_botsHearRadius = 40.0f;
    bool m_serverOffloadEnabled = true;
    ServerAiBackendKind m_ttsBackend = ServerAiBackendKind::Worker;
    ServerAiBackendKind m_sttBackend = ServerAiBackendKind::Worker;
    std::string m_disclosureVersion;
    std::string m_catalogVersion;
    std::uint32_t m_policyFlagsBase;
    std::unordered_map<std::uint64_t, PlayerVoiceModeState> m_playerVoiceModes;
    std::unordered_map<std::uint64_t, PlayerVoicePrefs> m_playerVoicePrefs;
    std::unordered_map<std::uint64_t, std::uint8_t> m_playerSttLangModes;
    std::unordered_map<std::uint64_t, bool> m_playerPartyVoiceEnabled;
    std::unordered_map<std::uint64_t, bool> m_playerSelfVoiceEnabled;
    std::unordered_map<std::uint64_t, bool> m_playerProxHumanVoices;
    std::unordered_map<std::uint64_t, std::string> m_playerVitsProfile;
    std::unordered_map<std::string, PendingSoundOnlyTransaction> m_pendingSoundOnly;
    std::uint64_t m_nextSoundOnlyMsgSeq = 0;

    // CAP_SPATIAL_TTS (0x80) advertised by V1|HELLO -> per-player spatial TTS support.
    std::unordered_map<std::uint64_t, bool> m_playerSpatialTtsCapable;
    // CAP_SPEAKING_IND (0x100) advertised by V1|HELLO -> per-player speaking indicator support.
    std::unordered_map<std::uint64_t, bool> m_playerSpeakingIndCapable;
    std::vector<PendingSpeakingIndicator> m_pendingSpeakingFrames;
    // Per-listener tracked spatial bot/NPC TTS routes: listenerGuid -> routeId -> state.
    std::unordered_map<std::uint64_t,
        std::unordered_map<std::uint64_t, SpatialTrackedSpeaker> > m_activeSpatialSpeakers;
    std::uint64_t m_lastSpatialUpdateMs = 0;
    bool m_spatialAudioEnabled = true;
    bool m_spatialStereoPan = true;
    float m_spatialMinRangeYards = 8.0f;
    float m_spatialMaxRangeYards = 40.0f;
    float m_spatialYellMaxRangeYards = 90.0f;
    std::uint32_t m_spatialUpdateMs = 250u;
    bool m_spatialIncludeParty = false;
    bool m_speakingIndicatorsEnabled = true;
    std::uint32_t m_maxConcurrentVoices = 8u;
    bool m_multiVoice2dParty = true;
    std::uint32_t m_soundOnlyAckTimeoutMs = 5000u;

    std::shared_ptr<CloudAudioAdapter> m_cloud;
    std::shared_ptr<ServerAudioPipeline> m_serverAudio;
    ServerOffloadConfig m_offloadConfig;
    std::shared_ptr<StandaloneOffloadServer> m_standaloneRelay;
    bool m_standaloneEnabled = true;
    bool m_standaloneInitAttempted = false;
    std::uint64_t m_standaloneBusToken = 0;
    std::string m_standaloneMediaBindHost = "0.0.0.0";
    std::uint16_t m_standaloneMediaBindPort = 9442;
    std::string m_standaloneAdvertiseHost = "127.0.0.1";
    std::string m_standaloneTicketBindHost = "127.0.0.1";
    std::uint16_t m_standaloneTicketBindPort = 9444;
    struct PendingCloudOffloadJob {
        bool isTts = false;
        std::string cacheKey;
        std::vector<std::uint64_t> listeners;
        bool cacheEligible = false;
        std::uint64_t playerGuid = 0;
        std::uint64_t spatialRouteId = 0;
    };
    std::unordered_map<std::uint64_t, PendingCloudOffloadJob> m_pendingCloudOffload;
    std::uint64_t m_nextOffloadCloudId = 1;
};

} // namespace twow_voice
