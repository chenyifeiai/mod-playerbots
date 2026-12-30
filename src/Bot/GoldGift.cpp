/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "Log.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "RandomPlayerbotMgr.h"
#include "TradeData.h"
#include "WorldPacket.h"
#include "WorldSession.h"

namespace
{
constexpr uint32 GiftTimeoutMs = 25000;
constexpr uint32 GiftReserve = 10 * GOLD;
constexpr float GiftRange = 30.0f;

bool CanMeet(Player* giver, Player* recipient)
{
    return recipient && recipient->IsInWorld() && recipient->GetSession() && !recipient->GetSession()->IsLoggingOut() &&
           recipient->IsAlive() && !recipient->IsInCombat() && !recipient->IsBeingTeleported() && giver->IsAlive() &&
           !giver->IsInCombat() && !giver->InBattleground() && !giver->IsInFlight() && !giver->IsBeingTeleported() &&
           giver->GetTeamId() == recipient->GetTeamId() && giver->GetMoney() >= GiftReserve + GOLD &&
           giver->IsWithinDistInMap(recipient, GiftRange) && giver->IsWithinLOSInMap(recipient);
}

bool HasItemsOrSpell(TradeData const* trade)
{
    if (trade->GetSpell())
        return true;
    for (uint8 slot = 0; slot < TRADE_SLOT_COUNT; ++slot)
        if (trade->GetItem(static_cast<TradeSlots>(slot)))
            return true;
    return false;
}
}  // namespace

bool PlayerbotAI::StartGoldGift(Player* recipient, uint32 requestId)
{
    if (!requestId || _goldGift.requestId || !sPlayerbotAIConfig.EnableRandomBotTrading || !bot || !bot->GetSession() ||
        !sRandomPlayerbotMgr.IsRandomBot(bot) || GetMaster() || bot->GetGroup() || bot->GetTrader() ||
        bot->IsNonMeleeSpellCast(true) || !CanMeet(bot, recipient) || !IsRealPlayer(recipient) ||
        recipient->GetTrader())
        return false;

    _goldGift = {recipient->GetGUID(), requestId, GiftTimeoutMs, false, false};
    bot->StopMovingOnCurrentPos();
    bot->SetFacingToObject(recipient);
    return true;
}

bool PlayerbotAI::UpdateGoldGift(uint32 elapsed)
{
    Player* recipient = ObjectAccessor::GetPlayer(*bot, _goldGift.recipient);
    TradeData* offer = bot->GetTradeData();
    bool const ownsTrade = _goldGift.initiated && offer && offer->IsInitiator() && bot->GetTrader() &&
                           bot->GetTrader()->GetGUID() == _goldGift.recipient;
    auto cancel = [&]()
    {
        if (ownsTrade)
            bot->TradeCancel(true);
        LOG_DEBUG("playerbots", "Gold gift {} interrupted", _goldGift.requestId);
        _goldGift = {};
        return false;
    };
    if (elapsed >= _goldGift.remainingMs || !CanMeet(bot, recipient) || bot->GetGroup() || GetMaster() ||
        (_goldGift.initiated && !ownsTrade))
        return cancel();
    _goldGift.remainingMs -= elapsed;

    if (!_goldGift.initiated)
    {
        if (offer || recipient->GetTrader())
            return cancel();
        if (!bot->IsWithinDistInMap(recipient, TRADE_DISTANCE, false))
            return true;
        WorldPacket initiate(CMSG_INITIATE_TRADE, 8);
        initiate << _goldGift.recipient;
        bot->GetSession()->HandleInitiateTradeOpcode(initiate);
        if (bot->GetTrader() != recipient)
            return cancel();
        _goldGift.initiated = true;
        return true;
    }

    if (!offer->IsWindowOpen())
        return true;
    TradeData* other = recipient->GetTradeData();
    if (!other || other->GetTrader() != bot || other->GetMoney() || HasItemsOrSpell(other) || HasItemsOrSpell(offer))
        return cancel();
    if (!_goldGift.offered)
    {
        if (offer->GetMoney())
            return cancel();
        WorldPacket gold(CMSG_SET_TRADE_GOLD, 4);
        gold << uint32(GOLD);
        bot->GetSession()->HandleSetTradeGoldOpcode(gold);
        _goldGift.offered = true;
        return true;
    }
    if (offer->GetMoney() != GOLD)
        return cancel();
    if (!other->IsAccepted())
        return true;

    uint32 const before = bot->GetMoney();
    WorldPacket accept(CMSG_ACCEPT_TRADE, 4);
    accept << other->GetServerStateIndex();
    bot->GetSession()->HandleAcceptTradeOpcode(accept);
    if (bot->GetTradeData())
        return cancel();
    if (before == bot->GetMoney() + GOLD)
        LOG_INFO("playerbots", "Completed gold gift request {}", _goldGift.requestId);
    _goldGift = {};
    return false;
}
