#pragma once

#ifndef TWOW_VOICE_ADDON_FRAME_CODEC_HPP
#define TWOW_VOICE_ADDON_FRAME_CODEC_HPP

// Bounded TWV Addon Frame Codec & Reassembly Helpers (C++14-clean)
// Enforces <= 255 byte SendAddonMessage frames, <= 16 chunks, <= 4096 reassembled bytes, and 5s TTL.

#include "VoiceProtocol.hpp"
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace twow_voice {

// Server policy flags echoed in V1|CAPS and V1|POLICY (aligned with TwowVoiceProtocol.lua)
enum ServerPolicyFlags : std::uint32_t {
    POLICY_FLAG_NONE                  = 0x0000,
    POLICY_FLAG_LOCKED                = 0x0001, // Server policy overrides client
    POLICY_FLAG_CLOUD_FALLBACK        = 0x0002, // Cloud fallback allowed (default OFF)
    POLICY_FLAG_PROXIMITY_ENABLED     = 0x0004,
    POLICY_FLAG_WORLD_CHAT_AUDIO      = 0x0008, // Default OFF
    POLICY_FLAG_CLOUD_AUDIO_OPT_IN    = 0x0010, // Account opted into cloud audio
    POLICY_FLAG_VOICE_CMD_ENABLED     = 0x0020
};

inline bool IsValidUtf8String(const std::string& s) {
    const std::size_t n = s.size();
    std::size_t i = 0;
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        if (b0 <= 0x7Fu) {
            ++i;
        } else if ((b0 & 0xE0u) == 0xC0u) {
            if (i + 1 >= n || b0 < 0xC2u) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) return false;
            i += 2;
        } else if ((b0 & 0xF0u) == 0xE0u) {
            if (i + 2 >= n) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false;
            if (b0 == 0xEDu && b1 >= 0xA0u) return false;
            i += 3;
        } else if ((b0 & 0xF8u) == 0xF0u) {
            if (i + 3 >= n || b0 > 0xF4u) return false;
            const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
            const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
            const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false;
            if (b0 == 0xF4u && b1 > 0x8Fu) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

inline std::string TruncateUtf8Safe(const std::string& s, std::size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    std::size_t cut = maxBytes;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
        --cut;
    }
    return s.substr(0, cut);
}

inline bool IsSafeAddonToken(const std::string& s, std::size_t maxLen) {
    if (s.empty() || s.size() > maxLen) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.' || c == ':';
        if (!ok) return false;
    }
    return true;
}

inline bool IsSafeAddonVoiceKey(const std::string& s) {
    if (s.empty() || s.size() > 32) return false;
    const std::size_t colon = s.find(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size()) return false;
    if (s.find(':', colon + 1) != std::string::npos) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (i == colon) continue;
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return false;
    }
    return true;
}

inline bool IsSafeAddonLang(const std::string& s) {
    if (s.size() < 2 || s.size() > 16) return false;
    const unsigned char c0 = static_cast<unsigned char>(s[0]);
    if (!((c0 >= 'a' && c0 <= 'z') || (c0 >= 'A' && c0 <= 'Z'))) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) return false;
    }
    return true;
}

inline std::string EscapeAddonField(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch == '\\') out += "\\\\";
        else if (ch == '|') out += "\\p";
        else if (ch == '\n') out += "\\n";
        else if (ch == '\r') continue;
        else out.push_back(ch);
    }
    return out;
}

inline std::string UnescapeAddonField(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            const char nxt = s[i + 1];
            if (nxt == '\\') { out.push_back('\\'); ++i; continue; }
            if (nxt == 'p') { out.push_back('|'); ++i; continue; }
            if (nxt == 'n') { out.push_back('\n'); ++i; continue; }
        }
        out.push_back(s[i]);
    }
    return out;
}

inline std::vector<std::string> SplitUnescapedPipe(const std::string& s) {
    std::vector<std::string> parts;
    std::string cur;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            cur.push_back(s[i]);
            cur.push_back(s[i + 1]);
            ++i;
        } else if (s[i] == '|') {
            parts.push_back(UnescapeAddonField(cur));
            cur.clear();
        } else {
            cur.push_back(s[i]);
        }
    }
    parts.push_back(UnescapeAddonField(cur));
    return parts;
}

inline bool ChunkAddonBody(const std::string& msgId,
                           const std::string& body,
                           std::vector<std::string>& outFrames,
                           VoiceError& outErr) {
    outFrames.clear();
    if (body.size() > kMaxAddonReassembledBytes) {
        outErr = VoiceError::PayloadTooLarge;
        return false;
    }
    if (body.size() + 4 <= kMaxAddonFrameBytes) {
        outFrames.push_back(body);
        outErr = VoiceError::Ok;
        return true;
    }
    const std::size_t maxPayloadSlice = 190;
    const std::size_t total = (body.size() + maxPayloadSlice - 1) / maxPayloadSlice;
    if (total > kMaxAddonMultipartChunks) {
        outErr = VoiceError::PayloadTooLarge;
        return false;
    }
    for (std::size_t idx = 0; idx < total; ++idx) {
        const std::size_t off = idx * maxPayloadSlice;
        const std::size_t len = std::min(maxPayloadSlice, body.size() - off);
        std::ostringstream chunk;
        chunk << "V1|C|" << EscapeAddonField(msgId) << "|" << (idx + 1) << "/" << total << "|" << body.substr(off, len);
        if (chunk.str().size() + 4 > kMaxAddonFrameBytes) {
            outFrames.clear();
            outErr = VoiceError::PayloadTooLarge;
            return false;
        }
        outFrames.push_back(chunk.str());
    }
    outErr = VoiceError::Ok;
    return true;
}

inline bool EncodeVoiceLineAddonFrames(const VoiceLineMetadata& meta,
                                       std::vector<std::string>& outFrames,
                                       VoiceError& outErr) {
    outFrames.clear();
    if (meta.version != kProtocolVersion) { outErr = VoiceError::InvalidVersion; return false; }
    if (!IsSafeAddonToken(meta.msgId, 32)) { outErr = VoiceError::MalformedFrame; return false; }
    const std::string vkey = meta.voiceKey.empty() ? std::string("r0_m_s0:v0") : meta.voiceKey;
    const std::string lang = meta.lang.empty() ? std::string("en") : meta.lang;
    if (!IsSafeAddonVoiceKey(vkey) || !IsSafeAddonLang(lang)) { outErr = VoiceError::MalformedFrame; return false; }
    if (meta.expiryMs == 0 || meta.expiryMs > 60000u) { outErr = VoiceError::MalformedFrame; return false; }

    std::string text = TruncateUtf8Safe(meta.text, kMaxSpokenTextBytes);
    if (text.empty() || !IsValidUtf8String(text)) { outErr = VoiceError::MalformedFrame; return false; }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x20u || c == 0x7Fu) { outErr = VoiceError::MalformedFrame; return false; }
    }

    std::ostringstream oss;
    oss << "V1|LINE|" << EscapeAddonField(meta.msgId)
        << "|0x" << std::hex << meta.speakerGuid << std::dec
        << "|" << static_cast<unsigned>(meta.scope)
        << "|" << EscapeAddonField(vkey)
        << "|" << EscapeAddonField(lang)
        << "|" << meta.tsMs
        << "|" << meta.expiryMs
        << "|" << meta.flags
        << "|" << EscapeAddonField(text);

    return ChunkAddonBody(meta.msgId, oss.str(), outFrames, outErr);
}

inline std::string PresetToWireString(VoicePreset p) {
    if (p == VoicePreset::Cloud) return "cloud";
    if (p == VoicePreset::Custom) return "custom";
    return "hybrid";
}

// V1|CAPS|<serverProto>|<effectivePreset>|<serverPolicyFlags>|<voiceCatalogVersion>|<cloudOptInRequired>
inline bool EncodeServerCapsFrame(VoicePreset effectivePreset,
                                  std::uint32_t policyFlags,
                                  const std::string& catalogVersion,
                                  bool cloudOptInRequired,
                                  std::string& outFrame) {
    if (!IsSafeAddonToken(catalogVersion, 32)) return false;
    std::ostringstream oss;
    oss << "V1|CAPS|" << static_cast<unsigned>(kProtocolVersion)
        << "|" << PresetToWireString(effectivePreset)
        << "|" << policyFlags
        << "|" << catalogVersion
        << "|" << (cloudOptInRequired ? 1 : 0);
    outFrame = oss.str();
    return (outFrame.size() + 4 <= kMaxAddonFrameBytes);
}

// V1|CANCEL|<targetId>|<reason>
inline bool EncodeVoiceCancelFrame(const std::string& targetId,
                                   const std::string& reason,
                                   std::string& outFrame) {
    if (!IsSafeAddonToken(targetId, 32)) return false;
    std::string safeReason = reason.empty() ? std::string("cancelled") : reason;
    if (!IsSafeAddonToken(safeReason, 32)) safeReason = "cancelled";
    std::ostringstream oss;
    oss << "V1|CANCEL|" << targetId << "|" << safeReason;
    outFrame = oss.str();
    return (outFrame.size() + 4 <= kMaxAddonFrameBytes);
}

// V1|CMD_ACK|<cmdId>|<status>|<intent>|<detail>
inline bool EncodeCmdAckFrame(const std::string& cmdId,
                              const std::string& status,
                              const std::string& intent,
                              const std::string& detail,
                              std::string& outFrame) {
    if (!IsSafeAddonToken(cmdId, 32) || !IsSafeAddonToken(status, 24) || !IsSafeAddonToken(intent, 32)) {
        return false;
    }
    std::string safeDetail = TruncateUtf8Safe(detail, 120);
    if (!IsValidUtf8String(safeDetail)) safeDetail.clear();
    std::ostringstream oss;
    oss << "V1|CMD_ACK|" << cmdId << "|" << status << "|" << intent << "|" << EscapeAddonField(safeDetail);
    outFrame = oss.str();
    return (outFrame.size() + 4 <= kMaxAddonFrameBytes);
}

// V1|STT|<flags>|<lang>|<escapedText> (Server -> Client STT transcript delivery for Option 2)
inline bool EncodeServerSttFrame(std::uint8_t flags,
                                 const std::string& lang,
                                 const std::string& text,
                                 std::string& outFrame) {
    const std::string safeLang = IsSafeAddonLang(lang) ? lang : std::string("en");
    std::string clean = TruncateUtf8Safe(text, 200);
    if (clean.empty() || !IsValidUtf8String(clean)) return false;
    for (std::size_t i = 0; i < clean.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(clean[i]);
        if (c < 0x20u || c == 0x7Fu) return false;
    }
    for (;;) {
        std::ostringstream oss;
        oss << "V1|STT|" << static_cast<unsigned>(flags)
            << "|" << safeLang
            << "|" << EscapeAddonField(clean);
        outFrame = oss.str();
        if (outFrame.size() + 4 <= kMaxAddonFrameBytes) return true;
        if (clean.size() <= 1) return false;
        clean = TruncateUtf8Safe(clean, clean.size() - 16 < clean.size() ? clean.size() - 16 : clean.size() / 2);
    }
}

} // namespace twow_voice

#endif // TWOW_VOICE_ADDON_FRAME_CODEC_HPP
