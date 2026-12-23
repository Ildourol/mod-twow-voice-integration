#pragma once
// Explicit TortoiseBots Voice Command Mode Router (C++14-clean, core-independent).
//
// Phase 02 Worker 02 - mod-twow-voice-integration.
// Security contract (Wave B-02 ADR-006 / invariants I1-I7):
//   * Explicit command mode only. Ambient conversation/LLM output never reaches this router.
//   * Closed VoiceIntent allowlist parsed via twow_voice::ParseExplicitVoiceIntent().
//   * Canonical ".bot <subcommand>" argv is constructed ONLY from fixed literals plus a
//     server-resolved bot name token; the STT transcript is never interpolated.
//   * Zero GM/admin, SQL, shell, filesystem, economy, inventory or generic mature-action intents.
//   * Freshness (short TTL), session epoch and nonce replay rejection.
//   * The module never calls PlayerbotAI::HandleCommand, ChatHandler::ParseCommands on raw text,
//     or any database/process API from this translation unit.
//
// This header intentionally has no core (Player/WorldSession/ChatHandler) dependencies so it can
// be unit tested standalone. The core adapter lives in VoiceIntegrationModule.cpp.

#include "TwowVoice/VoiceConfig.hpp"
#include "TwowVoice/VoiceProtocol.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace twow_voice {

// Positive voice-command allowlist. Every other VoiceIntent value (Unknown, HealTarget, future
// values, or any arbitrary .bot subcommand) is denied by construction.
inline bool IsVoiceIntentAllowed(VoiceIntent intent) noexcept {
    switch (intent) {
        case VoiceIntent::Follow:
        case VoiceIntent::Stay:
        case VoiceIntent::AttackTarget:
        case VoiceIntent::StopAttack:
        case VoiceIntent::Flee:
        case VoiceIntent::ComeHere:
        case VoiceIntent::StatusReport:
            return true;
        default:
            return false;
    }
}

// Combat-state policy: when commands in combat are not explicitly allowed, only the two
// combat-safe disengage intents are accepted while the requester or target bot is in combat.
// Follow/Stay/Come/Status/Attack are refused with not_in_combat_policy.
inline bool IsCombatAllowedVoiceIntent(VoiceIntent intent) noexcept {
    return intent == VoiceIntent::StopAttack || intent == VoiceIntent::Flee;
}

// Sensitive intents require a short-lived server-side confirmation prompt before dispatch
// (AttackTarget -> V1|CMD_ACK|<promptId>|pending|attack|confirm_required).
inline bool IsConfirmationRequiredVoiceIntent(VoiceIntent intent) noexcept {
    return intent == VoiceIntent::AttackTarget;
}

inline const char* VoiceIntentName(VoiceIntent intent) noexcept {
    switch (intent) {
        case VoiceIntent::Follow: return "follow";
        case VoiceIntent::Stay: return "stay";
        case VoiceIntent::AttackTarget: return "attack";
        case VoiceIntent::StopAttack: return "stop";
        case VoiceIntent::HealTarget: return "heal";
        case VoiceIntent::Flee: return "flee";
        case VoiceIntent::ComeHere: return "come";
        case VoiceIntent::StatusReport: return "status";
        default: return "unknown";
    }
}

// Server-resolved bot name token. WoW character names are ASCII letters; we also tolerate digits
// and '_' / '-' for synthetic/test bots, but never whitespace, quotes, dots, bangs or command meta.
inline bool IsSafeResolvedBotName(const std::string& name) noexcept {
    if (name.empty() || name.size() > 24) return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        if (!ok) return false;
    }
    return true;
}

// Fixed-literal canonical `.bot` subcommand arguments (without the leading ".bot ").
// Note: TortoiseBots-extended has top-level `follow`, `stay`, `attack`, `status` handlers and
// exposes `stop`, `flee`, `come` through the audited `.bot action <subcmd>` handler. That handler
// parses a fixed intent (no trailing bot name) and resolves its own owned/dynamic scope; we keep
// the exact `"action <subcmd>"` form validated below and require explicit server-side ownership
// before dispatch. HealTarget has no audited canonical handler and remains denied.
inline std::string CanonicalBotSubcommandForIntent(VoiceIntent intent, const std::string& botName) {
    switch (intent) {
        case VoiceIntent::Follow: return "follow " + botName;
        case VoiceIntent::Stay: return "stay " + botName;
        case VoiceIntent::AttackTarget: return "attack " + botName;
        case VoiceIntent::StopAttack: return "action stop";
        case VoiceIntent::Flee: return "action flee";
        case VoiceIntent::ComeHere: return "action come";
        case VoiceIntent::StatusReport: return "status " + botName;
        default: return std::string();
    }
}

// Conservative final check on canonical argv before it is handed to the world-thread seam.
inline bool IsSafeCanonicalBotArgs(const std::string& args) {
    if (args.empty() || args.size() > 64) return false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(args[i]);
        if (ch < 0x20 || ch == 0x7F) return false;
        if (ch == '.' || ch == '!' || ch == ';' || ch == '|' || ch == '&' || ch == '$' ||
            ch == '`' || ch == '\'' || ch == '"' || ch == '\\' || ch == ':' || ch == '/') {
            return false;
        }
    }
    // Fixed target-scoped verbs: require exactly "<verb> " followed by a safe server-resolved
    // bot name token (no trailing tokens/arguments).
    static const char* const kNameVerbs[] = {
        "follow ", "stay ", "attack ", "status "
    };
    for (std::size_t i = 0; i < sizeof(kNameVerbs) / sizeof(kNameVerbs[0]); ++i) {
        const std::string verb(kNameVerbs[i]);
        if (args.size() > verb.size() && args.compare(0, verb.size(), verb) == 0) {
            return IsSafeResolvedBotName(args.substr(verb.size()));
        }
    }
    // Fixed targetless action verbs: exact match only (no suffix/trailing arguments).
    return args == "action stop" || args == "action flee" || args == "action come";
}

// Snapshot of server-resolved facts for one explicit voice-command request.
// Every field is derived from live server state at world-thread execution time; none comes from
// the client transcript except normalizedTranscript passed to EvaluateTranscript().
struct VoiceCommandContext {
    std::uint64_t requesterGuid = 0;
    std::uint64_t botGuid = 0;
    std::uint64_t attackTargetGuid = 0;
    std::uint64_t requestNonce = 0;
    std::uint64_t issuedAtMs = 0;
    std::uint64_t sessionEpoch = 0;
    std::uint64_t currentEpoch = 0;

    bool requesterIsRealPlayer = false; // authenticated non-headless network session
    bool requesterInWorld = false;
    bool requesterAlive = false;
    bool requesterExplicitMode = false; // explicit PTT command mode / .vcmd intake only
    bool requesterIsAdmin = false;      // security > SEC_PLAYER => denied (no GM voice plane)
    bool requesterInCombat = false;     // live Player::IsInCombat() at world-thread resolution
    bool requesterBeingTeleported = false; // live Player::IsBeingTeleported()

    // Ownership/state results (core seam uses CanControlBot/IsLiveHeadlessBot semantics; the
    // core adapter fills these conservatively and TortoiseBots handlers re-check ownership).
    bool requesterOwnsBot = false;
    bool botIsLiveHeadless = false;
    bool botInWorld = false;
    bool botAlive = false;
    bool botInCombat = false;           // live bot Player::IsInCombat()
    bool attackTargetValid = false; // selected live hostile non-bot target, validated by server

    std::string botName; // server-resolved Player::GetName() token, never transcript text
};

struct VoiceCommandDecision {
    bool accepted = false;
    VoiceError error = VoiceError::CommandNotAllowlisted;
    VoiceIntent intent = VoiceIntent::Unknown;
    std::string canonicalArgs; // e.g. "follow Arthas"; never includes ".bot " prefix
    std::string reason;        // short non-sensitive diagnostic code
};

struct QueuedVoiceCommand {
    std::uint64_t requesterGuid = 0;
    std::uint64_t issuedAtMs = 0;
    std::uint64_t sessionEpoch = 0;
    std::uint64_t nonce = 0;
    std::string transcript;
};

inline bool IsSafeVoicePromptId(const std::string& id) {
    if (id.empty() || id.size() > 32) return false;
    for (std::size_t i = 0; i < id.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(id[i]);
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                        (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        if (!ok) return false;
    }
    return true;
}

enum class VoiceConfirmOutcome {
    Accepted = 0,
    Declined = 1,
    Expired = 2,
    NoPending = 3
};

struct VoiceConfirmResult {
    VoiceConfirmOutcome outcome = VoiceConfirmOutcome::NoPending;
    VoiceIntent intent = VoiceIntent::Unknown;
    std::string canonicalArgs;
    std::string detail;
};

class VoiceCommandRouter {
public:
    // Integral constants live in an enum so header-only use in C++14 never needs out-of-line
    // static constexpr definitions.
    enum : std::uint64_t {
        kMaxCommandAgeMsDefault = 3000,
        kMaxFutureSkewMs = 1000,
        kNonceTtlMs = 5000,
        kDefaultCommandCooldownMs = 1000,
        kConfirmationTtlMs = 15000
    };
    enum : std::size_t {
        kMaxNonceEntries = 256,
        kMaxPendingTotal = 128,
        kMaxTranscriptBytes = 128,
        kMaxPendingPerRequester = 8,
        kMaxCanonicalArgsBytes = 64,
        kMaxPendingConfirmations = 64,
        kMaxPendingConfirmationsPerRequester = 4,
        kMaxCooldownTrackedRequesters = 4096
    };

    explicit VoiceCommandRouter(std::uint64_t maxCommandAgeMs = kMaxCommandAgeMsDefault,
                                bool allowCommandsInCombat = false,
                                std::uint64_t commandCooldownMs = kDefaultCommandCooldownMs)
        : m_maxCommandAgeMs(maxCommandAgeMs ? maxCommandAgeMs : kMaxCommandAgeMsDefault),
          m_allowCommandsInCombat(allowCommandsInCombat),
          m_commandCooldownMs(commandCooldownMs) {}

    void SetAllowCommandsInCombat(bool allow) {
        m_allowCommandsInCombat.store(allow);
    }

    bool AllowCommandsInCombat() const {
        return m_allowCommandsInCombat.load();
    }

    void SetCommandCooldownMs(std::uint64_t cooldownMs) {
        m_commandCooldownMs.store(cooldownMs);
    }

    std::uint64_t CommandCooldownMs() const {
        return m_commandCooldownMs.load();
    }

    // Short aliases matching the CooldownMs config vocabulary.
    void SetCooldownMs(std::uint64_t cooldownMs) {
        m_commandCooldownMs.store(cooldownMs);
    }

    std::uint64_t CooldownMs() const {
        return m_commandCooldownMs.load();
    }

    // Full explicit-intake path: validates requester/mode/freshness, parses the closed grammar
    // via ParseExplicitVoiceIntent(), then applies the positive allowlist and target checks.
    VoiceCommandDecision EvaluateTranscript(const std::string& transcript,
                                            const VoiceCommandContext& ctx,
                                            std::uint64_t nowMs) {
        VoiceCommandDecision decision;
        if (!ValidateRequester(ctx, decision)) return decision;
        if (!CheckFreshnessAndReplay(ctx, nowMs, decision)) return decision;

        if (transcript.empty()) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "empty_transcript";
            return decision;
        }
        if (transcript.size() > kMaxTranscriptBytes) {
            decision.error = VoiceError::PayloadTooLarge;
            decision.reason = "transcript_too_long";
            return decision;
        }
        for (std::size_t i = 0; i < transcript.size(); ++i) {
            const unsigned char ch = static_cast<unsigned char>(transcript[i]);
            if (ch < 0x20 || ch == 0x7F) {
                decision.error = VoiceError::MalformedFrame;
                decision.reason = "control_char";
                return decision;
            }
        }

        std::string parsedSubcommand;
        const VoiceIntent intent = ParseExplicitVoiceIntent(transcript, parsedSubcommand);
        decision.intent = intent;
        if (intent == VoiceIntent::Unknown || parsedSubcommand.empty()) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "unknown_intent";
            return decision;
        }
        return EvaluateIntent(intent, ctx, nowMs);
    }

    // Enum path for a future authenticated control-plane request that carries no free-form text.
    // Still applies every allowlist/freshness/ownership/target check.
    VoiceCommandDecision EvaluateIntent(VoiceIntent intent,
                                        const VoiceCommandContext& ctx,
                                        std::uint64_t nowMs) {
        VoiceCommandDecision decision;
        decision.intent = intent;
        if (!ValidateRequester(ctx, decision)) return decision;
        if (!CheckFreshnessAndReplay(ctx, nowMs, decision)) return decision;

        if (!ctx.requesterExplicitMode) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "command_mode_required";
            return decision;
        }
        if (!IsVoiceIntentAllowed(intent)) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "intent_not_allowlisted";
            return decision;
        }

        // Explicit combat-state policy: default denies everything except StopAttack/Flee while
        // either the requester or the target bot is in combat.
        if (!m_allowCommandsInCombat.load() && (ctx.requesterInCombat || ctx.botInCombat)) {
            if (!IsCombatAllowedVoiceIntent(intent)) {
                decision.error = VoiceError::DisallowedByServerPolicy;
                decision.reason = "not_in_combat_policy";
                return decision;
            }
        }

        // Target ownership/readiness (server-resolved selection). TortoiseBots handlers perform
        // the final CanControlBot / IsLiveHeadlessBot check when the canonical .bot command runs.
        if (!ctx.botIsLiveHeadless || !ctx.requesterOwnsBot || ctx.botGuid == 0) {
            decision.error = VoiceError::BotOwnershipDenied;
            decision.reason = "bot_ownership_denied";
            return decision;
        }
        if (!ctx.botInWorld || !ctx.botAlive) {
            decision.error = VoiceError::TargetInvalidOrDead;
            decision.reason = "bot_dead_or_out_of_world";
            return decision;
        }
        if (intent == VoiceIntent::AttackTarget) {
            if (!ctx.attackTargetValid || ctx.attackTargetGuid == 0 ||
                ctx.attackTargetGuid == ctx.botGuid) {
                decision.error = VoiceError::TargetInvalidOrDead;
                decision.reason = "attack_target_invalid_or_dead";
                return decision;
            }
        }

        const bool needsName = intent == VoiceIntent::Follow || intent == VoiceIntent::Stay ||
                               intent == VoiceIntent::AttackTarget || intent == VoiceIntent::StatusReport;
        if (needsName && !IsSafeResolvedBotName(ctx.botName)) {
            decision.error = VoiceError::MalformedFrame;
            decision.reason = "bot_name_invalid";
            return decision;
        }

        const std::string args = CanonicalBotSubcommandForIntent(intent, ctx.botName);
        if (args.empty() || !IsSafeCanonicalBotArgs(args)) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "canonical_args_rejected";
            return decision;
        }

        RememberNonce(ctx, nowMs);
        decision.accepted = true;
        decision.error = VoiceError::Ok;
        decision.canonicalArgs = args;
        decision.reason = "accepted";
        return decision;
    }

    // One-shot pending confirmation store (15 s TTL). AttackTarget issuance calls
    // CreatePendingConfirmation on the world thread; CMD_CONFIRM resolves via
    // ResolvePendingConfirmation with matching requester/epoch and fails closed when expired.
    bool CreatePendingConfirmation(const VoiceCommandContext& ctx,
                                   VoiceIntent intent,
                                   const std::string& canonicalArgs,
                                   std::uint64_t nowMs,
                                   std::string& outPromptId) {
        outPromptId.clear();
        if (ctx.requesterGuid == 0 || !IsConfirmationRequiredVoiceIntent(intent)) return false;
        if (canonicalArgs.empty() || !IsSafeCanonicalBotArgs(canonicalArgs)) return false;
        std::lock_guard<std::mutex> lock(m_confirmMutex);
        PruneExpiredConfirmationsLocked(nowMs, nullptr);

        std::size_t total = m_pendingConfirmations.size();
        if (total >= kMaxPendingConfirmations) {
            // Evict the oldest pending prompt to keep the store bounded.
            std::unordered_map<std::string, PendingConfirmation>::iterator oldest =
                m_pendingConfirmations.end();
            for (std::unordered_map<std::string, PendingConfirmation>::iterator it =
                     m_pendingConfirmations.begin();
                 it != m_pendingConfirmations.end(); ++it) {
                if (oldest == m_pendingConfirmations.end() ||
                    it->second.issuedAtMs < oldest->second.issuedAtMs) {
                    oldest = it;
                }
            }
            if (oldest != m_pendingConfirmations.end()) m_pendingConfirmations.erase(oldest);
        }

        std::size_t perRequester = 0;
        for (std::unordered_map<std::string, PendingConfirmation>::const_iterator it =
                 m_pendingConfirmations.begin();
             it != m_pendingConfirmations.end(); ++it) {
            if (it->second.requesterGuid == ctx.requesterGuid) ++perRequester;
        }
        if (perRequester >= kMaxPendingConfirmationsPerRequester) {
            std::unordered_map<std::string, PendingConfirmation>::iterator oldest =
                m_pendingConfirmations.end();
            for (std::unordered_map<std::string, PendingConfirmation>::iterator it =
                     m_pendingConfirmations.begin();
                 it != m_pendingConfirmations.end(); ++it) {
                if (it->second.requesterGuid == ctx.requesterGuid &&
                    (oldest == m_pendingConfirmations.end() ||
                     it->second.issuedAtMs < oldest->second.issuedAtMs)) {
                    oldest = it;
                }
            }
            if (oldest != m_pendingConfirmations.end()) m_pendingConfirmations.erase(oldest);
        }

        const std::uint64_t seq = ++m_promptSeq;
        std::string promptId = "vp" + std::to_string(seq);
        if (promptId.size() > 32) promptId = promptId.substr(promptId.size() - 32);
        if (!IsSafeVoicePromptId(promptId)) return false;
        PendingConfirmation entry;
        entry.promptId = promptId;
        entry.requesterGuid = ctx.requesterGuid;
        entry.sessionEpoch = ctx.currentEpoch;
        entry.issuedAtMs = nowMs;
        entry.expiresAtMs = nowMs + kConfirmationTtlMs;
        entry.intent = intent;
        entry.canonicalArgs = canonicalArgs;
        m_pendingConfirmations[promptId] = entry;
        outPromptId = promptId;
        return true;
    }

    VoiceConfirmResult ResolvePendingConfirmation(const std::string& promptId,
                                                  std::uint64_t requesterGuid,
                                                  std::uint64_t currentEpoch,
                                                  const std::string& verdict,
                                                  std::uint64_t nowMs) {
        VoiceConfirmResult result;
        result.outcome = VoiceConfirmOutcome::NoPending;
        if (!IsSafeVoicePromptId(promptId) || requesterGuid == 0 ||
            (verdict != "accept" && verdict != "decline")) {
            result.detail = "invalid_confirmation";
            return result;
        }
        std::lock_guard<std::mutex> lock(m_confirmMutex);
        PruneExpiredConfirmationsLocked(nowMs, &promptId);
        std::unordered_map<std::string, PendingConfirmation>::iterator it =
            m_pendingConfirmations.find(promptId);
        if (it == m_pendingConfirmations.end()) {
            result.detail = "no_pending_confirmation";
            return result;
        }
        const PendingConfirmation entry = it->second;
        if (entry.requesterGuid != requesterGuid || entry.sessionEpoch == 0 ||
            entry.sessionEpoch != currentEpoch) {
            result.detail = "no_pending_confirmation";
            return result;
        }
        if (nowMs < entry.issuedAtMs || nowMs >= entry.expiresAtMs) {
            m_pendingConfirmations.erase(it);
            result.outcome = VoiceConfirmOutcome::Expired;
            result.intent = entry.intent;
            result.detail = "confirmation_expired";
            return result;
        }
        // Prompts are one-shot: erase before returning either verdict (no replay).
        m_pendingConfirmations.erase(it);
        result.intent = entry.intent;
        if (verdict == "decline") {
            result.outcome = VoiceConfirmOutcome::Declined;
            result.detail = "confirmation_declined";
            return result;
        }
        result.outcome = VoiceConfirmOutcome::Accepted;
        result.canonicalArgs = entry.canonicalArgs;
        result.detail = "confirmed";
        return result;
    }

    std::size_t PendingConfirmationCount() const {
        std::lock_guard<std::mutex> lock(m_confirmMutex);
        return m_pendingConfirmations.size();
    }

    // Bounded GUID/nonce command intake queue (used by the .vcmd fallback). Any thread may
    // enqueue; the world thread drains entries and evaluates them with fresh live context.
    bool EnqueueCommand(const QueuedVoiceCommand& command,
                        std::uint64_t nowMs,
                        std::string* outReason = nullptr) {
        if (command.requesterGuid == 0 || command.transcript.empty() ||
            command.transcript.size() > kMaxTranscriptBytes) {
            if (outReason) *outReason = "invalid_command";
            return false;
        }
        if (nowMs > command.issuedAtMs && (nowMs - command.issuedAtMs) > m_maxCommandAgeMs) {
            if (outReason) *outReason = "stale_command";
            return false;
        }
        std::lock_guard<std::mutex> lock(m_queueMutex);
        const std::uint64_t cooldownMs = m_commandCooldownMs.load();
        if (cooldownMs > 0) {
            std::unordered_map<std::uint64_t, std::uint64_t>::const_iterator last =
                m_lastEnqueueMs.find(command.requesterGuid);
            if (last != m_lastEnqueueMs.end()) {
                if (nowMs < last->second || (nowMs - last->second) < cooldownMs) {
                    if (outReason) *outReason = "cooldown";
                    return false;
                }
            }
        }
        if (m_queue.size() >= kMaxPendingTotal) {
            if (outReason) *outReason = "queue_full";
            return false;
        }
        std::size_t& perRequester = m_pendingPerRequester[command.requesterGuid];
        if (perRequester >= kMaxPendingPerRequester) {
            if (outReason) *outReason = "requester_queue_full";
            return false;
        }
        if (cooldownMs > 0) {
            if (m_lastEnqueueMs.size() >= kMaxCooldownTrackedRequesters &&
                m_lastEnqueueMs.find(command.requesterGuid) == m_lastEnqueueMs.end()) {
                m_lastEnqueueMs.erase(m_lastEnqueueMs.begin());
            }
            m_lastEnqueueMs[command.requesterGuid] = nowMs;
        }
        ++perRequester;
        m_queue.push_back(command);
        if (outReason) *outReason = "queued";
        return true;
    }

    // World thread. Swaps the queue under lock, then invokes the callback with no lock held so
    // the callback may re-enter EnqueueCommand or evaluate another command safely.
    std::size_t DrainQueued(const std::function<void(const QueuedVoiceCommand&)>& callback) {
        std::deque<QueuedVoiceCommand> batch;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            batch.swap(m_queue);
            m_pendingPerRequester.clear();
        }
        std::size_t count = 0;
        for (std::deque<QueuedVoiceCommand>::const_iterator it = batch.begin(); it != batch.end(); ++it) {
            callback(*it);
            ++count;
        }
        return count;
    }

    void CancelRequester(std::uint64_t requesterGuid) {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            std::deque<QueuedVoiceCommand> kept;
            for (std::deque<QueuedVoiceCommand>::const_iterator it = m_queue.begin(); it != m_queue.end(); ++it) {
                if (it->requesterGuid != requesterGuid) kept.push_back(*it);
            }
            m_queue.swap(kept);
            m_pendingPerRequester.erase(requesterGuid);
            m_lastEnqueueMs.erase(requesterGuid);
        }
        {
            std::lock_guard<std::mutex> confirmLock(m_confirmMutex);
            for (std::unordered_map<std::string, PendingConfirmation>::iterator it =
                     m_pendingConfirmations.begin();
                 it != m_pendingConfirmations.end();) {
                if (it->second.requesterGuid == requesterGuid) {
                    m_pendingConfirmations.erase(it++);
                } else {
                    ++it;
                }
            }
        }
    }

    std::size_t PendingCount() const {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        return m_queue.size();
    }

    void Clear() {
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            m_queue.clear();
            m_pendingPerRequester.clear();
            m_lastEnqueueMs.clear();
        }
        {
            std::lock_guard<std::mutex> lock(m_nonceMutex);
            m_nonces.clear();
            m_nonceOrder.clear();
        }
        {
            std::lock_guard<std::mutex> lock(m_confirmMutex);
            m_pendingConfirmations.clear();
        }
    }

    static std::string FullBotCommandLine(const std::string& canonicalArgs) {
        return ".bot " + canonicalArgs;
    }

private:
    struct NonceEntry {
        std::uint64_t requesterGuid = 0;
        std::uint64_t nonce = 0;
        std::uint64_t expiresMs = 0;
        std::list<std::uint64_t>::iterator orderIt;
    };

    struct PendingConfirmation {
        std::string promptId;
        std::uint64_t requesterGuid = 0;
        std::uint64_t sessionEpoch = 0;
        std::uint64_t issuedAtMs = 0;
        std::uint64_t expiresAtMs = 0;
        VoiceIntent intent = VoiceIntent::Unknown;
        std::string canonicalArgs;
    };

    void PruneExpiredConfirmationsLocked(std::uint64_t nowMs, const std::string* keepPromptId) {
        for (std::unordered_map<std::string, PendingConfirmation>::iterator it =
                 m_pendingConfirmations.begin();
             it != m_pendingConfirmations.end();) {
            if (it->second.expiresAtMs <= nowMs &&
                (keepPromptId == nullptr || it->first != *keepPromptId)) {
                m_pendingConfirmations.erase(it++);
            } else {
                ++it;
            }
        }
    }

    static std::uint64_t NonceKey(std::uint64_t requesterGuid, std::uint64_t nonce) noexcept {
        // Splitmix64-style mix; collisions only cause a conservative false replay rejection.
        std::uint64_t x = requesterGuid ^ (nonce + 0x9E3779B97F4A7C15ULL + (requesterGuid << 6) + (requesterGuid >> 2));
        x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
        x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
        return x ^ (x >> 31);
    }

    bool ValidateRequester(const VoiceCommandContext& ctx, VoiceCommandDecision& decision) const {
        if (ctx.requesterGuid == 0 || !ctx.requesterIsRealPlayer || !ctx.requesterInWorld) {
            decision.error = VoiceError::UnauthorizedSession;
            decision.reason = "requester_session_invalid";
            return false;
        }
        if (ctx.requesterIsAdmin) {
            decision.error = VoiceError::DisallowedByServerPolicy;
            decision.reason = "gm_voice_commands_disabled";
            return false;
        }
        if (!ctx.requesterAlive) {
            decision.error = VoiceError::DisallowedByServerPolicy;
            decision.reason = "requester_dead";
            return false;
        }
        if (ctx.requesterBeingTeleported) {
            decision.error = VoiceError::DisallowedByServerPolicy;
            decision.reason = "requester_being_teleported";
            return false;
        }
        if (!ctx.requesterExplicitMode) {
            decision.error = VoiceError::CommandNotAllowlisted;
            decision.reason = "command_mode_required";
            return false;
        }
        return true;
    }

    bool CheckFreshnessAndReplay(const VoiceCommandContext& ctx,
                                 std::uint64_t nowMs,
                                 VoiceCommandDecision& decision) {
        if (ctx.sessionEpoch == 0 || ctx.currentEpoch == 0 || ctx.sessionEpoch != ctx.currentEpoch) {
            decision.error = VoiceError::TicketExpired;
            decision.reason = "session_epoch_mismatch";
            return false;
        }
        if (nowMs < ctx.issuedAtMs) {
            if ((ctx.issuedAtMs - nowMs) > kMaxFutureSkewMs) {
                decision.error = VoiceError::ReplayRejected;
                decision.reason = "future_timestamp";
                return false;
            }
        } else if ((nowMs - ctx.issuedAtMs) > m_maxCommandAgeMs) {
            decision.error = VoiceError::TicketExpired;
            decision.reason = "stale_command";
            return false;
        }
        if (ctx.requestNonce != 0 && IsNonceReplay(ctx.requesterGuid, ctx.requestNonce, nowMs)) {
            decision.error = VoiceError::ReplayRejected;
            decision.reason = "replayed_nonce";
            return false;
        }
        return true;
    }

    bool IsNonceReplay(std::uint64_t requesterGuid, std::uint64_t nonce, std::uint64_t nowMs) {
        std::lock_guard<std::mutex> lock(m_nonceMutex);
        PurgeExpiredNoncesLocked(nowMs);
        const std::uint64_t key = NonceKey(requesterGuid, nonce);
        std::unordered_map<std::uint64_t, NonceEntry>::const_iterator it = m_nonces.find(key);
        return it != m_nonces.end() && it->second.expiresMs > nowMs;
    }

    void RememberNonce(const VoiceCommandContext& ctx, std::uint64_t nowMs) {
        if (ctx.requestNonce == 0) return;
        std::lock_guard<std::mutex> lock(m_nonceMutex);
        PurgeExpiredNoncesLocked(nowMs);
        const std::uint64_t key = NonceKey(ctx.requesterGuid, ctx.requestNonce);
        std::unordered_map<std::uint64_t, NonceEntry>::iterator existing = m_nonces.find(key);
        if (existing != m_nonces.end()) {
            existing->second.expiresMs = nowMs + kNonceTtlMs;
            return;
        }
        while (m_nonces.size() >= kMaxNonceEntries && !m_nonceOrder.empty()) {
            const std::uint64_t oldestKey = m_nonceOrder.back();
            m_nonceOrder.pop_back();
            m_nonces.erase(oldestKey);
        }
        m_nonceOrder.push_front(key);
        NonceEntry entry;
        entry.requesterGuid = ctx.requesterGuid;
        entry.nonce = ctx.requestNonce;
        entry.expiresMs = nowMs + kNonceTtlMs;
        entry.orderIt = m_nonceOrder.begin();
        m_nonces[key] = entry;
    }

    void PurgeExpiredNoncesLocked(std::uint64_t nowMs) {
        for (std::unordered_map<std::uint64_t, NonceEntry>::iterator it = m_nonces.begin(); it != m_nonces.end();) {
            if (it->second.expiresMs <= nowMs) {
                if (it->second.orderIt != m_nonceOrder.end())
                    m_nonceOrder.erase(it->second.orderIt);
                m_nonces.erase(it++);
            } else {
                ++it;
            }
        }
    }

    std::uint64_t m_maxCommandAgeMs;
    std::atomic<bool> m_allowCommandsInCombat;
    std::atomic<std::uint64_t> m_commandCooldownMs;

    mutable std::mutex m_queueMutex;
    std::deque<QueuedVoiceCommand> m_queue;
    std::unordered_map<std::uint64_t, std::size_t> m_pendingPerRequester;
    std::unordered_map<std::uint64_t, std::uint64_t> m_lastEnqueueMs;

    mutable std::mutex m_nonceMutex;
    std::unordered_map<std::uint64_t, NonceEntry> m_nonces;
    std::list<std::uint64_t> m_nonceOrder;

    mutable std::mutex m_confirmMutex;
    std::unordered_map<std::string, PendingConfirmation> m_pendingConfirmations;
    std::uint64_t m_promptSeq = 0;
};

} // namespace twow_voice

// ---------------------------------------------------------------------------
// Core-facing seam (implemented in VoiceCommandRouter.cpp).
// These declarations use only a forward-declared core Player* so unit tests that include this
// header stay core-independent; linking them requires the core module build.
// ---------------------------------------------------------------------------
class Player;

namespace twow_voice {

struct CoreVoiceCommandResolution {
    bool resolved = false;
    VoiceCommandContext context;
    std::string errorReason;
};

// Optional server-side bot ownership predicate (e.g. a future approved TortoiseBots bridge).
// When unset, ResolveCoreVoiceCommandContext uses a conservative same-account check instead of
// treating "managed headless bot" alone as ownership.
typedef std::function<bool(Player* requester, Player* bot)> CoreBotOwnershipPredicate;
void SetCoreBotOwnershipPredicate(const CoreBotOwnershipPredicate& predicate);

// World thread only. Re-resolves the live requester Player by pointer (already looked up from
// the queued GUID by the caller), inspects the server-selected bot/target, and fills a snapshot.
// Ownership/readiness mirrors the CanControlBot/IsLiveHeadlessBot requirements conservatively:
// requester must be a real non-admin player, target must be a live managed headless bot owned by
// the requester (explicit ownership predicate or conservative same-account check).
CoreVoiceCommandResolution ResolveCoreVoiceCommandContext(Player* requester,
                                                           const QueuedVoiceCommand& command,
                                                           std::uint64_t currentEpoch);

// World thread only. Hands a server-constructed canonical `.bot <args>` line to the audited
// TortoiseBots dispatcher through ChatHandler::ParseCommands(). Never accepts raw transcript or
// arbitrary command text; caller must have validated canonicalArgs with the router.
bool DispatchCanonicalBotCommandWorldThread(Player* requester, const std::string& canonicalArgs);

} // namespace twow_voice
