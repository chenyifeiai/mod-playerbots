/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "AcceptInvitationAction.h"
#include "Event.h"
#include "ObjectAccessor.h"
#include "PlayerbotAIConfig.h"
#include "PlayerbotSecurity.h"
#include "PlayerbotTextMgr.h"
#include "Playerbots.h"
#include "WarbandAutonomousMgr.h"
#include "WildInvitePacingMgr.h"
#include "WorldPacket.h"
#include <algorithm>

bool AcceptInvitationAction::Execute(Event /*event*/)
{
    Group* grp = bot->GetGroupInvite();
    if (!grp)
        return false;
    Player* inviter = ObjectAccessor::FindPlayer(grp->GetLeaderGUID());
    if (!inviter)
        return false;

    if (!botAI->GetSecurity()->CheckLevelFor(PLAYERBOT_SECURITY_INVITE, false, inviter, false, true) ||
        (!sRandomPlayerbotMgr.IsRandomBot(bot) && !inviter->CanBeGameMaster() &&
         !sWarbandAutonomousMgr.CanAcceptGroupInviteFrom(bot, inviter)))
    {
        WorldPacket data(SMSG_GROUP_DECLINE, 10);
        data << bot->GetName();
        inviter->SendDirectMessage(&data);
        bot->UninviteFromGroup();
        return false;
    }

    std::string paceWhisper;
    uint32 waitDelayMs = 0;
    bool shouldSchedule = false;
    WildInviteOutcome const paceOutcome =
        sWildInvitePacingMgr.EvaluateInviteAction(bot, inviter, paceWhisper, waitDelayMs, shouldSchedule);
    if (paceOutcome == WildInviteOutcome::WAIT)
    {
        // SMSG_GROUP_INVITE is a one-shot packet trigger; re-dispatch cleanly on bot's own Map thread after delayMs!
        if (shouldSchedule)
        {
            ObjectGuid const botGuid = bot->GetGUID();
            uint32 const scheduleMs = std::max<uint32>(250, waitDelayMs + 100);
            bot->m_Events.AddEventAtOffset(
                [botGuid]()
                {
                    Player* b = ObjectAccessor::FindPlayer(botGuid);
                    if (!b || !b->IsInWorld() || b->IsDuringRemoveFromWorld() || !b->GetGroupInvite())
                        return;
                    if (PlayerbotAI* ai = GET_PLAYERBOT_AI(b))
                    {
                        WorldPacket pkt(SMSG_GROUP_INVITE, 4);
                        // Mock non-empty payload: PlayerbotAI::HandleBotOutgoingPacket drops empty packets,
                        // and AcceptInvitationAction reads invite state directly from bot->GetGroupInvite().
                        pkt << uint8(1);
                        ai->HandleBotOutgoingPacket(pkt);
                        ai->SetNextCheckDelay(0);
                    }
                },
                Milliseconds(scheduleMs));
        }
        return false;
    }
    if (paceOutcome != WildInviteOutcome::ACCEPT)
    {
        WorldPacket data(SMSG_GROUP_DECLINE, 10);
        data << bot->GetName();
        inviter->SendDirectMessage(&data);
        bot->UninviteFromGroup();
        if (!paceWhisper.empty() && bot->IsInWorld() && inviter->IsInWorld())
            bot->Whisper(paceWhisper, LANG_UNIVERSAL, inviter);
        return false;
    }

    if (bot->isAFK() && !IsSelfBot(bot))
        bot->ToggleAFK();

    WorldPacket p;
    uint32 roles_mask = 0;
    p << roles_mask;
    bot->GetSession()->HandleGroupAcceptOpcode(p);

    if (!bot->GetGroup() || !bot->GetGroup()->IsMember(inviter->GetGUID()))
        return false;

    bool const isSameAccountHuman =
        bot->GetSession() && inviter->GetSession() && !inviter->GetSession()->IsHeadless() &&
        bot->GetSession()->GetAccountId() == inviter->GetSession()->GetAccountId();

    if (isSameAccountHuman)
    {
        if (!sWarbandAutonomousMgr.HandOffToMaster(bot, inviter))
            botAI->SetMaster(inviter);
    }
    else if (sRandomPlayerbotMgr.IsRandomBot(bot) || sWarbandAutonomousMgr.IsAutonomousAlt(bot))
    {
        botAI->SetMaster(inviter);
    }

    botAI->ResetStrategies();
    std::string joinStrat = "+follow,-lfg,-bg";
    if (sPlayerbotAIConfig.HumanPartyEnable && !bot->InBattleground())
    {
        if (sPlayerbotAIConfig.HumanPartyAutoPull)
            joinStrat += ",+grind";
        if (sPlayerbotAIConfig.EnableNewRpgStrategy)
            joinStrat += ",+new rpg";
    }
    botAI->ChangeStrategy(joinStrat, BOT_STATE_NON_COMBAT);
    botAI->Reset();

    if (!paceWhisper.empty() && bot->IsInWorld() && inviter->IsInWorld())
        bot->Whisper(paceWhisper, LANG_UNIVERSAL, inviter);
    else if (!sPlayerbotAIConfig.SuppressInternalBotWhispers)
        botAI->TellMaster(PlayerbotTextMgr::instance().GetBotTextOrDefault("hello", "Hello", {}));

    // Never instant-teleport warband alts out of thin air; they use real Hearthstone / Flight Paths / Mounts
    if (!isSameAccountHuman && sPlayerbotAIConfig.SummonWhenGroup &&
        bot->GetDistance(inviter) > sPlayerbotAIConfig.SightDistance)
    {
        Teleport(inviter, bot, true);
    }
    return true;
}
