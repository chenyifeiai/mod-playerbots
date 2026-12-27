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
#include "WorldPacket.h"

bool AcceptInvitationAction::Execute(Event /*event*/)
{
    Group* grp = bot->GetGroupInvite();
    if (!grp)
        return false;
    Player* inviter = ObjectAccessor::FindPlayer(grp->GetLeaderGUID());
    if (!inviter)
        return false;

    if (!botAI->GetSecurity()->CheckLevelFor(PLAYERBOT_SECURITY_INVITE, false, inviter) ||
        (!sRandomPlayerbotMgr.IsRandomBot(bot) && !inviter->CanBeGameMaster() &&
         !sWarbandAutonomousMgr.CanAcceptGroupInviteFrom(bot, inviter)))
    {
        WorldPacket data(SMSG_GROUP_DECLINE, 10);
        data << bot->GetName();
        inviter->SendDirectMessage(&data);
        bot->UninviteFromGroup();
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

    if (!sPlayerbotAIConfig.SuppressInternalBotWhispers)
        botAI->TellMaster(PlayerbotTextMgr::instance().GetBotTextOrDefault("hello", "Hello", {}));

    // Never instant-teleport warband alts out of thin air; they use real Hearthstone / Flight Paths / Mounts
    if (!isSameAccountHuman && sPlayerbotAIConfig.SummonWhenGroup &&
        bot->GetDistance(inviter) > sPlayerbotAIConfig.SightDistance)
    {
        Teleport(inviter, bot, true);
    }
    return true;
}
