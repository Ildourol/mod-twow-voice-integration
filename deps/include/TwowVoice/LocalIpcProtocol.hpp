#pragma once

#ifndef TWOW_VOICE_LOCAL_IPC_PROTOCOL_HPP
#define TWOW_VOICE_LOCAL_IPC_PROTOCOL_HPP

// Local Process-Isolated IPC Contract (C++14-clean)
// Connects:
//   - Optional fail-closed 32-bit b7272 Bridge <-> 64-bit Normal-Priority Audio Host
//   - 64-bit Normal-Priority Audio Host <-> 64-bit Below-Normal STT & TTS Workers

#include <cstdint>
#include <cstddef>

namespace twow_voice {
namespace ipc {

static constexpr std::uint32_t kIpcMagic = 0x54575631u; // "TWV1"
static constexpr std::uint32_t kMaxIpcPayloadBytes = 1048576u; // 1 MiB
static constexpr std::size_t kLaunchNonceBytes = 32;
static constexpr std::uint32_t kMaxTtsPcmSamplesPerUtterance = 24000u * 30u; // 30 s hard cap at 24 kHz
static constexpr std::size_t kRelayKeyBytes = 32;
static constexpr std::size_t kMaxMediaTicketHostBytes = 128;
static constexpr std::uint32_t kMaxAuthorizedSpeakers = 64;
static constexpr std::uint32_t kMediaTicketPayloadVersion = 1u;

enum class FrameType : std::uint8_t {
    Hello         = 0x01, // LaunchHelloPayload (36 bytes: u32 protocolVersion=1 + u8 nonce[32])
    Ready         = 'R',  // ReadyPayload (8 bytes) or worker banner
    Speak         = 'S',  // Versioned SpeakPayload (WorkerIpc.hpp binary layout)
    Cancel        = 'C',  // Header-only (jobId, or 0 for all)
    Quit          = 'Q',  // Graceful shutdown
    AudioPcm24k   = 'A',  // TTS Worker -> Audio Host (24 kHz mono int16)
    EndOfJob      = 'E',  // Mandatory 1-byte JobEndStatus for EVERY accepted Speak/Stt job
    Fatal         = 'X',  // UTF-8 diagnostic error
    SttStart      = 0x10, // Versioned SttStartPayload (WorkerIpc.hpp binary layout)
    SttAudio16k   = 0x11, // Audio Host -> STT Worker (16 kHz mono float32)
    SttEnd        = 0x12, // Audio Host -> STT Worker (header-only)
    SttResult     = 0x13, // Versioned SttResultPayload (flags include kSttResultFlagTaintedByPlayback)
    AddonMeta     = 0x20, // Bridge -> Audio Host ('P'=PTT 2B, 'V'=VoiceOver 2B, 'M'=Spatial 14B)
    HostStatus    = 0x21, // Audio Host -> Bridge (12-byte packed status)
    MediaTicket   = 0x22  // Bridge -> Audio Host (versioned UDP relay ticket + authorized speakers)
};

enum class JobEndStatus : std::uint8_t {
    Ok = 0,
    Cancelled = 1,
    Expired = 2,
    Error = 3,
    PcmCapExceeded = 4
};

// SttResultPayload.flags bitmask (shared between STT worker, AudioHost, and Bridge)
static constexpr std::uint8_t kSttResultFlagLowConfidence     = 0x01;
static constexpr std::uint8_t kSttResultFlagNoSpeech          = 0x02;
static constexpr std::uint8_t kSttResultFlagTruncated         = 0x04;
static constexpr std::uint8_t kSttResultFlagTaintedByPlayback = 0x08;

// Canonical AddonMeta sub-message constants (14 bytes for 'M': [0]='M', [1]=enabled u8, [2..13]=3x float32)
static constexpr std::size_t kAddonMetaPttBytes = 2;       // {'P', active(0|1)}
static constexpr std::size_t kAddonMetaVoiceOverBytes = 2; // {'V', playing(0|1)}
static constexpr std::size_t kAddonMetaSpatialBytes = 14;  // {'M', enabled(0|1), distYards f32, bearingRad f32, gain f32}

#pragma pack(push, 1)
struct FrameHeader {
    std::uint32_t magic;      // kIpcMagic
    std::uint8_t  type;       // FrameType
    std::uint32_t jobId;      // 0 for global control
    std::uint32_t payloadLen; // <= kMaxIpcPayloadBytes
};

struct LaunchHelloPayload {
    std::uint32_t protocolVersion; // 1
    std::uint8_t  nonce[kLaunchNonceBytes];
};

struct ReadyPayload {
    std::uint32_t protocolVersion; // 1
    std::uint32_t capabilities;
};
#pragma pack(pop)

static_assert(sizeof(FrameHeader) == 13, "FrameHeader must remain packed 13 bytes");
static_assert(sizeof(LaunchHelloPayload) == 36, "LaunchHelloPayload must remain packed 36 bytes");
static_assert(sizeof(ReadyPayload) == 8, "ReadyPayload must remain packed 8 bytes");

} // namespace ipc
} // namespace twow_voice

#endif // TWOW_VOICE_LOCAL_IPC_PROTOCOL_HPP
