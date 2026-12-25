#pragma once

#ifndef TWOW_VOICE_CONFIG_HPP
#define TWOW_VOICE_CONFIG_HPP

// Shared Configuration Policy, Preset Resolution, and Security Sanitizers (C++14-clean)

#include "VoiceProtocol.hpp"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>

namespace twow_voice {

enum class SttProvider : std::uint8_t {
    Disabled = 0,
    LocalWhisperCpp = 1,
    ServerOpenAiStt = 2
};

enum class TtsProvider : std::uint8_t {
    Disabled = 0,
    LocalPocketTts = 1,
    ServerOpenAiTts = 2
};

struct CloudSpendPolicy {
    bool cloudAudioOptInRequired = true;
    bool cloudFallbackEnabled = false; // MUST default false; no silent paid fallback
    double dailySpendCapUsd = 0.0;     // 0.0 or negative => FAIL CLOSED (zero cloud spend)
    std::uint32_t maxConcurrentPerPlayer = 2;
    std::uint32_t maxRetries = 2;
    std::uint32_t maxUtteranceSec = kMaxUtteranceSeconds;
};

struct EffectiveVoicePolicy {
    VoicePreset preset = VoicePreset::Hybrid;
    SttProvider stt = SttProvider::LocalWhisperCpp;
    TtsProvider tts = TtsProvider::LocalPocketTts;
    bool serverOverridesClient = true;
    bool cloudFallbackEnabled = false;
    bool worldChatAudioEnabled = false;
    float maxRangeYards = kDefaultMaxRangeYards;
    bool spatialAudioEnabled = true;
    bool stereoPanEnabled = true;
    bool accountCloudAudioOptIn = false;
    bool accountCloudLlmOptIn = false;
    CloudSpendPolicy cloudLimits;
};

// Fail-closed cloud audio authorization check
inline VoiceError CheckCloudAudioAllowed(const EffectiveVoicePolicy& policy,
                                         double currentDailySpendUsd,
                                         std::uint32_t playerInFlightCount) noexcept {
    if (!std::isfinite(policy.cloudLimits.dailySpendCapUsd) ||
        policy.cloudLimits.dailySpendCapUsd <= 0.0 ||
        !std::isfinite(currentDailySpendUsd) ||
        currentDailySpendUsd < 0.0 ||
        currentDailySpendUsd >= policy.cloudLimits.dailySpendCapUsd) {
        return VoiceError::SpendCapExceeded;
    }
    if (policy.cloudLimits.cloudAudioOptInRequired && !policy.accountCloudAudioOptIn) {
        return VoiceError::ConsentRequired;
    }
    if (playerInFlightCount >= policy.cloudLimits.maxConcurrentPerPlayer) {
        return VoiceError::RateLimited;
    }
    return VoiceError::Ok;
}

// Reconcile client request against server-authoritative policy (server always wins)
inline EffectiveVoicePolicy ResolveServerAuthoritativePolicy(const EffectiveVoicePolicy& serverPolicy,
                                                           VoicePreset requestedPreset,
                                                           SttProvider requestedStt,
                                                           TtsProvider requestedTts,
                                                           bool clientCloudOptIn) noexcept {
    EffectiveVoicePolicy out = serverPolicy;
    out.serverOverridesClient = true;
    out.accountCloudAudioOptIn = serverPolicy.accountCloudAudioOptIn && clientCloudOptIn;

    if (serverPolicy.preset == VoicePreset::Hybrid) {
        // Hybrid enforces local audio and disables silent cloud fallback
        out.stt = (requestedStt == SttProvider::Disabled) ? SttProvider::Disabled : SttProvider::LocalWhisperCpp;
        out.tts = (requestedTts == TtsProvider::Disabled) ? TtsProvider::Disabled : TtsProvider::LocalPocketTts;
        out.cloudFallbackEnabled = false;
        return out;
    }
    if (serverPolicy.preset == VoicePreset::Cloud) {
        out.stt = (requestedStt == SttProvider::Disabled) ? SttProvider::Disabled : SttProvider::ServerOpenAiStt;
        out.tts = (requestedTts == TtsProvider::Disabled) ? TtsProvider::Disabled : TtsProvider::ServerOpenAiTts;
        if (CheckCloudAudioAllowed(out, 0.0, 0) != VoiceError::Ok) {
            out.stt = SttProvider::Disabled;
            out.tts = TtsProvider::Disabled;
        }
        out.cloudFallbackEnabled = false;
        return out;
    }
    // Custom preset: permit independent selection only if server policy & consent/spend gates allow
    out.preset = VoicePreset::Custom;
    (void)requestedPreset;
    out.stt = requestedStt;
    out.tts = requestedTts;
    out.cloudFallbackEnabled = false;
    if (out.stt == SttProvider::ServerOpenAiStt && CheckCloudAudioAllowed(out, 0.0, 0) != VoiceError::Ok) {
        out.stt = SttProvider::Disabled;
    }
    if (out.tts == TtsProvider::ServerOpenAiTts && CheckCloudAudioAllowed(out, 0.0, 0) != VoiceError::Ok) {
        out.tts = TtsProvider::Disabled;
    }
    return out;
}

// Defense-in-depth guard matching TortoiseBots SanitizeCommandLikeChat (Wave B-02 §1.4):
// Prepends a leading space if message begins with '.' or '!' (excluding '..' and '!!').
inline std::string SanitizeCommandLikeChat(const std::string& input) {
    if (input.empty()) return input;
    const char c0 = input[0];
    if (c0 == '.' || c0 == '!') {
        if (input.size() >= 2 && input[1] == c0) {
            return input;
        }
        return std::string(" ") + input;
    }
    return input;
}

// Strict explicit voice command intent parser (closed allowlist; never arbitrary strings or GM/SQL/shell)
inline VoiceIntent ParseExplicitVoiceIntent(const std::string& normalizedText, std::string& outCanonicalBotSubcmd) {
    outCanonicalBotSubcmd.clear();
    if (normalizedText.empty()) return VoiceIntent::Unknown;

    // Trim & lowercase ASCII copy
    std::string s;
    s.reserve(normalizedText.size());
    for (std::size_t i = 0; i < normalizedText.size(); ++i) {
        unsigned char ch = static_cast<unsigned char>(normalizedText[i]);
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
        if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
        s.push_back(static_cast<char>(ch));
    }
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();

    // Reject anything containing shell/SQL/command meta characters or dot/bang prefixes
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char ch = s[i];
        if (ch == ';' || ch == '|' || ch == '&' || ch == '$' || ch == '`' || ch == '.' || ch == '!') {
            return VoiceIntent::Unknown;
        }
    }

    if (s == "follow" || s == "follow me") { outCanonicalBotSubcmd = "follow"; return VoiceIntent::Follow; }
    if (s == "stay" || s == "wait" || s == "hold") { outCanonicalBotSubcmd = "stay"; return VoiceIntent::Stay; }
    if (s == "attack" || s == "attack target") { outCanonicalBotSubcmd = "attack"; return VoiceIntent::AttackTarget; }
    if (s == "stop" || s == "stop attack") { outCanonicalBotSubcmd = "stop"; return VoiceIntent::StopAttack; }
    if (s == "heal" || s == "heal me") { outCanonicalBotSubcmd = "heal"; return VoiceIntent::HealTarget; }
    if (s == "flee" || s == "run away") { outCanonicalBotSubcmd = "flee"; return VoiceIntent::Flee; }
    if (s == "come" || s == "come here") { outCanonicalBotSubcmd = "come"; return VoiceIntent::ComeHere; }
    if (s == "status" || s == "report") { outCanonicalBotSubcmd = "status"; return VoiceIntent::StatusReport; }
    return VoiceIntent::Unknown;
}

} // namespace twow_voice

#endif // TWOW_VOICE_CONFIG_HPP
