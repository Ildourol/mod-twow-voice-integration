#pragma once

#ifndef TWOW_VOICE_MODE_POLICY_HPP
#define TWOW_VOICE_MODE_POLICY_HPP

// Pure C++14 policy helper for the 3 addon-selectable Voice Modes:
//   Option 1 (players) : P2P real voice ONLY; STT disabled; normal bot chat.
//   Option 2 (both)    : DEFAULT — P2P real voice + silent Whisper/cloud STT directly to
//                        AzerothVoices + per-listener sound-only bot replies (fail-open).
//   Option 3 (bots)    : STT ONLY (no P2P TX); existing `auto` active-chat typing;
//                        replies always stay visible (hideBotChat applies only to
//                        proximity-voice Option 2 direct replies, never typed chat).
//
// Zero core or module dependencies so unit tests can include this standalone.

#include <cctype>
#include <cstdint>
#include <string>

namespace twow_voice {

enum class VoiceMode : std::uint8_t {
    Players = 1,
    Both    = 2,
    Bots    = 3
};

static constexpr VoiceMode kDefaultVoiceMode = VoiceMode::Both;

inline const char* VoiceModeName(VoiceMode mode) noexcept {
    switch (mode) {
        case VoiceMode::Players: return "players";
        case VoiceMode::Both:    return "both";
        case VoiceMode::Bots:    return "bots";
        default:                 return "players";
    }
}

inline bool ParseVoiceModeToken(const std::string& raw, VoiceMode& outMode) {
    std::string lower;
    lower.reserve(raw.size());
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        lower.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    if (lower == "players" || lower == "1") {
        outMode = VoiceMode::Players;
        return true;
    }
    if (lower == "both" || lower == "2") {
        outMode = VoiceMode::Both;
        return true;
    }
    if (lower == "bots" || lower == "3") {
        outMode = VoiceMode::Bots;
        return true;
    }
    return false;
}

inline float ClampBotsHearRadius(float radiusYards) noexcept {
    if (radiusYards < 1.0f) return 1.0f;
    if (radiusYards > 40.0f) return 40.0f;
    return radiusYards;
}

struct VoiceModeInput {
    VoiceMode requested = kDefaultVoiceMode;
    bool requestedHideBotChat = true;
    bool allowBotVoice = true;
    bool sttAvailable = false;
    bool ttsAvailable = false;
    bool proximityOptedIn = false;
    bool hasBotVoiceConsent = true;
};

struct VoiceModeEffective {
    VoiceMode requested = kDefaultVoiceMode;
    VoiceMode effective = VoiceMode::Players;
    bool p2pTxAllowed = false;
    bool sttTxAllowed = false;
    bool directTranscriptToAv = false;
    bool chatTypingStt = false;
    bool hideBotChatEffective = false;
    const char* reason = "ok";
};

inline VoiceModeEffective ComputeEffectiveVoiceMode(const VoiceModeInput& in) noexcept {
    VoiceModeEffective out;
    out.requested = in.requested;

    const bool botSttReady = in.allowBotVoice && in.sttAvailable && in.hasBotVoiceConsent;

    switch (in.requested) {
        case VoiceMode::Players:
            out.effective = VoiceMode::Players;
            out.p2pTxAllowed = in.proximityOptedIn;
            out.sttTxAllowed = false;
            out.directTranscriptToAv = false;
            out.chatTypingStt = false;
            out.hideBotChatEffective = false;
            out.reason = in.proximityOptedIn ? "ok" : "proximity_opt_out";
            break;

        case VoiceMode::Both:
            if (!botSttReady) {
                out.effective = VoiceMode::Players;
                out.p2pTxAllowed = in.proximityOptedIn;
                out.sttTxAllowed = false;
                out.directTranscriptToAv = false;
                out.chatTypingStt = false;
                out.hideBotChatEffective = false;
                out.reason = !in.allowBotVoice ? "bot_voice_disabled"
                           : !in.sttAvailable ? "stt_unavailable"
                           : "consent_required";
            } else if (!in.proximityOptedIn) {
                out.effective = VoiceMode::Bots;
                out.p2pTxAllowed = false;
                out.sttTxAllowed = true;
                if (in.requestedHideBotChat && in.ttsAvailable) {
                    out.directTranscriptToAv = true;
                    out.chatTypingStt = false;
                    out.hideBotChatEffective = true;
                } else {
                    out.directTranscriptToAv = false;
                    out.chatTypingStt = true;
                    out.hideBotChatEffective = false;
                }
                out.reason = "proximity_opt_out_degraded_to_bots";
            } else {
                out.effective = VoiceMode::Both;
                out.p2pTxAllowed = true;
                out.sttTxAllowed = true;
                out.directTranscriptToAv = true;
                out.chatTypingStt = false;
                out.hideBotChatEffective = in.requestedHideBotChat && in.ttsAvailable;
                out.reason = (in.requestedHideBotChat && !in.ttsAvailable)
                    ? "tts_unavailable_fail_open"
                    : "ok";
            }
            break;

        case VoiceMode::Bots:
            if (!botSttReady) {
                out.effective = VoiceMode::Players;
                out.p2pTxAllowed = in.proximityOptedIn;
                out.sttTxAllowed = false;
                out.directTranscriptToAv = false;
                out.chatTypingStt = false;
                out.hideBotChatEffective = false;
                out.reason = !in.allowBotVoice ? "bot_voice_disabled"
                           : !in.sttAvailable ? "stt_unavailable"
                           : "consent_required";
            } else {
                out.effective = VoiceMode::Bots;
                out.p2pTxAllowed = false;
                out.sttTxAllowed = true;
                if (in.requestedHideBotChat && in.ttsAvailable) {
                    out.directTranscriptToAv = true;
                    out.chatTypingStt = false;
                    out.hideBotChatEffective = true;
                    out.reason = "ok";
                } else {
                    out.directTranscriptToAv = false;
                    out.chatTypingStt = true;
                    out.hideBotChatEffective = false;
                    out.reason = (in.requestedHideBotChat && !in.ttsAvailable)
                        ? "tts_unavailable_fail_open"
                        : "ok";
                }
            }
            break;

        default:
            out.effective = VoiceMode::Players;
            out.p2pTxAllowed = in.proximityOptedIn;
            out.reason = "invalid_mode";
            break;
    }

    return out;
}

} // namespace twow_voice

#endif // TWOW_VOICE_MODE_POLICY_HPP
