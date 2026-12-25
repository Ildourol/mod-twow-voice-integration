#pragma once

#ifndef TWOW_VOICE_SERVER_AUDIO_BUS_HPP
#define TWOW_VOICE_SERVER_AUDIO_BUS_HPP

// Process-local audio offload bus decoupling mod-twow-proximity-voice,
// mod-twow-voice-integration, and mod-twow-azeroth-voices (C++14-clean, zero core edits,
// zero cross-module link).
//
// Ownership contract (Gate A R3):
//   * Each transport owner claims the single TTS/media endpoint slot atomically via
//     TryClaimTtsSender(owner, priority, state, fn) and receives an opaque non-zero token.
//   * SetTransportState(token, ...) and ReleaseTtsSender(token) validate token equality so
//     a disabled/reloading module can never clobber another owner's active transport.
//   * Legacy RegisterTtsSender / ClearTtsSender / HasTtsSender remain for compatibility.
//
// Gate D additions:
//   * Per-player VoiceMode snapshots (shared with mod-twow-proximity-voice for P2P/STT gating).
//   * AzerothVoices Patch S1 bridge callbacks:
//       - Transcript sink (integration -> AV HandleVoiceTranscript)
//       - Per-listener reply sink (AV Deliver -> integration sound-only transaction)

#include "VoiceModePolicy.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>

namespace twow_voice {

enum class TransportOwner : std::uint8_t {
    None                  = 0,
    ProximityEmbedded     = 1,
    ProximityExternal     = 2,
    IntegrationStandalone = 3
};

enum class TransportState : std::uint8_t {
    Disabled = 0,
    Starting = 1,
    Ready    = 2,
    Degraded = 3,
    Stopping = 4
};

struct PlayerVoiceModeSnapshot {
    VoiceMode requested = kDefaultVoiceMode;
    VoiceMode effective = kDefaultVoiceMode;
    bool p2pTxAllowed = true;
    bool sttTxAllowed = false;
    bool directTranscriptToAv = false;
    bool chatTypingStt = false;
    bool hideBotChat = true;
    bool hideBotChatEffective = false;
    std::uint8_t activeScope = 0; // SpeechScope cast
    std::uint32_t revision = 0;
};

struct VoiceTranscriptEvent {
    std::uint64_t speakerPlayerGuid = 0;
    std::uint8_t scope = 0; // SpeechScope cast (Say=0, Party=2, etc.)
    std::uint8_t flags = 0; // V1|STT flags (0x08 = tainted)
    bool voiceProximity = false; // True only when hidden spoken-only proximity voice applies
    float hearingRadiusYards = 40.0f;
    std::string lang = "en";
    std::string text;
};

struct VoiceReplyRecipientEvent {
    std::string msgId;
    std::uint64_t speakerGuid = 0;
    std::uint64_t intendedRecipientGuid = 0;
    std::uint8_t scope = 0; // SpeechScope cast
    std::uint8_t raceId = 0;
    std::uint8_t gender = 0;
    bool hasRaceGender = false; // Explicit so male NPC (raceId=0, gender=0) never randomizes gender
    std::uint32_t creatureEntry = 0;
    bool isNpc = false;
    bool isBot = false;
    bool voiceTranscript = false;
    float hearingRadiusYards = 0.0f;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    std::uint32_t mapId = 0;
    std::uint32_t instanceId = 0;
    std::string speakerKey;
    std::string speakerName;
    std::string lang = "en";
    std::string text;
};

class ServerAudioBus {
public:
    static constexpr std::uint32_t kPriorityProximityEmbedded     = 100u;
    static constexpr std::uint32_t kPriorityIntegrationStandalone = 50u;
    static constexpr std::uint32_t kPriorityProximityExternal     = 25u;

    using SendServerTtsOpusFn = std::function<bool(std::uint64_t listenerPlayerGuid,
                                                   std::uint16_t flags,
                                                   const std::uint8_t* opus,
                                                   std::size_t opusLen)>;

    using OnClientSttOpusFn = std::function<void(std::uint64_t speakerPlayerGuid,
                                                 std::uint64_t seq,
                                                 const std::uint8_t* opus,
                                                 std::size_t opusLen,
                                                 bool isEndOfUtterance)>;

    using OnAvTranscriptFn = std::function<void(const VoiceTranscriptEvent& evt)>;
    // Returns true ONLY when integration accepted responsibility for sound-only delivery
    // (including bounded fail-open fallback to visible chat on timeout/failure).
    using OnAvReplyRecipientFn = std::function<bool(const VoiceReplyRecipientEvent& evt)>;

    static ServerAudioBus& Instance() {
        static ServerAudioBus instance;
        return instance;
    }

    // ---- Transport owner token API ----
    std::uint64_t TryClaimTtsSender(TransportOwner owner,
                                    std::uint32_t priority,
                                    TransportState initialState,
                                    SendServerTtsOpusFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const bool slotFree = (m_owner == TransportOwner::None) ||
                              (m_state == TransportState::Disabled) ||
                              (!m_sendTts);
        if (!slotFree && priority <= m_ownerPriority) {
            return 0;
        }
        std::uint64_t nextToken = m_nextToken + 1;
        if (nextToken == 0) nextToken = 1;
        m_nextToken = nextToken;
        m_ownerToken = nextToken;
        m_owner = owner;
        m_ownerPriority = priority;
        m_state = initialState;
        m_sendTts = fn;
        return nextToken;
    }

    bool SetTransportState(std::uint64_t token, TransportState state) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (token == 0 || token != m_ownerToken) {
            return false;
        }
        m_state = state;
        return true;
    }

    bool UpdateTtsSenderCallback(std::uint64_t token, SendServerTtsOpusFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (token == 0 || token != m_ownerToken) {
            return false;
        }
        m_sendTts = fn;
        return true;
    }

    bool ReleaseTtsSender(std::uint64_t token) {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (token == 0 || token != m_ownerToken) {
            return false;
        }
        m_ownerToken = 0;
        m_owner = TransportOwner::None;
        m_ownerPriority = 0;
        m_state = TransportState::Disabled;
        m_sendTts = SendServerTtsOpusFn();
        return true;
    }

    TransportOwner CurrentOwner() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_owner;
    }

    TransportState CurrentState() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_state;
    }

    bool IsTtsReady() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<bool>(m_sendTts) && m_state == TransportState::Ready;
    }

    // Legacy compatibility wrappers.
    void RegisterTtsSender(SendServerTtsOpusFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        std::uint64_t nextToken = m_nextToken + 1;
        if (nextToken == 0) nextToken = 1;
        m_nextToken = nextToken;
        m_ownerToken = nextToken;
        m_owner = fn ? TransportOwner::ProximityEmbedded : TransportOwner::None;
        m_ownerPriority = fn ? kPriorityProximityEmbedded : 0u;
        m_state = fn ? TransportState::Ready : TransportState::Disabled;
        m_sendTts = fn;
    }

    void ClearTtsSender() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_ownerToken = 0;
        m_owner = TransportOwner::None;
        m_ownerPriority = 0;
        m_state = TransportState::Disabled;
        m_sendTts = SendServerTtsOpusFn();
    }

    bool HasTtsSender() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<bool>(m_sendTts) &&
               m_state != TransportState::Disabled &&
               m_state != TransportState::Stopping;
    }

    bool SendServerTtsOpus(std::uint64_t listenerPlayerGuid,
                           std::uint16_t flags,
                           const std::uint8_t* opus,
                           std::size_t opusLen) {
        SendServerTtsOpusFn fn;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_state != TransportState::Ready) {
                return false;
            }
            fn = m_sendTts;
        }
        if (!fn || listenerPlayerGuid == 0 || opus == nullptr || opusLen == 0) {
            return false;
        }
        return fn(listenerPlayerGuid, flags, opus, opusLen);
    }

    void RegisterSttReceiver(OnClientSttOpusFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onStt = fn;
    }

    void ClearSttReceiver() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onStt = OnClientSttOpusFn();
    }

    void NotifyClientSttOpus(std::uint64_t speakerPlayerGuid,
                             std::uint64_t seq,
                             const std::uint8_t* opus,
                             std::size_t opusLen,
                             bool isEndOfUtterance) {
        OnClientSttOpusFn fn;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            fn = m_onStt;
        }
        if (!fn || speakerPlayerGuid == 0) {
            return;
        }
        fn(speakerPlayerGuid, seq, opus, opusLen, isEndOfUtterance);
    }

    // ---- Per-player VoiceMode registry (Gate D) ----
    void SetPlayerVoiceMode(std::uint64_t playerGuid, const PlayerVoiceModeSnapshot& snap) {
        if (playerGuid == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_playerModes[playerGuid] = snap;
    }

    bool GetPlayerVoiceMode(std::uint64_t playerGuid, PlayerVoiceModeSnapshot& outSnap) const {
        if (playerGuid == 0) return false;
        std::lock_guard<std::mutex> lock(m_mutex);
        std::unordered_map<std::uint64_t, PlayerVoiceModeSnapshot>::const_iterator it =
            m_playerModes.find(playerGuid);
        if (it == m_playerModes.end()) {
            return false;
        }
        outSnap = it->second;
        return true;
    }

    void ClearPlayerVoiceMode(std::uint64_t playerGuid) {
        if (playerGuid == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_playerModes.erase(playerGuid);
    }

    // ---- Per-player real proximity opt-in state (published by mod-twow-proximity-voice) ----
    void SetPlayerProximityOptIn(std::uint64_t playerGuid, bool optedIn) {
        if (playerGuid == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_playerProximityOptIn[playerGuid] = optedIn;
    }

    bool GetPlayerProximityOptIn(std::uint64_t playerGuid, bool defaultValue = false) const {
        if (playerGuid == 0) return defaultValue;
        std::lock_guard<std::mutex> lock(m_mutex);
        std::unordered_map<std::uint64_t, bool>::const_iterator it =
            m_playerProximityOptIn.find(playerGuid);
        if (it == m_playerProximityOptIn.end()) {
            return defaultValue;
        }
        return it->second;
    }

    void ClearPlayerProximityOptIn(std::uint64_t playerGuid) {
        if (playerGuid == 0) return;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_playerProximityOptIn.erase(playerGuid);
    }

    // ---- AzerothVoices Patch S1 bridge callbacks (Gate D) ----
    void RegisterAvTranscriptSink(OnAvTranscriptFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onAvTranscript = fn;
    }

    void ClearAvTranscriptSink() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onAvTranscript = OnAvTranscriptFn();
    }

    bool HasAvTranscriptSink() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return static_cast<bool>(m_onAvTranscript);
    }

    void NotifyAvTranscript(const VoiceTranscriptEvent& evt) {
        OnAvTranscriptFn fn;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            fn = m_onAvTranscript;
        }
        if (!fn || evt.speakerPlayerGuid == 0 || evt.text.empty()) {
            return;
        }
        try {
            fn(evt);
        } catch (...) {
        }
    }

    void RegisterAvReplyListenerSink(OnAvReplyRecipientFn fn) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onAvReply = fn;
    }

    void ClearAvReplyListenerSink() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_onAvReply = OnAvReplyRecipientFn();
    }

    bool DeliverAvReplyToListener(const VoiceReplyRecipientEvent& evt) {
        OnAvReplyRecipientFn fn;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            fn = m_onAvReply;
        }
        if (!fn || evt.intendedRecipientGuid == 0 || evt.text.empty()) {
            return false;
        }
        return fn(evt);
    }

private:
    ServerAudioBus() = default;
    ~ServerAudioBus() = default;
    ServerAudioBus(const ServerAudioBus&) = delete;
    ServerAudioBus& operator=(const ServerAudioBus&) = delete;

    mutable std::mutex m_mutex;
    std::uint64_t m_nextToken = 0;
    std::uint64_t m_ownerToken = 0;
    TransportOwner m_owner = TransportOwner::None;
    std::uint32_t m_ownerPriority = 0;
    TransportState m_state = TransportState::Disabled;
    SendServerTtsOpusFn m_sendTts;
    OnClientSttOpusFn m_onStt;
    std::unordered_map<std::uint64_t, PlayerVoiceModeSnapshot> m_playerModes;
    std::unordered_map<std::uint64_t, bool> m_playerProximityOptIn;
    OnAvTranscriptFn m_onAvTranscript;
    OnAvReplyRecipientFn m_onAvReply;
};

} // namespace twow_voice

#endif // TWOW_VOICE_SERVER_AUDIO_BUS_HPP
