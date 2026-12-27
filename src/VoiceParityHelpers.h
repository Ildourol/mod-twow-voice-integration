#pragma once

#ifndef TWOW_VOICE_PARITY_HELPERS_H
#define TWOW_VOICE_PARITY_HELPERS_H

// Pure C++14 voice parity helpers (zero external dependencies):
// - Safe WoW chat markup / hyperlink stripping for TTS normalization
// - Scope/flag-based TTS queue priority
// - VITS voiceKey validator (mirrors twow-voice-workers TtsBackendPolicy.hpp)
// - Fail-closed rights gate for external voice catalog entries

#include "TwowVoice/VoiceProtocol.hpp"

#include <cstddef>
#include <cstdint>
#include <string>

namespace twow_voice {

// Safely strips WoW color codes (|cAARRGGBB / |r), texture tags (|T...|t),
// and unwraps hyperlinks (|H...|h[Label]|h -> Label) without executing anything.
// Handles truncated/malformed escape sequences safely and collapses repeated spaces.
inline std::string StripWowMarkupForVoice(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    bool inHyperlink = false;
    bool inHyperlinkLabel = false;
    std::size_t i = 0;
    while (i < in.size()) {
        if (in[i] == '|' && i + 1u < in.size()) {
            const char code = in[i + 1u];
            if (code == '|') {
                out.push_back('|');
                i += 2u;
                continue;
            }
            if (code == 'c' || code == 'C') {
                // Skip |cAARRGGBB (10 chars total, or to end if truncated)
                i += (i + 10u <= in.size()) ? 10u : (in.size() - i);
                continue;
            }
            if (code == 'r' || code == 'R') {
                i += 2u;
                continue;
            }
            if (code == 'T') {
                // Skip texture tag |T...|t
                const std::size_t endTag = in.find("|t", i + 2u);
                if (endTag != std::string::npos) {
                    i = endTag + 2u;
                } else {
                    i = in.size();
                }
                continue;
            }
            if (code == 'H') {
                // Enter hyperlink payload; skip until |h
                const std::size_t hPos = in.find("|h", i + 2u);
                if (hPos != std::string::npos) {
                    inHyperlink = true;
                    inHyperlinkLabel = true;
                    i = hPos + 2u;
                } else {
                    i = in.size();
                }
                continue;
            }
            if (code == 'h') {
                if (inHyperlink && inHyperlinkLabel) {
                    inHyperlinkLabel = false;
                    inHyperlink = false;
                }
                i += 2u;
                continue;
            }
        }
        // Strip outer [ ] brackets only when directly inside an unwrapped hyperlink label.
        if (inHyperlinkLabel && (in[i] == '[' || in[i] == ']')) {
            ++i;
            continue;
        }
        out.push_back(in[i]);
        ++i;
    }

    // Collapse repeated ASCII spaces and trim ends.
    std::string clean;
    clean.reserve(out.size());
    bool prevSpace = true;
    for (std::size_t k = 0; k < out.size(); ++k) {
        const char ch = out[k];
        if (ch == ' ') {
            if (!prevSpace) {
                clean.push_back(' ');
                prevSpace = true;
            }
        } else {
            clean.push_back(ch);
            prevSpace = false;
        }
    }
    if (!clean.empty() && clean.back() == ' ') {
        clean.pop_back();
    }
    return clean;
}

// Higher value = higher TTS playback priority.
inline std::uint8_t ComputeTtsJobPriority(SpeechScope scope, std::uint16_t lineFlags) {
    int p = 20;
    switch (scope) {
        case SpeechScope::Whisper:
        case SpeechScope::Yell:
            p = 40;
            break;
        case SpeechScope::Party:
        case SpeechScope::Raid:
            p = 30;
            break;
        case SpeechScope::Guild:
        case SpeechScope::Officer:
            p = 25;
            break;
        case SpeechScope::Say:
            p = 20;
            break;
        case SpeechScope::NpcSay:
        case SpeechScope::NpcYell:
            p = 15;
            break;
        case SpeechScope::World:
        default:
            p = 10;
            break;
    }
    if ((lineFlags & LINE_FLAG_IS_BOT) == 0u && (lineFlags & LINE_FLAG_IS_NPC) == 0u) {
        p += 2;
    }
    if ((lineFlags & LINE_FLAG_INTERRUPT_LOW) != 0u) {
        p -= 5;
    }
    if (p < 1) p = 1;
    if (p > 255) p = 255;
    return static_cast<std::uint8_t>(p);
}

// Strict validator for "vits:<model_id>:<sid>" (matches twow-voice-workers).
inline bool IsValidVitsVoiceKey(const std::string& voiceKey) {
    const std::string prefix = "vits:";
    if (voiceKey.size() <= prefix.size() || voiceKey.size() > 64u) return false;
    if (voiceKey.compare(0, prefix.size(), prefix) != 0) return false;
    const std::size_t secondColon = voiceKey.find(':', prefix.size());
    if (secondColon == std::string::npos) return false;
    const std::string modelId = voiceKey.substr(prefix.size(), secondColon - prefix.size());
    const std::string sidStr = voiceKey.substr(secondColon + 1u);
    if (modelId.empty() || modelId.size() > 32u) return false;
    for (std::size_t i = 0; i < modelId.size(); ++i) {
        const char c = modelId[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    if (sidStr.empty() || sidStr.size() > 5u) return false;
    int sid = 0;
    for (std::size_t i = 0; i < sidStr.size(); ++i) {
        if (sidStr[i] < '0' || sidStr[i] > '9') return false;
        sid = sid * 10 + static_cast<int>(sidStr[i] - '0');
    }
    return sid <= 65535;
}

// Normalizes a client-selected Speaker Voice profile token into either "" ("auto"),
// or a validated "vits:<model_id>:<sid>" voice key for twow-voice-tts.
inline bool NormalizeClientVitsProfile(const std::string& raw,
                                       std::string& outVitsKey,
                                       std::string& outDisplayToken) {
    std::string s = raw;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] >= 'A' && s[i] <= 'Z') s[i] = static_cast<char>(s[i] - 'A' + 'a');
    }
    if (s.empty() || s == "auto") {
        outVitsKey.clear();
        outDisplayToken = "auto";
        return true;
    }
    if (IsValidVitsVoiceKey(s)) {
        outVitsKey = s;
        outDisplayToken = s;
        return true;
    }
    if (s.size() > 32u) return false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '_' || c == '-';
        if (!ok) return false;
    }
    outVitsKey = "vits:" + s + ":0";
    outDisplayToken = s;
    return true;
}

// Maps WoW GENDER_* (0=male, 1=female, 2=none) to WorkerIpc kSpeakSex* (0=unspecified, 1=male, 2=female).
inline std::uint8_t WowGenderToSpeakSex(std::uint8_t wowGender) {
    if (wowGender == 0u) return 1u;
    if (wowGender == 1u) return 2u;
    return 0u;
}

// Fail-closed rights gate: external catalog entries may only be auto-loaded/downloaded
// when rightsStatus is explicitly "verified" (never "unknown" or "blocked").
inline bool IsRightsAllowedForCatalogEntry(const std::string& rightsStatus) {
    return rightsStatus == "verified";
}

} // namespace twow_voice

#endif // TWOW_VOICE_PARITY_HELPERS_H
