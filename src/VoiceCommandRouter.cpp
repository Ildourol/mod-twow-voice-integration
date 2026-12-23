// Core-facing explicit voice-command seam for mod-twow-voice-integration.
// C++14-clean. World-thread only for ResolveCoreVoiceCommandContext / DispatchCanonicalBotCommandWorldThread.
//
// This file deliberately contains NO database, filesystem, process-launch or network calls.
// It never calls PlayerbotAI::HandleCommand or ChatHandler::ParseCommands with raw transcript text.

#include "VoiceCommandRouter.h"

#include "Chat.h"
#include "Group.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "Unit.h"
#include "World.h"
#include "WorldSession.h"

#include <mutex>

namespace twow_voice {

namespace {

std::mutex g_botOwnershipMutex;
CoreBotOwnershipPredicate g_botOwnershipPredicate;

bool VerifyBotOwnership(Player* requester, Player* bot)
{
    if (!requester || !bot)
        return false;
    CoreBotOwnershipPredicate predicate;
    {
        std::lock_guard<std::mutex> lock(g_botOwnershipMutex);
        predicate = g_botOwnershipPredicate;
    }
    if (predicate)
        return predicate(requester, bot);
    // Conservative fallback when no approved TortoiseBots ownership bridge is registered: both
    // sessions must carry the same non-zero account id. TortoiseBots handlers remain the final
    // authority (including GM/claimed-bot rules) when the canonical `.bot` command runs.
    WorldSession* requesterSession = requester->GetSession();
    WorldSession* botSession = bot->GetSession();
    if (!requesterSession || !botSession)
        return false;
    const std::uint32_t requesterAccount = requesterSession->GetAccountId();
    const std::uint32_t botAccount = botSession->GetAccountId();
    return requesterAccount != 0 && requesterAccount == botAccount;
}

bool IsManagedLiveHeadlessBot(Player* candidate)
{
    if (!candidate)
        return false;
    WorldSession* session = candidate->GetSession();
    if (!session || !session->IsHeadless())
        return false;
    // ScriptMgr::IsBotManaged is answered by TortoiseBots' PLAYERHOOK_IS_MANAGED_BOT hook.
    // With no bot module loaded it returns false, so the voice command plane fails closed.
    return sScriptMgr.IsBotManaged(candidate);
}

Player* FindFirstManagedGroupBot(Player* requester)
{
    if (!requester)
        return nullptr;
    Group* group = requester->GetGroup();
    if (!group)
        return nullptr;

    Group::MemberSlotList const& slots = group->GetMemberSlots();
    for (Group::MemberSlotList::const_iterator it = slots.begin(); it != slots.end(); ++it)
    {
        if (it->guid == requester->GetObjectGuid())
            continue;
        Player* member = ObjectAccessor::FindPlayer(it->guid);
        if (member && member != requester && member->IsInWorld() && member->IsAlive() &&
            IsManagedLiveHeadlessBot(member))
            return member;
    }
    return nullptr;
}

} // namespace

void SetCoreBotOwnershipPredicate(const CoreBotOwnershipPredicate& predicate)
{
    std::lock_guard<std::mutex> lock(g_botOwnershipMutex);
    g_botOwnershipPredicate = predicate;
}

CoreVoiceCommandResolution ResolveCoreVoiceCommandContext(Player* requester,
                                                           const QueuedVoiceCommand& command,
                                                           std::uint64_t currentEpoch)
{
    CoreVoiceCommandResolution resolution;
    VoiceCommandContext& ctx = resolution.context;
    ctx.requesterGuid = command.requesterGuid;
    ctx.issuedAtMs = command.issuedAtMs;
    ctx.requestNonce = command.nonce;
    ctx.sessionEpoch = command.sessionEpoch;
    ctx.currentEpoch = currentEpoch;
    ctx.requesterExplicitMode = true;

    if (!requester)
    {
        resolution.errorReason = "requester_not_found";
        return resolution;
    }

    WorldSession* session = requester->GetSession();
    if (!session || session->IsHeadless())
    {
        resolution.errorReason = "requester_session_invalid";
        return resolution;
    }

    ctx.requesterGuid = requester->GetObjectGuid().GetRawValue();
    ctx.requesterIsRealPlayer = !session->IsHeadless() && requester->IsInWorld();
    ctx.requesterInWorld = requester->IsInWorld();
    ctx.requesterAlive = requester->IsAlive();
    ctx.requesterInCombat = requester->IsInCombat();
    ctx.requesterBeingTeleported = requester->IsBeingTeleported();
    // Zero GM/admin voice command plane: any security rank above SEC_PLAYER is refused by
    // policy even if it is a legitimate account. GM actions stay on typed commands.
    ctx.requesterIsAdmin = session->GetSecurity() > SEC_PLAYER;

    ObjectGuid const selection = requester->GetSelectionGuid();
    if (selection.IsEmpty())
    {
        resolution.resolved = true;
        resolution.errorReason = "no_server_resolved_target";
        return resolution;
    }

    Player* bot = nullptr;
    Unit* selectedUnit = ObjectAccessor::GetUnit(*requester, selection);

    if (selectedUnit && selectedUnit->GetTypeId() == TYPEID_PLAYER)
    {
        Player* selectedPlayer = static_cast<Player*>(selectedUnit);
        if (selectedPlayer != requester && IsManagedLiveHeadlessBot(selectedPlayer))
            bot = selectedPlayer;
    }

    // AttackTarget needs the player's selected hostile target, while the canonical `.bot attack
    // <name>` needs a bot name. Resolve the bot from the requester's group when the current
    // selection is an enemy target; TortoiseBots' CanControlBot still performs final ownership.
    if (!bot && selectedUnit && selectedUnit != requester &&
        selectedUnit->IsAlive() && requester->CanAttack(selectedUnit))
    {
        bool selectedIsManagedBot = false;
        if (selectedUnit->GetTypeId() == TYPEID_PLAYER)
        {
            Player* selectedPlayer = static_cast<Player*>(selectedUnit);
            selectedIsManagedBot = (selectedPlayer != requester) && IsManagedLiveHeadlessBot(selectedPlayer);
        }
        if (!selectedIsManagedBot)
        {
            ctx.attackTargetGuid = selectedUnit->GetObjectGuid().GetRawValue();
            ctx.attackTargetValid = true;
            bot = FindFirstManagedGroupBot(requester);
        }
    }

    if (bot)
    {
        ctx.botGuid = bot->GetObjectGuid().GetRawValue();
        ctx.botName = bot->GetName() ? std::string(bot->GetName()) : std::string();
        ctx.botInWorld = bot->IsInWorld();
        ctx.botAlive = bot->IsAlive();
        ctx.botInCombat = bot->IsInCombat();
        ctx.botIsLiveHeadless = IsManagedLiveHeadlessBot(bot);
        // Explicit ownership validation (predicate or conservative same-account check).
        // TortoiseBots handlers still re-check CanControlBot / IsLiveHeadlessBot on the world
        // thread before any bot state changes.
        ctx.requesterOwnsBot = ctx.botIsLiveHeadless && VerifyBotOwnership(requester, bot);
    }
    if (ctx.attackTargetGuid != 0 && ctx.attackTargetGuid == ctx.botGuid)
    {
        ctx.attackTargetGuid = 0;
        ctx.attackTargetValid = false;
    }

    resolution.resolved = true;
    return resolution;
}

bool DispatchCanonicalBotCommandWorldThread(Player* requester, const std::string& canonicalArgs)
{
    if (!requester || !requester->GetSession())
        return false;
    if (!IsSafeCanonicalBotArgs(canonicalArgs))
        return false;

    WorldSession* session = requester->GetSession();
    if (session->IsHeadless() || session->GetSecurity() > SEC_PLAYER)
        return false;

    // Core refuses typed commands for SEC_PLAYER when PlayerCommands is disabled. Fail closed
    // rather than silently falling back to any other command path.
    if (!sWorld.getConfig(CONFIG_BOOL_PLAYER_COMMANDS))
        return false;

    const std::string fullLine = std::string(".bot ") + canonicalArgs;
    ChatHandler handler(session);
    return handler.ParseCommands(fullLine.c_str()) == ParseCommandResult::CommandDetectedAndHandled;
}

} // namespace twow_voice
