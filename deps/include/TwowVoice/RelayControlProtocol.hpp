#pragma once

#ifndef TWOW_VOICE_RELAY_CONTROL_PROTOCOL_HPP
#define TWOW_VOICE_RELAY_CONTROL_PROTOCOL_HPP

// Shared Control-Plane Wire Constants between mod-twow-proximity-voice and twow-voice-relay (C++14-clean)
// Matches relay/src/RelayServer.h & RelayServer.cpp exact binary frame & HMAC domain separation.

#include <cstddef>
#include <cstdint>

namespace twow_voice {
namespace relay_ctrl {

static constexpr std::uint32_t kControlProtocolVersion = 1;
static constexpr std::size_t kControlMaxBodyBytes = 65536u;
static constexpr std::size_t kControlTagBytes = 32u;
static constexpr std::size_t kMinControlSecretBytes = 32u;
static constexpr std::size_t kMaxControlSecretBytes = 4096u;
static constexpr std::size_t kRoutingKeyBytes = 32u;
static constexpr const char* kControlHmacDomain = "TWOW_VOICE_CTRL_V1";

} // namespace relay_ctrl
} // namespace twow_voice

#endif // TWOW_VOICE_RELAY_CONTROL_PROTOCOL_HPP
