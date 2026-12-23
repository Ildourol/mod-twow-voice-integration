#pragma once
// Self-contained standalone TCP ticket + UDP media relay for mod-twow-voice-integration.
// Activated automatically ONLY when ServerAudioBus::HasTtsSender() is false (i.e. when
// mod-twow-proximity-voice is disabled or absent), making mod-twow-voice-integration work
// 100% standalone for Option 2 server-offloaded NPC/bot TTS & PTT STT.
// C++14-clean, zero core dependencies, zero GPL-3.0 code.

#include "TwowVoice/VoiceProtocol.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace twow_voice {

struct StandaloneOffloadConfig {
    bool enabled = true;
    std::string mediaBindHost = "0.0.0.0";
    std::uint16_t mediaBindPort = 9442;
    std::string advertiseHost = "127.0.0.1";
    std::string ticketBindHost = "127.0.0.1";
    std::uint16_t ticketBindPort = 9444;
    std::uint32_t ticketTtlMs = 15000;
    std::uint32_t claimTtlMs = 15000;
};

class StandaloneOffloadServer {
public:
    using ClientSttFn = std::function<void(std::uint64_t playerGuid,
                                           std::uint64_t seq,
                                           const std::uint8_t* opus,
                                           std::size_t opusLen,
                                           bool isEos)>;

    StandaloneOffloadServer();
    ~StandaloneOffloadServer();
    StandaloneOffloadServer(const StandaloneOffloadServer&) = delete;
    StandaloneOffloadServer& operator=(const StandaloneOffloadServer&) = delete;

    bool Start(const StandaloneOffloadConfig& config, std::string* outError = nullptr);
    void Stop();
    bool IsRunning() const;

    void SetClientSttCallback(ClientSttFn callback);

    // Ensures/rotates a player's standalone ticket and returns V1|TCAP metadata frame.
    bool IssuePlayerTicketCap(std::uint64_t playerGuid,
                              std::uint32_t accountId,
                              std::uint32_t realmId,
                              std::string& outTcapFrame);
    bool NeedsTicketRefresh(std::uint64_t playerGuid) const;
    void RevokePlayer(std::uint64_t playerGuid);

    bool SendServerTtsOpus(std::uint64_t playerGuid,
                           std::uint16_t flags,
                           const std::uint8_t* opus,
                           std::size_t opusLen);

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace twow_voice
