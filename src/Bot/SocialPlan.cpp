/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include <sstream>

#include "Creature.h"
#include "GameObject.h"
#include "Item.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "RandomPlayerbotMgr.h"
#include "SocialSpells.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "TradeData.h"
#include "WorldSession.h"

namespace
{
constexpr uint32 PlanTimeoutMs = 35000;
constexpr uint32 RequestCooldownMs = 8000;
constexpr uint32 GiftReserve = 10 * GOLD;
constexpr uint32 PortalRune = 17032;
constexpr float SocialRange = 30.0f;
constexpr uint32 SocialCheckMs = 250;
constexpr uint32 ApproachPoint = 486001;

bool IsPortal(std::string const& intent) { return intent == "portal_org" || intent == "portal_sw"; }

bool CanMeet(Player* giver, Player* recipient, std::string const& intent)
{
    if (!recipient || !recipient->IsInWorld() || !recipient->GetSession() || recipient->GetSession()->IsLoggingOut() ||
        recipient->IsBeingTeleported() || !giver->IsAlive() || giver->IsInCombat() || giver->InBattleground() ||
        giver->IsInFlight() || giver->IsBeingTeleported() || giver->GetTeamId() != recipient->GetTeamId() ||
        !giver->IsWithinDistInMap(recipient, SocialRange) || !giver->IsWithinLOSInMap(recipient))
        return false;
    if (intent == "resurrect")
        return !recipient->IsAlive();
    if (!recipient->IsAlive() || (recipient->IsInCombat() && intent != "heal" && intent != "quest_help"))
        return false;
    if (intent == "gold")
        return !giver->GetGroup() && giver->GetMoney() >= GiftReserve + GOLD;
    return !giver->GetGroup() || giver->IsInSameRaidWith(recipient);
}

bool HasItemsOrSpell(TradeData const* trade, Item const* expected = nullptr)
{
    if (trade->GetSpell())
        return true;
    for (uint8 slot = 0; slot < TRADE_SLOT_COUNT; ++slot)
    {
        Item const* item = trade->GetItem(static_cast<TradeSlots>(slot));
        if (item != (slot == 0 ? expected : nullptr))
            return true;
    }
    return false;
}

bool CanAssist(Player* bot, Player* recipient, Creature* enemy)
{
    return enemy && enemy->IsAlive() && !enemy->IsControlledByPlayer() && enemy->isTappedBy(recipient) &&
           enemy->IsInCombatWith(recipient) && bot->IsValidAttackTarget(enemy) &&
           bot->IsWithinDistInMap(enemy, SocialRange) && bot->IsWithinLOSInMap(enemy) &&
           enemy->GetLevel() <= bot->GetLevel() + 3;
}
}  // namespace

bool PlayerbotAI::OwnsSocialTrade() const
{
    return _social.phase == SocialPhase::Trading && bot->GetTrader() &&
           bot->GetTrader()->GetGUID() == _social.recipient && bot->GetTradeData()->IsInitiator();
}

std::string PlayerbotAI::DescribeSocialPlan() const
{
    if (_social.intent.empty())
        return "idle, last=" + _lastSocialResult;
    constexpr char const* phases[] = {"prepare", "casting", "approach", "trade"};
    std::ostringstream out;
    out << _social.intent << " #" << _social.requestId << " target=" << _social.recipient.ToString()
        << " phase=" << phases[static_cast<unsigned>(_social.phase)] << " spell=" << _social.spell
        << " item=" << _social.product << " elapsedMs=" << getMSTimeDiff(_social.started, getMSTime());
    return out.str();
}

bool PlayerbotAI::FinishSocialPlan(char const* result, char const* reply)
{
    if (OwnsSocialTrade())
        bot->TradeCancel(true);
    if (_social.moved && bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
        bot->GetMotionMaster()->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
    if (!_social.voluntary && reply)
        if (Player* target = ObjectAccessor::GetPlayer(*bot, _social.recipient))
            bot->Whisper(reply, LANG_UNIVERSAL, target);
    _lastSocialResult = _social.intent + " #" + std::to_string(_social.requestId) + " " + result;
    LOG_INFO("playerbots", "[BotLife] {} {}", bot->GetGUID().ToString(), _lastSocialResult);
    _social = {};
    _lastSocialTime = getMSTime();
    return false;
}

bool PlayerbotAI::StartSocialPlan(Player* recipient, uint32 requestId, std::string const& intent, bool voluntary)
{
    if (!recipient || !bot || !bot->IsInWorld() || !bot->GetSession() || !IsRealPlayer(recipient) ||
        !sRandomPlayerbotMgr.IsRandomBot(bot))
        return false;
    if (intent == "cancel")
    {
        if (_social.recipient != recipient->GetGUID() || _social.voluntary)
            return false;
        if (_social.phase == SocialPhase::Casting && bot->IsNonMeleeSpellCast(true))
            bot->InterruptNonMeleeSpells(false, _social.spell);
        FinishSocialPlan("cancelled", "行，那先算了");
        return true;
    }
    if (intent == "gold" && (GetMaster() || bot->GetLevel() < 60))
        return false;
    if (!_social.intent.empty() ||
        (_lastSocialTime && getMSTimeDiff(_lastSocialTime, getMSTime()) < RequestCooldownMs) ||
        (GetMaster() && GetMaster() != recipient) || bot->GetTrader() || bot->IsNonMeleeSpellCast(true) ||
        !CanMeet(bot, recipient, intent))
        return false;
    uint32 const spell = SocialSpells::Select(bot, recipient, intent);
    if (!spell && intent != "gold" && intent != "quest_help")
        return false;
    uint32 const product = SocialSpells::Product(spell);
    if ((product || intent == "gold") && (!sPlayerbotAIConfig.EnableRandomBotTrading || recipient->GetTrader()))
        return false;
    if (IsPortal(intent) && (!bot->HasItemCount(PortalRune) || !bot->IsInSameRaidWith(recipient)))
        return false;
    if ((intent == "heal" && recipient->IsFullHealth()) || (intent == "resurrect" && recipient->isResurrectRequested()))
        return false;
    if ((intent == "intellect" || intent == "stamina" || intent == "mark") && recipient->GetAuraOfRankedSpell(spell))
        return false;
    if (intent == "quest_help")
    {
        Unit* selected = recipient->GetSelectedUnit();
        Creature* enemy = selected ? selected->ToCreature() : nullptr;
        if (!CanAssist(bot, recipient, enemy))
            return false;
        _social.enemy = enemy->GetGUID();
    }
    _social.intent = intent;
    _social.recipient = recipient->GetGUID();
    _social.requestId = requestId;
    _social.started = getMSTime();
    _social.spell = spell;
    _social.product = product;
    _social.voluntary = voluntary;
    bot->StopMovingOnCurrentPos();
    bot->SetFacingToObject(recipient);
    if (intent == "gold")
        bot->Whisper("过来，给你一金", LANG_UNIVERSAL, recipient);
    return true;
}

bool PlayerbotAI::UpdateSocialPlan(uint32 elapsed)
{
    if (bot->IsInCombat())
        return FinishSocialPlan("combat");
    if (_social.nextCheckMs > elapsed)
    {
        _social.nextCheckMs -= elapsed;
        return true;
    }
    _social.nextCheckMs = SocialCheckMs;
    Player* recipient = ObjectAccessor::GetPlayer(*bot, _social.recipient);
    if (getMSTimeDiff(_social.started, getMSTime()) >= PlanTimeoutMs || !CanMeet(bot, recipient, _social.intent) ||
        !IsRealPlayer(recipient) || (GetMaster() && GetMaster() != recipient))
        return FinishSocialPlan("interrupted");
    if (_social.intent == "gold" && GetMaster())
        return FinishSocialPlan("busy");
    if (_social.phase == SocialPhase::Trading || _social.phase == SocialPhase::Approach)
        return UpdateSocialTrade(recipient);
    if (bot->GetTrader())
        return FinishSocialPlan("busy");
    if (_social.phase == SocialPhase::Casting)
        return bot->IsNonMeleeSpellCast(true) || VerifySocialCast(recipient);
    if (_social.intent == "quest_help")
    {
        Creature* enemy = ObjectAccessor::GetCreature(*bot, _social.enemy);
        if (!CanAssist(bot, recipient, enemy) || !bot->Attack(enemy, true))
            return FinishSocialPlan("target_lost");
        bot->GetMotionMaster()->MoveChase(enemy);
        return FinishSocialPlan("assisting");
    }
    if (_social.intent == "gold" || (_social.product && bot->HasItemCount(_social.product)))
    {
        _social.phase = SocialPhase::Approach;
        return UpdateSocialTrade(recipient);
    }
    if (!_social.spell || !bot->HasSpell(_social.spell) ||
        (IsPortal(_social.intent) && !bot->IsInSameRaidWith(recipient)))
        return FinishSocialPlan("unavailable");
    if (_social.product)
        bot->Whisper("等我搓一下", LANG_UNIVERSAL, recipient);
    _social.before = recipient->GetHealth();
    Unit* target = _social.product || IsPortal(_social.intent) ? bot : recipient;
    if (bot->CastSpell(target, _social.spell, false) != SPELL_CAST_OK)
        return FinishSocialPlan("cast_failed", "这会儿放不了");
    _social.phase = SocialPhase::Casting;
    return true;
}

bool PlayerbotAI::VerifySocialCast(Player* recipient)
{
    if (_social.product)
    {
        if (!bot->HasItemCount(_social.product))
            return FinishSocialPlan("conjure_failed", "没搓出来");
        _social.phase = SocialPhase::Approach;
        return UpdateSocialTrade(recipient);
    }
    if (IsPortal(_social.intent))
    {
        if (bot->GetGameObject(_social.spell))
            return FinishSocialPlan("portal_open", "门开了");
        SpellInfo const* info = sSpellMgr->GetSpellInfo(_social.spell);
        if (info)
        {
            for (SpellEffectInfo const& effect : info->Effects)
            {
                if (effect.MiscValue <= 0)
                    continue;
                GameObject* portal = bot->FindNearestGameObject(effect.MiscValue, 10.0f, true);
                if (portal && portal->GetOwnerGUID() == bot->GetGUID() && portal->GetSpellId() == _social.spell)
                    return FinishSocialPlan("portal_open", "门开了");
            }
        }
        return FinishSocialPlan("portal_unconfirmed");
    }
    if (_social.intent == "resurrect")
        return FinishSocialPlan(recipient->isResurrectRequestedBy(bot->GetGUID()) ? "resurrection_sent"
                                                                                  : "unconfirmed");
    if (_social.intent == "heal")
        return FinishSocialPlan(recipient->GetHealth() > _social.before ? "health_increased" : "unconfirmed");
    return FinishSocialPlan(recipient->GetAuraOfRankedSpell(_social.spell, bot->GetGUID()) ? "buffed" : "unconfirmed");
}

bool PlayerbotAI::UpdateSocialTrade(Player* recipient)
{
    bool const gold = _social.intent == "gold";
    if (!sPlayerbotAIConfig.EnableRandomBotTrading || (!gold && !_social.product))
        return FinishSocialPlan("trade_disabled");
    if (_social.phase == SocialPhase::Approach)
    {
        if (bot->GetTrader() || recipient->GetTrader())
            return FinishSocialPlan("busy");
        if (!bot->IsWithinDistInMap(recipient, TRADE_DISTANCE, false))
        {
            if (!gold && !_social.moved)
            {
                _social.moved = true;
                bot->GetMotionMaster()->MovePoint(ApproachPoint, recipient->GetPosition(), FORCED_MOVEMENT_NONE, 0.0f,
                                                  true, false);
            }
            return true;
        }
        if (_social.moved)
        {
            if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE)
                bot->GetMotionMaster()->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
            _social.moved = false;
            bot->StopMovingOnCurrentPos();
            bot->SetFacingToObject(recipient);
        }
        if (!gold)
        {
            Item* item = bot->GetItemByEntry(_social.product);
            if (!item || !item->CanBeTraded() || item->IsInTrade())
                return FinishSocialPlan("item_unavailable");
            _social.item = item->GetGUID();
        }
        WorldPacket initiate(CMSG_INITIATE_TRADE, 8);
        initiate << _social.recipient;
        bot->GetSession()->HandleInitiateTradeOpcode(initiate);
        _social.phase = SocialPhase::Trading;
        if (!OwnsSocialTrade())
            return FinishSocialPlan("trade_failed");
        return true;
    }
    if (!OwnsSocialTrade())
        return FinishSocialPlan("closed");
    TradeData* offer = bot->GetTradeData();
    if (!offer->IsWindowOpen())
        return true;
    TradeData* other = recipient->GetTradeData();
    Item* item = gold ? nullptr : bot->GetItemByGuid(_social.item);
    if ((!gold && (!item || item->GetEntry() != _social.product)) || !other || other->GetTrader() != bot ||
        other->GetMoney() || HasItemsOrSpell(other) || HasItemsOrSpell(offer, _social.offered ? item : nullptr))
        return FinishSocialPlan("trade_changed");
    if (!_social.offered)
    {
        if (offer->GetMoney())
            return FinishSocialPlan("unexpected_money");
        if (gold)
        {
            WorldPacket payment(CMSG_SET_TRADE_GOLD, 4);
            payment << uint32(GOLD);
            bot->GetSession()->HandleSetTradeGoldOpcode(payment);
        }
        else
        {
            WorldPacket packet(CMSG_SET_TRADE_ITEM, 3);
            packet << uint8(0) << item->GetBagSlot() << item->GetSlot();
            bot->GetSession()->HandleSetTradeItemOpcode(packet);
        }
        _social.offered = true;
        return true;
    }
    if (offer->GetMoney() != (gold ? uint32(GOLD) : 0u))
        return FinishSocialPlan("offer_changed");
    if (!other->IsAccepted())
        return true;
    uint32 const before = gold ? recipient->GetMoney() : recipient->GetItemCount(_social.product);
    uint32 const amount = gold ? uint32(GOLD) : item->GetCount();
    WorldPacket accept(CMSG_ACCEPT_TRADE, 4);
    accept << other->GetServerStateIndex();
    bot->GetSession()->HandleAcceptTradeOpcode(accept);
    uint32 const after = gold ? recipient->GetMoney() : recipient->GetItemCount(_social.product);
    if (bot->GetTradeData() || after != before + amount)
        return FinishSocialPlan("trade_unconfirmed");
    return FinishSocialPlan("delivered", gold ? "拿好啦" : "拿去吧");
}
