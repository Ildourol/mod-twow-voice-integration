#pragma once

#ifndef TWOW_VOICE_WORKER_IPC_HPP
#define TWOW_VOICE_WORKER_IPC_HPP

// Internal worker-side IPC codec, framing and sanitizers for twow-voice-stt / twow-voice-tts.
// C++14-clean. No networking, no model downloads, no game-client hooks.
//
// Frame layout (see modules/shared/include/TwowVoice/LocalIpcProtocol.hpp):
//   uint32 magic (LE, 0x54575631 "TWV1")
//   uint8  type (LocalIpcProtocol.hpp FrameType)
//   uint32 jobId (LE)
//   uint32 payloadLen (LE, <= kMaxIpcPayloadBytes = 1 MiB)
//   uint8  payload[payloadLen]
//
// EndOfJob ('E') payload: 1 byte JobEndStatus (0=Ok, 1=Cancelled, 2=Expired, 3=Error, 4=PcmCapExceeded).
// Errors for an accepted job are reported as Fatal ('X') with UTF-8 reason followed by exactly one 'E'.

#include "TwowVoice/LocalIpcProtocol.hpp"
#include "TwowVoice/VoiceProtocol.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#endif

namespace twow_voice {
namespace worker {

static constexpr std::uint16_t kWorkerPayloadVersion = 1;
static constexpr std::size_t kFrameHeaderBytes = 13;
static constexpr std::size_t kMaxReasonBytes = 512;
static constexpr std::size_t kMaxSttTranscriptBytes = 4096;
static constexpr std::size_t kMaxSttControlPayloadBytes = 8192;
static constexpr std::uint32_t kMaxTtsQueueWaitMs = 60000;
static constexpr std::uint32_t kPcmChunkSamples = 8192; // 16 KiB per 'A' frame, far below the 1 MiB frame cap

// Speak flags (SpeakPayload.flags)
static constexpr std::uint16_t kSpeakFlagNonPiiCacheEligible = 0x0001; // host attests line is non-PII/canned
static constexpr std::uint16_t kSpeakFlagNoCache = 0x0002;             // force bypass of the PCM cache
static constexpr std::uint16_t kSpeakFlagKnownMask =
    static_cast<std::uint16_t>(kSpeakFlagNonPiiCacheEligible | kSpeakFlagNoCache);

// SttStart flags (SttStartPayload.flags)
static constexpr std::uint16_t kSttStartFlagAllowAutoDetect = 0x0001; // opt-in only; default off

// SttResult flags (SttResultPayload.flags)
static constexpr std::uint8_t kSttResultFlagLowConfidence = twow_voice::ipc::kSttResultFlagLowConfidence;
static constexpr std::uint8_t kSttResultFlagNoSpeech = twow_voice::ipc::kSttResultFlagNoSpeech;
static constexpr std::uint8_t kSttResultFlagTruncated = twow_voice::ipc::kSttResultFlagTruncated;
static constexpr std::uint8_t kSttResultFlagTaintedByPlayback = twow_voice::ipc::kSttResultFlagTaintedByPlayback;
static constexpr std::uint8_t kSttResultFlagKnownMask = static_cast<std::uint8_t>(
    kSttResultFlagLowConfidence | kSttResultFlagNoSpeech | kSttResultFlagTruncated |
    kSttResultFlagTaintedByPlayback);

// Host -> Worker first-frame handshake contract (LocalIpcProtocol.hpp LaunchHelloPayload).
static constexpr std::uint32_t kLaunchHelloProtocolVersion = 1u;

// Sex encoding in SpeakPayload (maps to WoW UnitSex: 2=male, 3=female, 1/unknown=fallback)
static constexpr std::uint8_t kSpeakSexUnspecified = 0;
static constexpr std::uint8_t kSpeakSexMale = 1;
static constexpr std::uint8_t kSpeakSexFemale = 2;

struct WorkerFrame {
    ipc::FrameType type = ipc::FrameType::Fatal;
    std::uint32_t jobId = 0;
    std::vector<std::uint8_t> payload;
};

class IFrameSink {
public:
    virtual ~IFrameSink() {}
    // Must be safe to call from the reader thread and the inference thread.
    virtual bool Emit(const WorkerFrame& frame) = 0;
    virtual bool Healthy() const { return true; }
};

// Forward declaration: ByteReader validates UTF-8 string fields.
inline bool ValidateUtf8(const std::string& s);

// ---------------------------------------------------------------- byte codecs

inline void AppendU16LE(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
}

inline void AppendU32LE(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
}

inline void AppendU64LE(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFFu));
}

inline void AppendF32LE(std::vector<std::uint8_t>& out, float v) {
    std::uint32_t bits = 0;
    static_assert(sizeof(float) == sizeof(std::uint32_t), "IEEE-754 float required");
    std::memcpy(&bits, &v, sizeof(bits));
    AppendU32LE(out, bits);
}

class ByteWriter {
public:
    void U8(std::uint8_t v) { bytes_.push_back(v); }
    void U16(std::uint16_t v) { AppendU16LE(bytes_, v); }
    void U32(std::uint32_t v) { AppendU32LE(bytes_, v); }
    void F32(float v) { AppendF32LE(bytes_, v); }
    void String32(const std::string& s) {
        U32(static_cast<std::uint32_t>(s.size()));
        bytes_.insert(bytes_.end(), s.begin(), s.end());
    }
    std::vector<std::uint8_t>& Bytes() { return bytes_; }
    const std::vector<std::uint8_t>& Bytes() const { return bytes_; }

private:
    std::vector<std::uint8_t> bytes_;
};

class ByteReader {
public:
    ByteReader(const std::uint8_t* data, std::size_t len) : data_(data), len_(len), pos_(0), ok_(true) {}

    bool Ok() const { return ok_; }
    bool AtEnd() const { return ok_ && pos_ == len_; }
    std::size_t Remaining() const { return pos_ <= len_ ? (len_ - pos_) : 0; }

    bool U8(std::uint8_t& out) {
        if (!Need(1)) return false;
        out = data_[pos_++];
        return true;
    }
    bool U16(std::uint16_t& out) {
        if (!Need(2)) return false;
        out = static_cast<std::uint16_t>(data_[pos_]) |
              static_cast<std::uint16_t>(static_cast<std::uint16_t>(data_[pos_ + 1]) << 8);
        pos_ += 2;
        return true;
    }
    bool U32(std::uint32_t& out) {
        if (!Need(4)) return false;
        out = static_cast<std::uint32_t>(data_[pos_]) |
              (static_cast<std::uint32_t>(data_[pos_ + 1]) << 8) |
              (static_cast<std::uint32_t>(data_[pos_ + 2]) << 16) |
              (static_cast<std::uint32_t>(data_[pos_ + 3]) << 24);
        pos_ += 4;
        return true;
    }
    bool U64(std::uint64_t& out) {
        if (!Need(8)) return false;
        out = 0;
        for (int i = 0; i < 8; ++i) out |= (static_cast<std::uint64_t>(data_[pos_ + static_cast<std::size_t>(i)]) << (i * 8));
        pos_ += 8;
        return true;
    }
    bool F32(float& out) {
        std::uint32_t bits = 0;
        if (!U32(bits)) return false;
        std::memcpy(&out, &bits, sizeof(out));
        return true;
    }
    bool String32(std::string& out, std::size_t maxLen, const char* fieldName, std::string* err) {
        std::uint32_t n = 0;
        if (!U32(n)) { SetErr(err, fieldName, "truncated length"); return false; }
        if (n > maxLen) { SetErr(err, fieldName, "exceeds maximum length"); return false; }
        if (!Need(n)) { SetErr(err, fieldName, "truncated string"); return false; }
        out.assign(reinterpret_cast<const char*>(data_ + pos_), n);
        pos_ += n;
        if (!ValidateUtf8(out)) { SetErr(err, fieldName, "is not valid UTF-8"); return false; }
        return true;
    }

private:
    bool Need(std::size_t n) {
        if (!ok_) return false;
        if (n > len_ - pos_) { ok_ = false; return false; }
        return true;
    }
    static void SetErr(std::string* err, const char* fieldName, const char* msg) {
        if (err) *err = std::string(fieldName) + " " + msg;
    }

    const std::uint8_t* data_;
    std::size_t len_;
    std::size_t pos_;
    bool ok_;
};

// ---------------------------------------------------------------- UTF-8 & text

inline bool DecodeUtf8CodePoint(const std::string& s, std::size_t& i, std::uint32_t& cp) {
    if (i >= s.size()) return false;
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80u) { cp = c0; ++i; return true; }

    std::size_t need = 0;
    std::uint32_t minCp = 0;
    if ((c0 & 0xE0u) == 0xC0u) { cp = c0 & 0x1Fu; need = 1; minCp = 0x80u; }
    else if ((c0 & 0xF0u) == 0xE0u) { cp = c0 & 0x0Fu; need = 2; minCp = 0x800u; }
    else if ((c0 & 0xF8u) == 0xF0u) { cp = c0 & 0x07u; need = 3; minCp = 0x10000u; }
    else return false;

    if (i + need >= s.size()) return false;
    for (std::size_t k = 1; k <= need; ++k) {
        const unsigned char cx = static_cast<unsigned char>(s[i + k]);
        if ((cx & 0xC0u) != 0x80u) return false;
        cp = (cp << 6) | (cx & 0x3Fu);
    }
    if (cp < minCp || cp > 0x10FFFFu) return false;
    if (cp >= 0xD800u && cp <= 0xDFFFu) return false; // UTF-16 surrogate encoded in UTF-8
    i += need + 1;
    return true;
}

inline bool ValidateUtf8(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size()) {
        std::uint32_t cp = 0;
        if (!DecodeUtf8CodePoint(s, i, cp)) return false;
    }
    return true;
}

inline std::string TruncateUtf8Bytes(const std::string& s, std::size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    std::size_t cut = maxBytes;
    // Do not leave a dangling continuation byte at the cut boundary.
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) --cut;
    return s.substr(0, cut);
}

inline std::string AsciiLower(std::string s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 'A' && c <= 'Z') s[i] = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

inline std::string TrimAsciiSpaces(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

// Rejects invalid UTF-8 and disallowed control code points; tabs/newlines become spaces;
// truncates to <= kMaxSpokenTextBytes at a valid UTF-8 boundary; trims outer spaces.
inline bool SanitizeSpokenText(const std::string& raw, std::string& out, std::string& err) {
    out.clear();
    if (!ValidateUtf8(raw)) { err = "text is not valid UTF-8"; return false; }
    std::string normalized;
    normalized.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t start = i;
        std::uint32_t cp = 0;
        if (!DecodeUtf8CodePoint(raw, i, cp)) { err = "text is not valid UTF-8"; return false; }
        if (cp == '\t' || cp == '\r' || cp == '\n') {
            normalized.push_back(' ');
            continue;
        }
        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) {
            err = "text contains disallowed control character";
            return false;
        }
        normalized.append(raw, start, i - start);
    }
    std::string trimmed = TrimAsciiSpaces(normalized);
    if (trimmed.empty()) { err = "text is empty after sanitization"; return false; }
    if (trimmed.size() > kMaxSpokenTextBytes) {
        trimmed = TruncateUtf8Bytes(trimmed, kMaxSpokenTextBytes);
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    }
    if (trimmed.empty()) { err = "text is empty after truncation"; return false; }
    if (!ValidateUtf8(trimmed)) { err = "text truncation produced invalid UTF-8"; return false; }
    out.swap(trimmed);
    return true;
}

// Normalizes a transcript (whisper output) into bounded single-line UTF-8 for IPC.
inline bool SanitizeTranscriptText(const std::string& raw, std::string& out, bool& outTruncated, std::string& err) {
    out.clear();
    outTruncated = false;
    if (!ValidateUtf8(raw)) { err = "transcript is not valid UTF-8"; return false; }
    std::string normalized;
    normalized.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const std::size_t start = i;
        std::uint32_t cp = 0;
        if (!DecodeUtf8CodePoint(raw, i, cp)) { err = "transcript is not valid UTF-8"; return false; }
        if (cp == '\t' || cp == '\r' || cp == '\n') { normalized.push_back(' '); continue; }
        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) { normalized.push_back(' '); continue; }
        normalized.append(raw, start, i - start);
    }
    std::string trimmed = TrimAsciiSpaces(normalized);
    if (trimmed.size() > kMaxSttTranscriptBytes) {
        trimmed = TruncateUtf8Bytes(trimmed, kMaxSttTranscriptBytes);
        outTruncated = true;
        while (!trimmed.empty() && trimmed.back() == ' ') trimmed.pop_back();
    }
    out.swap(trimmed);
    return true;
}

// ---------------------------------------------------------------- frame codec

inline bool EncodeFrame(const WorkerFrame& frame, std::vector<std::uint8_t>& out) {
    if (frame.payload.size() > ipc::kMaxIpcPayloadBytes) return false;
    out.clear();
    out.reserve(kFrameHeaderBytes + frame.payload.size());
    AppendU32LE(out, ipc::kIpcMagic);
    out.push_back(static_cast<std::uint8_t>(frame.type));
    AppendU32LE(out, frame.jobId);
    AppendU32LE(out, static_cast<std::uint32_t>(frame.payload.size()));
    out.insert(out.end(), frame.payload.begin(), frame.payload.end());
    return true;
}

inline bool DecodeFrameHeader(const std::uint8_t header[kFrameHeaderBytes], ipc::FrameHeader& out) {
    std::uint32_t magic = 0;
    std::uint32_t len = 0;
    magic = static_cast<std::uint32_t>(header[0]) |
            (static_cast<std::uint32_t>(header[1]) << 8) |
            (static_cast<std::uint32_t>(header[2]) << 16) |
            (static_cast<std::uint32_t>(header[3]) << 24);
    if (magic != ipc::kIpcMagic) return false;
    out.magic = magic;
    out.type = header[4];
    out.jobId = static_cast<std::uint32_t>(header[5]) |
                (static_cast<std::uint32_t>(header[6]) << 8) |
                (static_cast<std::uint32_t>(header[7]) << 16) |
                (static_cast<std::uint32_t>(header[8]) << 24);
    len = static_cast<std::uint32_t>(header[9]) |
          (static_cast<std::uint32_t>(header[10]) << 8) |
          (static_cast<std::uint32_t>(header[11]) << 16) |
          (static_cast<std::uint32_t>(header[12]) << 24);
    if (len > ipc::kMaxIpcPayloadBytes) return false;
    out.payloadLen = len;
    return true;
}

inline bool DecodeFrameObject(const std::vector<std::uint8_t>& bytes, WorkerFrame& out) {
    if (bytes.size() < kFrameHeaderBytes) return false;
    ipc::FrameHeader header;
    if (!DecodeFrameHeader(bytes.data(), header)) return false;
    if (bytes.size() != kFrameHeaderBytes + header.payloadLen) return false;
    out.type = static_cast<ipc::FrameType>(header.type);
    out.jobId = header.jobId;
    out.payload.assign(bytes.begin() + static_cast<std::ptrdiff_t>(kFrameHeaderBytes), bytes.end());
    return true;
}

inline std::vector<std::uint8_t> EncodeEndPayload(ipc::JobEndStatus status) {
    return std::vector<std::uint8_t>(1, static_cast<std::uint8_t>(status));
}

inline bool DecodeEndPayload(const std::vector<std::uint8_t>& payload, ipc::JobEndStatus& status) {
    if (payload.size() != 1) return false;
    const std::uint8_t v = payload[0];
    if (v > static_cast<std::uint8_t>(ipc::JobEndStatus::PcmCapExceeded)) return false;
    status = static_cast<ipc::JobEndStatus>(v);
    return true;
}

inline bool LaunchNonceIsNonZero(const std::uint8_t* nonce, std::size_t len) {
    if (nonce == nullptr) return false;
    for (std::size_t i = 0; i < len; ++i) {
        if (nonce[i] != 0) return true;
    }
    return false;
}

// Validates the mandatory first Host -> Worker Hello frame. The nonce arrives only in the
// inherited pipe frame (never process args); at least one non-zero byte is required.
inline bool ValidateLaunchHello(const WorkerFrame& frame,
                                std::uint8_t nonceOut[ipc::kLaunchNonceBytes],
                                std::string& errOut) {
    errOut.clear();
    if (frame.type != ipc::FrameType::Hello) {
        errOut = "expected Hello as the first worker frame";
        return false;
    }
    if (frame.jobId != 0) {
        errOut = "Hello frame jobId must be 0";
        return false;
    }
    if (frame.payload.size() != sizeof(ipc::LaunchHelloPayload)) {
        errOut = "Hello payload must be 36 bytes";
        return false;
    }
    ipc::LaunchHelloPayload hello;
    std::memset(&hello, 0, sizeof(hello));
    std::memcpy(&hello, frame.payload.data(), sizeof(hello));
    if (hello.protocolVersion != kLaunchHelloProtocolVersion) {
        errOut = "unsupported Hello protocol version";
        return false;
    }
    if (!LaunchNonceIsNonZero(hello.nonce, ipc::kLaunchNonceBytes)) {
        errOut = "Hello launch nonce must not be all zero";
        return false;
    }
    if (nonceOut != nullptr) {
        std::memcpy(nonceOut, hello.nonce, ipc::kLaunchNonceBytes);
    }
    return true;
}

inline std::vector<std::uint8_t> EncodeErrorMessage(const std::string& message) {
    std::string clean;
    if (!ValidateUtf8(message)) {
        clean = "error (non-UTF-8 reason suppressed)";
    } else {
        clean = message;
        // Error reasons are diagnostics only; strip control characters.
        for (std::size_t i = 0; i < clean.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(clean[i]);
            if (c < 0x20u || c == 0x7Fu) clean[i] = ' ';
        }
        clean = TruncateUtf8Bytes(clean, kMaxReasonBytes);
    }
    return std::vector<std::uint8_t>(clean.begin(), clean.end());
}

// ---------------------------------------------------------------- payload codecs

struct SpeakPayload {
    std::uint16_t version = kWorkerPayloadVersion;
    std::uint16_t flags = 0;
    float speed = 1.0f;
    std::uint32_t expiryMs = twow_voice::kDefaultUtteranceExpiryMs;
    std::string lang = "en";
    std::string refPath; // optional addon-relative reference clip path
    std::uint8_t sex = kSpeakSexUnspecified;
    std::string race;
    std::string speakerName;
    std::string voiceKey; // optional explicit "<take>:v<0..2>"
    std::string text;
};

inline bool EncodeSpeakPayload(const SpeakPayload& p, std::vector<std::uint8_t>& out, std::string* err = nullptr) {
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported speak payload version"; return false; }
    if ((p.flags & ~kSpeakFlagKnownMask) != 0) { if (err) *err = "unknown speak flags"; return false; }
    if (!std::isfinite(p.speed)) { if (err) *err = "speed is not finite"; return false; }
    if (p.sex > kSpeakSexFemale) { if (err) *err = "invalid sex code"; return false; }
    if (p.lang.size() > 16 || p.refPath.size() > 260 || p.race.size() > 32 ||
        p.speakerName.size() > 64 || p.voiceKey.size() > 64 || p.text.size() > twow_voice::kMaxSpokenTextBytes) {
        if (err) *err = "speak field exceeds bound";
        return false;
    }
    if (!ValidateUtf8(p.lang) || !ValidateUtf8(p.refPath) || !ValidateUtf8(p.race) ||
        !ValidateUtf8(p.speakerName) || !ValidateUtf8(p.voiceKey) || !ValidateUtf8(p.text)) {
        if (err) *err = "speak field is not valid UTF-8";
        return false;
    }
    ByteWriter w;
    w.U16(p.version);
    w.U16(p.flags);
    w.F32(p.speed);
    w.U32(p.expiryMs);
    w.String32(p.lang);
    w.String32(p.refPath);
    w.U8(p.sex);
    w.U8(0);
    w.U8(0);
    w.U8(0);
    w.String32(p.race);
    w.String32(p.speakerName);
    w.String32(p.voiceKey);
    w.String32(p.text);
    if (w.Bytes().size() > ipc::kMaxIpcPayloadBytes) { if (err) *err = "speak payload too large"; return false; }
    out = w.Bytes();
    return true;
}

inline bool DecodeSpeakPayload(const std::uint8_t* data, std::size_t len, SpeakPayload& p, std::string* err = nullptr) {
    p = SpeakPayload();
    if (!data) { if (err) *err = "missing speak payload"; return false; }
    ByteReader r(data, len);
    std::uint8_t reserved = 0;
    if (!r.U16(p.version) || !r.U16(p.flags) || !r.F32(p.speed) || !r.U32(p.expiryMs)) {
        if (err) *err = "truncated speak payload header";
        return false;
    }
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported speak payload version"; return false; }
    if ((p.flags & ~kSpeakFlagKnownMask) != 0) { if (err) *err = "unknown speak flags"; return false; }
    if (!std::isfinite(p.speed)) { if (err) *err = "speed is not finite"; return false; }
    if (!r.String32(p.lang, 16, "lang", err)) return false;
    if (!r.String32(p.refPath, 260, "reference path", err)) return false;
    if (!r.U8(p.sex)) { if (err) *err = "truncated speak payload sex"; return false; }
    if (!r.U8(reserved) || !r.U8(reserved) || !r.U8(reserved)) { if (err) *err = "truncated speak payload reserved"; return false; }
    if (reserved != 0) { if (err) *err = "non-zero speak payload reserved bytes"; return false; }
    if (p.sex > kSpeakSexFemale) { if (err) *err = "invalid sex code"; return false; }
    if (!r.String32(p.race, 32, "race", err)) return false;
    if (!r.String32(p.speakerName, 64, "speaker name", err)) return false;
    if (!r.String32(p.voiceKey, 64, "voice key", err)) return false;
    if (!r.String32(p.text, twow_voice::kMaxSpokenTextBytes, "text", err)) return false;
    if (!r.AtEnd()) { if (err) *err = "trailing bytes in speak payload"; return false; }
    return true;
}

struct SttStartPayload {
    std::uint16_t version = kWorkerPayloadVersion;
    std::uint16_t flags = 0;
    std::uint32_t sampleRate = twow_voice::kSttSampleRateHz;
    float maxSeconds = static_cast<float>(twow_voice::kMaxUtteranceSeconds);
    std::string lang = "en";
};

inline bool EncodeSttStartPayload(const SttStartPayload& p, std::vector<std::uint8_t>& out, std::string* err = nullptr) {
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported stt start version"; return false; }
    if (p.lang.size() > 16 || !ValidateUtf8(p.lang)) { if (err) *err = "stt lang invalid"; return false; }
    if (!std::isfinite(p.maxSeconds)) { if (err) *err = "maxSeconds not finite"; return false; }
    ByteWriter w;
    w.U16(p.version);
    w.U16(p.flags);
    w.U32(p.sampleRate);
    w.F32(p.maxSeconds);
    w.String32(p.lang);
    out = w.Bytes();
    return true;
}

inline bool DecodeSttStartPayload(const std::uint8_t* data, std::size_t len, SttStartPayload& p, std::string* err = nullptr) {
    p = SttStartPayload();
    if (!data) { if (err) *err = "missing stt start payload"; return false; }
    ByteReader r(data, len);
    if (!r.U16(p.version) || !r.U16(p.flags) || !r.U32(p.sampleRate) || !r.F32(p.maxSeconds)) {
        if (err) *err = "truncated stt start payload";
        return false;
    }
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported stt start version"; return false; }
    if ((p.flags & ~kSttStartFlagAllowAutoDetect) != 0) { if (err) *err = "unknown stt start flags"; return false; }
    if (!std::isfinite(p.maxSeconds)) { if (err) *err = "stt maxSeconds is not finite"; return false; }
    if (!r.String32(p.lang, 16, "stt lang", err)) return false;
    if (!r.AtEnd()) { if (err) *err = "trailing bytes in stt start payload"; return false; }
    return true;
}

struct SttResultPayload {
    std::uint16_t version = kWorkerPayloadVersion;
    std::uint8_t flags = 0;
    float confidence = 0.0f;
    std::string lang = "en";
    std::string text;
};

inline bool EncodeSttResultPayload(const SttResultPayload& p, std::vector<std::uint8_t>& out, std::string* err = nullptr) {
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported stt result version"; return false; }
    if ((p.flags & static_cast<std::uint8_t>(~kSttResultFlagKnownMask)) != 0) { if (err) *err = "unknown stt result flags"; return false; }
    if (p.lang.size() > 16 || !ValidateUtf8(p.lang)) { if (err) *err = "stt result lang invalid"; return false; }
    if (p.text.size() > kMaxSttTranscriptBytes || !ValidateUtf8(p.text)) { if (err) *err = "stt result text invalid"; return false; }
    if (!std::isfinite(p.confidence)) { if (err) *err = "stt result confidence not finite"; return false; }
    const float conf = std::max(0.0f, std::min(1.0f, p.confidence));
    ByteWriter w;
    w.U16(p.version);
    w.U8(p.flags);
    w.U8(0);
    w.F32(conf);
    w.String32(p.lang);
    w.String32(p.text);
    if (w.Bytes().size() > kMaxSttControlPayloadBytes) { if (err) *err = "stt result payload too large"; return false; }
    out = w.Bytes();
    return true;
}

inline bool DecodeSttResultPayload(const std::uint8_t* data, std::size_t len, SttResultPayload& p, std::string* err = nullptr) {
    p = SttResultPayload();
    if (!data) { if (err) *err = "missing stt result payload"; return false; }
    ByteReader r(data, len);
    std::uint8_t reserved = 0;
    if (!r.U16(p.version) || !r.U8(p.flags) || !r.U8(reserved) || !r.F32(p.confidence)) {
        if (err) *err = "truncated stt result payload";
        return false;
    }
    if (p.version != kWorkerPayloadVersion) { if (err) *err = "unsupported stt result version"; return false; }
    if ((p.flags & static_cast<std::uint8_t>(~kSttResultFlagKnownMask)) != 0) { if (err) *err = "unknown stt result flags"; return false; }
    if (reserved != 0) { if (err) *err = "non-zero stt result reserved"; return false; }
    if (!std::isfinite(p.confidence)) { if (err) *err = "stt result confidence not finite"; return false; }
    if (!r.String32(p.lang, 16, "stt result lang", err)) return false;
    if (!r.String32(p.text, kMaxSttTranscriptBytes, "stt result text", err)) return false;
    if (!r.AtEnd()) { if (err) *err = "trailing bytes in stt result payload"; return false; }
    return true;
}

// ---------------------------------------------------------------- path sandbox

inline bool IsWindowsReservedName(const std::string& segment) {
    std::string upper;
    upper.reserve(segment.size());
    for (std::size_t i = 0; i < segment.size(); ++i) {
        const char c = segment[i];
        if (c == '.') break;
        upper.push_back((c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c);
    }
    while (!upper.empty() && upper.back() == ' ') upper.pop_back();
    if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") return true;
    if (upper.size() == 4 && (upper.compare(0, 3, "COM") == 0 || upper.compare(0, 3, "LPT") == 0) &&
        upper[3] >= '1' && upper[3] <= '9') {
        return true;
    }
    return false;
}

inline void NormalizeSlashes(std::string& s) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\') s[i] = '/';
    }
}

inline bool HasDisallowedPathChars(const std::string& s) {
    if (!ValidateUtf8(s)) return true;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20u || c == 0x7Fu) return true;
    }
    return false;
}

// Validates a pure relative path under the addon root; rejects absolute paths, drive/ADS colons,
// traversal segments, empty segments, Windows-reserved device names and trailing dots/spaces.
// On success outRel is '/'-separated and canonical relative.
inline bool NormalizeRelativeAddonPath(const std::string& raw, std::string& outRel, std::string& err) {
    outRel.clear();
    err.clear();
    if (raw.empty()) { err = "reference path is empty"; return false; }
    if (raw.size() > 260) { err = "reference path too long"; return false; }
    if (!ValidateUtf8(raw)) { err = "reference path is not valid UTF-8"; return false; }
    if (HasDisallowedPathChars(raw)) { err = "reference path contains control character"; return false; }
    std::string p = raw;
    NormalizeSlashes(p);
    if (p.empty() || p[0] == '/') { err = "absolute paths are not allowed"; return false; }
    if (p.find(':') != std::string::npos) { err = "colon is not allowed in reference path"; return false; }
    if (p[p.size() - 1] == '/') { err = "reference path has trailing slash"; return false; }

    std::vector<std::string> segments;
    std::size_t start = 0;
    while (start <= p.size()) {
        std::size_t slash = p.find('/', start);
        if (slash == std::string::npos) slash = p.size();
        const std::string seg = p.substr(start, slash - start);
        if (seg.empty()) { err = "empty path segment"; return false; }
        if (seg == "." || seg == "..") { err = "path traversal segment is not allowed"; return false; }
        if (seg.size() > 80) { err = "path segment too long"; return false; }
        if (seg[0] == ' ' || seg[seg.size() - 1] == ' ' || seg[seg.size() - 1] == '.') {
            err = "path segment has leading/trailing space or trailing dot";
            return false;
        }
        if (IsWindowsReservedName(seg)) { err = "reserved Windows device name in path"; return false; }
        segments.push_back(seg);
        if (slash == p.size()) break;
        start = slash + 1;
    }
    if (segments.empty()) { err = "reference path has no segments"; return false; }

    std::string joined;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i) joined.push_back('/');
        joined += segments[i];
    }
    if (joined.size() > 240) { err = "relative reference path too long"; return false; }
    outRel.swap(joined);
    return true;
}

// Resolves an addon-relative reference path (optionally prefixed with "Interface/AddOns/<folder>/")
// against a configured addon root. Canonical containment is enforced lexically; the backend also
// rejects reparse points/symlinks before opening the decoded file.
inline bool ResolveAddonPath(const std::string& addonRoot,
                             const std::string& rawRef,
                             std::string& outFullPath,
                             std::string& outRelPath,
                             std::string& err) {
    outFullPath.clear();
    outRelPath.clear();
    err.clear();
    if (addonRoot.empty()) { err = "addon root is not configured"; return false; }
    if (addonRoot.size() > 512 || !ValidateUtf8(addonRoot)) { err = "addon root is invalid"; return false; }
    if (HasDisallowedPathChars(addonRoot)) { err = "addon root contains control character"; return false; }
    std::string root = addonRoot;
    NormalizeSlashes(root);
    while (root.size() > 1 && root[root.size() - 1] == '/') root.pop_back();
    if (root.empty()) { err = "addon root is empty"; return false; }
    // Root must be absolute-like: leading '/' (POSIX) or drive/UNC path with colon in first segment.
    if (root[0] != '/' && root.find(':') == std::string::npos) {
        err = "addon root must be an absolute path";
        return false;
    }
    // Reject traversal segments in the configured root itself.
    {
        std::size_t s = (root[0] == '/') ? 1 : 0;
        while (s <= root.size()) {
            std::size_t slash = root.find('/', s);
            if (slash == std::string::npos) slash = root.size();
            const std::string seg = root.substr(s, slash - s);
            if (seg == "..") { err = "addon root contains traversal segment"; return false; }
            if (slash == root.size()) break;
            s = slash + 1;
        }
    }
    const std::size_t lastSlash = root.find_last_of('/');
    const std::string rootFolder = (lastSlash == std::string::npos) ? root : root.substr(lastSlash + 1);
    if (rootFolder.empty()) { err = "addon root has no folder name"; return false; }

    if (rawRef.empty()) { err = "reference path is empty"; return false; }
    std::string pref = rawRef;
    NormalizeSlashes(pref);
    const std::string lower = AsciiLower(pref);
    const std::string ifacePrefix = "interface/addons/";
    if (lower.compare(0, ifacePrefix.size(), ifacePrefix) == 0) {
        const std::string rest = pref.substr(ifacePrefix.size());
        const std::size_t slash = rest.find('/');
        if (slash == std::string::npos) { err = "reference path missing addon-relative portion"; return false; }
        const std::string folder = rest.substr(0, slash);
        if (AsciiLower(folder) != AsciiLower(rootFolder)) {
            err = "reference path is outside the configured addon root";
            return false;
        }
        pref = rest.substr(slash + 1);
    }

    std::string rel;
    if (!NormalizeRelativeAddonPath(pref, rel, err)) return false;

    std::string full = root + "/" + rel;
    if (full.compare(0, root.size() + 1, root + "/") != 0) {
        err = "reference path escapes addon root";
        return false;
    }
#ifdef _WIN32
    for (std::size_t i = 0; i < full.size(); ++i) {
        if (full[i] == '/') full[i] = '\\';
    }
#endif
    outFullPath.swap(full);
    outRelPath.swap(rel);
    return true;
}

inline bool HasAllowedReferenceExtension(const std::string& relOrFull) {
    std::string lower = AsciiLower(relOrFull);
    const std::size_t dot = lower.find_last_of('.');
    if (dot == std::string::npos) return false;
    const std::string ext = lower.substr(dot);
    return ext == ".mp3" || ext == ".wav";
}

// ---------------------------------------------------------------- transport

class PipeFrameSink : public IFrameSink {
public:
    explicit PipeFrameSink(std::FILE* out) : out_(out), broken_(false) {}
    bool Emit(const WorkerFrame& frame) override {
        std::lock_guard<std::mutex> lock(mu_);
        if (broken_ || !out_) return false;
        std::vector<std::uint8_t> bytes;
        if (!EncodeFrame(frame, bytes)) { broken_ = true; return false; }
        if (bytes.empty()) return true;
        const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), out_);
        if (written != bytes.size() || std::fflush(out_) != 0) {
            broken_ = true;
            return false;
        }
        return true;
    }
    bool Healthy() const override {
        std::lock_guard<std::mutex> lock(mu_);
        return !broken_ && out_ != nullptr;
    }

private:
    std::FILE* out_;
    mutable std::mutex mu_;
    bool broken_;
};

// Reads one framed message from a binary stream. Returns false on EOF/error.
// Distinguishes clean EOF (eof=true, err empty) from framing/IO errors (eof=false, err non-empty).
inline bool ReadFrame(std::FILE* in, WorkerFrame& out, bool& eof, std::string& err) {
    out = WorkerFrame();
    eof = false;
    err.clear();
    if (!in) { err = "input stream is null"; return false; }

    std::uint8_t headerBytes[kFrameHeaderBytes];
    std::size_t got = 0;
    while (got < kFrameHeaderBytes) {
        const std::size_t n = std::fread(headerBytes + got, 1, kFrameHeaderBytes - got, in);
        if (n == 0) {
            if (std::ferror(in)) { err = "I/O error while reading frame header"; return false; }
            if (got == 0) { eof = true; return false; }
            err = "truncated frame header";
            return false;
        }
        got += n;
    }

    ipc::FrameHeader header;
    if (!DecodeFrameHeader(headerBytes, header)) {
        err = "invalid frame magic or payload length";
        return false;
    }
    out.type = static_cast<ipc::FrameType>(header.type);
    out.jobId = header.jobId;
    out.payload.resize(header.payloadLen);
    if (header.payloadLen > 0) {
        std::size_t pgot = 0;
        while (pgot < header.payloadLen) {
            const std::size_t n = std::fread(out.payload.data() + pgot, 1, header.payloadLen - pgot, in);
            if (n == 0) {
                if (std::ferror(in)) err = "I/O error while reading frame payload";
                else err = "truncated frame payload";
                return false;
            }
            pgot += n;
        }
    }
    return true;
}

// Reads and validates the mandatory first Host -> Worker Hello frame from stdin.
// Callers must emit a bounded Fatal diagnostic and exit non-zero on failure before Ready.
inline bool ReadAndValidateLaunchHello(std::FILE* in,
                                       std::uint8_t nonceOut[ipc::kLaunchNonceBytes],
                                       std::string& errOut,
                                       bool* eofOut = nullptr) {
    errOut.clear();
    if (eofOut != nullptr) *eofOut = false;
    WorkerFrame frame;
    bool eof = false;
    std::string readErr;
    if (!ReadFrame(in, frame, eof, readErr)) {
        if (eof) {
            errOut = "missing mandatory Hello frame (stdin closed)";
        } else {
            errOut = readErr.empty() ? "failed to read mandatory Hello frame" : readErr;
        }
        if (eofOut != nullptr) *eofOut = eof;
        return false;
    }
    return ValidateLaunchHello(frame, nonceOut, errOut);
}

// ---------------------------------------------------------------- clocks & priority

inline std::uint64_t SteadyNowMs() {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

inline void ApplyBelowNormalProcessPriority() {
#ifdef _WIN32
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
#else
    (void)nice(5);
#endif
}

} // namespace worker
} // namespace twow_voice

#endif // TWOW_VOICE_WORKER_IPC_HPP
