#pragma once

#ifndef TWOW_VOICE_PROTOCOL_HPP
#define TWOW_VOICE_PROTOCOL_HPP

// Shared Versioned Protocol Contract (C++14-compatible across server modules, relay, and 64-bit client host)
// Phase 02 — Turtle WoW Integrated Voice System

#include <cstdint>
#include <cstddef>
#include <string>
#include <vector>

namespace twow_voice {

static constexpr std::uint8_t kProtocolVersion = 1;
static constexpr std::uint16_t kSupportedClientBuild = 7272;
static constexpr const char* kAddonPrefix = "TWV";

// Addon transport bounds (Turtle WoW 1.18.1 / Vanilla 1.12.1 SendAddonMessage <= 255 bytes)
static constexpr std::size_t kMaxAddonFrameBytes = 255;
static constexpr std::size_t kMaxAddonMultipartChunks = 16;
static constexpr std::size_t kMaxAddonReassembledBytes = 4096;
static constexpr std::uint32_t kAddonReassemblyTtlMs = 5000;
static constexpr std::size_t kMaxSpokenTextBytes = 1000;
static constexpr std::uint32_t kDefaultUtteranceExpiryMs = 15000;

// Proximity audio bounds
static constexpr float kDefaultMaxRangeYards = 40.0f;
static constexpr std::uint32_t kAudioHostSampleRateHz = 48000;
static constexpr std::uint32_t kOpusFrameSamples = 960; // 20 ms at 48 kHz
static constexpr std::uint32_t kOpusFrameMs = 20;
static constexpr std::size_t kMaxOpusPayloadBytes = 124;
static constexpr std::uint32_t kMaxOpusPacketsPerSec = 50;
static constexpr std::uint32_t kSttSampleRateHz = 16000;
static constexpr std::uint32_t kTtsSampleRateHz = 24000;
static constexpr std::uint32_t kMaxUtteranceSeconds = 20;
static constexpr std::uint32_t kHardMaxUtteranceSeconds = 60;

// Capability negotiation bitmask
enum CapabilityFlags : std::uint32_t {
    CAP_NONE               = 0x00,
    CAP_PROXIMITY_OPUS     = 0x01,
    CAP_LOCAL_TTS_POCKET   = 0x02,
    CAP_LOCAL_STT_WHISPER  = 0x04,
    CAP_SPATIAL_AUDIO      = 0x08,
    CAP_CLOUD_AUDIO_OPTIN  = 0x10,
    CAP_NATIVE_BRIDGE_7272 = 0x20,
    CAP_SERVER_OFFLOAD     = 0x40,
    CAP_SPATIAL_TTS        = 0x80, // Supports RELAY_FLAG_SPATIAL_HINT + 8-byte LE syntheticRouteId prefix
    CAP_SPEAKING_IND       = 0x100, // Supports V1|TALKER / V1|SPEAKING speaking indicators
    CAP_LOCAL_TTS_VITS     = 0x200  // Supports Piper/VITS multi-speaker sherpa-onnx TTS models
};

// Spatial / multi-voice server TTS routeId namespace (top byte 0xFE reserved so
// synthetic bot/NPC talker slots never collide with random human player routeIds).
// Bit 55 partitions 2D non-spatial routes from 3D spatial routes inside 0xFE;
// vMaNGOS HIGHGUID_PLAYER (0x0000), HIGHGUID_UNIT (0xF130), and HIGHGUID_PET (0xF140)
// all have bit 55 == 0, so zero GUID bits are lost for 3D spatial routes.
static constexpr std::size_t kSpatialTtsRoutePrefixBytes = 8;
static constexpr std::uint64_t kSyntheticTtsRouteIdPrefix = 0xFE00000000000000ULL;
static constexpr std::uint64_t kSynthetic2dTtsRouteBit = 0x0080000000000000ULL;

inline bool IsSyntheticTtsRouteId(std::uint64_t routeId) noexcept {
    return (routeId & 0xFF00000000000000ULL) == kSyntheticTtsRouteIdPrefix;
}

inline std::uint64_t MakeSyntheticTtsRouteId(std::uint64_t speakerGuid) noexcept {
    std::uint64_t low = speakerGuid & 0x007FFFFFFFFFFFFFULL;
    if (low == 0) low = 1u;
    return kSyntheticTtsRouteIdPrefix | low;
}

inline std::uint64_t MakeSynthetic2dTtsRouteId(std::uint64_t speakerGuid) noexcept {
    return MakeSyntheticTtsRouteId(speakerGuid) | kSynthetic2dTtsRouteBit;
}

inline bool IsSynthetic2dTtsRouteId(std::uint64_t routeId) noexcept {
    return IsSyntheticTtsRouteId(routeId) && ((routeId & kSynthetic2dTtsRouteBit) != 0);
}

inline void WriteLe64(std::uint8_t out[8], std::uint64_t value) noexcept {
    for (int i = 0; i < 8; ++i) {
        out[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

inline std::uint64_t ReadLe64(const std::uint8_t in[8]) noexcept {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(in[i]) << (i * 8);
    }
    return value;
}

// RelayMediaHeader::msgType values shared by relay, embedded relay, and client DLL/host
enum RelayMediaMsgType : std::uint8_t {
    RELAY_MSG_AUDIO          = 1, // Client <-> Audience (3D proximity Opus)
    RELAY_MSG_HANDSHAKE      = 2, // Client -> Relay (endpoint binding)
    RELAY_MSG_KEEPALIVE      = 3, // Client -> Relay (keepalive)
    RELAY_MSG_SERVER_TTS     = 4, // Server -> Client (2D TTS Opus, 20 ms 48 kHz mono frame)
    RELAY_MSG_CLIENT_STT     = 5, // Client -> Server (PTT microphone Opus 20 ms frame for STT)
    RELAY_MSG_CLIENT_STT_EOS = 6  // Client -> Server (PTT end-of-utterance flush)
};

// RelayMediaHeader::flags bits
enum RelayMediaFlags : std::uint16_t {
    RELAY_FLAG_NONE         = 0x00,
    RELAY_FLAG_SPATIAL_HINT = 0x01,
    RELAY_FLAG_TTS_RESET    = 0x02  // Clear prior buffered TTS before playing this frame
};

// Error codes shared across modules, relay, and host
enum class VoiceError : std::uint16_t {
    Ok = 0,
    InvalidVersion = 1,
    BuildFingerprintMismatch = 2,
    UnauthorizedSession = 3,
    TicketExpired = 4,
    ReplayRejected = 5,
    RateLimited = 6,
    QueueFull = 7,
    PayloadTooLarge = 8,
    MalformedFrame = 9,
    SpendCapExceeded = 10,
    ConsentRequired = 11,
    DisallowedByServerPolicy = 12,
    CommandNotAllowlisted = 13,
    BotOwnershipDenied = 14,
    TargetInvalidOrDead = 15,
    ProviderUnavailable = 16,
    ModelMissing = 17,
    DeviceUnavailable = 18
};

enum class SpeechScope : std::uint8_t {
    Say = 0,
    Yell = 1,
    Party = 2,
    Raid = 3,
    Guild = 4,
    Officer = 5,
    Whisper = 6,
    NpcSay = 7,
    NpcYell = 8,
    World = 9 // Off by default for audio
};

enum class VoicePreset : std::uint8_t {
    Hybrid = 0, // Default: local STT/TTS + server OpenAI-compatible text
    Cloud = 1,  // Opted-in server OpenAI STT/TTS + text
    Custom = 2  // Independent local/cloud STT & TTS selection
};

enum VoiceLineFlags : std::uint16_t {
    LINE_FLAG_NONE          = 0x00,
    LINE_FLAG_IS_BOT        = 0x01,
    LINE_FLAG_IS_NPC        = 0x02,
    LINE_FLAG_ROLEPLAY_ONLY = 0x04,
    LINE_FLAG_INTERRUPT_LOW = 0x08,
    LINE_FLAG_SOUND_ONLY    = 0x10
};

// Explicit closed bot voice command intents (never arbitrary strings, never GM/SQL/shell)
enum class VoiceIntent : std::uint8_t {
    Unknown = 0,
    Follow = 1,
    Stay = 2,
    AttackTarget = 3,
    StopAttack = 4,
    HealTarget = 5,
    Flee = 6,
    ComeHere = 7,
    StatusReport = 8
};

struct VoiceLineMetadata {
    std::uint8_t version = kProtocolVersion;
    std::string msgId;         // <= 32 chars
    std::uint64_t speakerGuid = 0;
    SpeechScope scope = SpeechScope::Say;
    std::string voiceKey;      // "<slotId>:<variant>", <= 32 chars
    std::string lang = "en";   // BCP-47 / short tag
    std::uint64_t tsMs = 0;
    std::uint32_t expiryMs = kDefaultUtteranceExpiryMs;
    std::uint16_t flags = LINE_FLAG_NONE;
    std::string text;          // Sanitized UTF-8 <= 1000 bytes
};

// Deterministic FNV-1a 64-bit hash for provider-neutral speaker-to-voice-slot mapping
inline std::uint64_t Fnv1a64(const char* data, std::size_t len) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0; i < len; ++i) {
        h ^= static_cast<std::uint8_t>(data[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

inline std::string DeriveVoiceSlotKey(std::uint64_t speakerGuid,
                                      std::uint32_t creatureEntry,
                                      std::uint8_t raceId,
                                      std::uint8_t gender,
                                      std::uint8_t slotCount,
                                      std::uint8_t variantCount) {
    if (slotCount == 0) slotCount = 1;
    if (variantCount == 0) variantCount = 1;
    const std::uint64_t basis = (speakerGuid != 0)
        ? speakerGuid
        : ((static_cast<std::uint64_t>(creatureEntry) << 16) ^
           (static_cast<std::uint64_t>(raceId) << 8) ^
           static_cast<std::uint64_t>(gender));
    std::uint8_t buf[10];
    for (int i = 0; i < 8; ++i) buf[i] = static_cast<std::uint8_t>((basis >> (i * 8)) & 0xFFu);
    buf[8] = raceId;
    buf[9] = gender;
    const std::uint64_t h = Fnv1a64(reinterpret_cast<const char*>(buf), sizeof(buf));
    const std::uint32_t slot = static_cast<std::uint32_t>(h % slotCount);
    const std::uint32_t var = static_cast<std::uint32_t>((h >> 16) % variantCount);
    const char* sexTag = (gender == 1) ? "f" : "m";
    return std::string("r") + std::to_string(raceId) + "_" + sexTag + "_s" + std::to_string(slot) + ":v" + std::to_string(var);
}

// UDP Proximity Media Packet Header (Wire layout before helper-side AES-256-GCM ciphertext + 32-byte HMAC-SHA256 routing tag)
#pragma pack(push, 1)
struct RelayMediaHeader {
    std::uint8_t version;      // 1
    std::uint8_t msgType;      // 1 = Audio, 2 = Handshake, 3 = Keepalive
    std::uint16_t flags;       // 0x01 = SpatialHint
    std::uint64_t routeId;     // Random 64-bit route identifier (never sequential 16-bit netId)
    std::uint64_t seq;         // Monotonic sequence number for replay protection
    std::uint32_t keyId;       // Ticket key epoch
    std::uint8_t iv[12];       // 96-bit AES-GCM IV (derived/unique per seq)
};
#pragma pack(pop)

static constexpr std::size_t kAesGcmTagBytes = 16;
static constexpr std::size_t kRelayRoutingTagBytes = 32; // HMAC-SHA256

} // namespace twow_voice

#endif // TWOW_VOICE_PROTOCOL_HPP
