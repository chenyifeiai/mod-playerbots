/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <list>
#include <sstream>
#include <string>

#include "Bag.h"
#include "CellImpl.h"
#include "Creature.h"
#include "DatabaseEnv.h"
#include "GameObject.h"
#include "GridNotifiers.h"
#include "GridNotifiersImpl.h"
#include "Group.h"
#include "Item.h"
#include "JsonUtils.h"
#include "Log.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "RandomPlayerbotMgr.h"
#include "SocialContext.h"
#include "SocialSpells.h"
#include "SpellMgr.h"
#include "Timer.h"
#include "TradeData.h"
#include "WorldSession.h"

namespace
{
constexpr uint32 PlanTimeoutMs = 35000;
constexpr uint32 RequestCooldownMs = 4000;
constexpr uint32 MinGoldReserve = 5 * GOLD;
constexpr uint32 MaxSingleGoldGift = 5 * GOLD;
constexpr uint32 MinSingleGoldGift = 100;  // 1 silver minimum
constexpr uint32 MaxSingleItemGift = 20;
constexpr uint32 MinFollowSec = 30;
constexpr uint32 MaxFollowSec = 180;
constexpr uint32 LeadTimeoutMs = 90000;
constexpr uint32 LeadWaitTimeoutMs = 25000;
constexpr uint32 DuelMemoryTtlMs = 300000;
constexpr float SocialRange = 30.0f;
constexpr float FollowBreakRange = 60.0f;
constexpr float LeadSearchRange = 150.0f;
constexpr float LeadWaitRange = 25.0f;
constexpr float ComeHereStopRange = 3.2f;
constexpr float LeadArriveRange = 6.0f;
constexpr uint32 SocialCheckMs = 250;
constexpr uint32 ApproachPoint = 486001;
constexpr uint32 LeadPoint = 486002;

std::string EscapeSql(std::string const& raw)
{
    std::string escaped = raw;
    CharacterDatabase.EscapeString(escaped);
    return escaped;
}

void RecordSocialResult(uint32 outboxId, Player* bot, ObjectGuid recipientGuid, std::string const& actionType,
                        char const* status, char const* reasonCode, std::string const& detailJson,
                        std::string const& followupPolicy)
{
    if (!bot || actionType.empty() || !status || !reasonCode)
        return;
    // Voluntary background passing help has outboxId == 0 and does not emit AI follow-up rows.
    if (outboxId == 0)
        return;

    std::string const safeAction = EscapeSql(actionType.substr(0, 32));
    std::string const safeStatus = EscapeSql(std::string(status).substr(0, 16));
    std::string const safeReason = EscapeSql(std::string(reasonCode).substr(0, 48));
    std::string const safeDetail = EscapeSql(detailJson.empty() ? "{}" : detailJson.substr(0, 1024));
    std::string const safePolicy = EscapeSql(followupPolicy.empty() ? "failure_or_major" : followupPolicy.substr(0, 24));

    CharacterDatabase.Execute(
        "INSERT IGNORE INTO llm_world_action_results "
        "(outbox_id, bot_guid, player_guid, action_type, status, reason_code, detail_json, followup_policy) "
        "VALUES ({}, {}, {}, '{}', '{}', '{}', '{}', '{}')",
        outboxId, bot->GetGUID().GetCounter(), recipientGuid.GetCounter(), safeAction, safeStatus, safeReason,
        safeDetail, safePolicy);
}

// Lightweight JSON extractors for flat {"key": value} args_json strings produced by Python.
std::string ExtractJsonString(std::string const& json, std::string_view key)
{
    std::string const needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos)
        return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return {};
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
        ++pos;
    if (pos >= json.size() || json[pos] != '"')
        return {};
    ++pos;
    std::string out;
    while (pos < json.size() && json[pos] != '"')
    {
        if (json[pos] == '\\' && pos + 1 < json.size())
            ++pos;
        out.push_back(json[pos++]);
    }
    return out;
}

uint32 ExtractJsonUInt(std::string const& json, std::string_view key, uint32 fallback = 0)
{
    std::string const needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos)
        return fallback;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return fallback;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
        ++pos;
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos])))
        return fallback;
    char* endPtr = nullptr;
    unsigned long long val = std::strtoull(json.c_str() + pos, &endPtr, 10);
    if (endPtr == json.c_str() + pos)
        return fallback;
    if (val > 0xFFFFFFFFULL)
        return 0xFFFFFFFFU;
    return static_cast<uint32>(val);
}

bool ExtractJsonBool(std::string const& json, std::string_view key, bool fallback = false)
{
    std::string const needle = "\"" + std::string(key) + "\"";
    std::size_t pos = json.find(needle);
    if (pos == std::string::npos)
        return fallback;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos)
        return fallback;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos])))
        ++pos;
    if (json.compare(pos, 4, "true") == 0)
        return true;
    if (json.compare(pos, 5, "false") == 0)
        return false;
    return fallback;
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

bool CanMeet(Player* giver, Player* recipient, std::string const& intent, char const** failReason = nullptr)
{
    auto fail = [&](char const* code)
    {
        if (failReason)
            *failReason = code;
        return false;
    };
    if (!recipient || !recipient->IsInWorld() || !recipient->GetSession() || recipient->GetSession()->IsLoggingOut() ||
        recipient->IsBeingTeleported())
        return fail("target_unavailable");
    if (!giver->IsAlive() || giver->InBattleground() || giver->IsInFlight() || giver->IsBeingTeleported())
        return fail("bot_unavailable");
    if (giver->IsInCombat())
        return fail("bot_in_combat");
    if (giver->GetTeamId() != recipient->GetTeamId())
        return fail("wrong_faction");

    if (intent != "summon_player")
    {
        float const maxRange = intent == "follow" ? FollowBreakRange : SocialRange;
        if (!giver->IsWithinDistInMap(recipient, maxRange))
            return fail("out_of_range");
        if (intent != "follow" && intent != "lead_to" && !giver->IsWithinLOSInMap(recipient))
            return fail("no_los");
    }

    if (intent == "resurrect")
        return recipient->IsAlive() ? fail("target_alive") : true;
    if (!recipient->IsAlive())
        return fail("target_dead");
    if (recipient->IsInCombat() && intent != "heal" && intent != "quest_help")
        return fail("target_in_combat");
    if (intent == "gold")
    {
        if (giver->GetGroup())
            return fail("bot_in_group");
        return true;
    }
    if (intent == "follow" || intent == "lead_to" || intent == "come_here" || intent == "duel_request" ||
        intent == "duel_respond" || intent == "trade_item")
        return !giver->GetGroup() || giver->IsInSameRaidWith(recipient) ? true : fail("bot_in_other_group");
    return !giver->GetGroup() || giver->IsInSameRaidWith(recipient) ? true : fail("bot_in_other_group");
}

bool FindEmptyBagSlot(Player* bot, uint16& outPos)
{
    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
    {
        if (!bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot))
        {
            outPos = (INVENTORY_SLOT_BAG_0 << 8) | slot;
            return true;
        }
    }
    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
    {
        Bag* bag = bot->GetBagByPos(bagSlot);
        if (!bag || !bag->GetTemplate() || bag->GetTemplate()->SubClass != ITEM_SUBCLASS_CONTAINER)
            continue;
        for (uint8 slot = 0; slot < bag->GetBagSize(); ++slot)
        {
            if (!bag->GetItemByPos(slot))
            {
                outPos = (bagSlot << 8) | slot;
                return true;
            }
        }
    }
    return false;
}

Item* FindTradableConsumableByEntry(Player* bot, uint32 entry, uint32 desiredCount, Item*& exactOrSmaller)
{
    exactOrSmaller = nullptr;
    Item* larger = nullptr;
    auto inspect = [&](Item* item)
    {
        if (!item || item->GetEntry() != entry)
            return;
        ItemTemplate const* proto = item->GetTemplate();
        if (!SocialContext::IsTradableConsumable(item, proto))
            return;
        if (item->GetCount() == desiredCount)
            exactOrSmaller = item;
        else if (item->GetCount() < desiredCount && (!exactOrSmaller || item->GetCount() > exactOrSmaller->GetCount()))
            exactOrSmaller = item;
        else if (item->GetCount() > desiredCount && (!larger || item->GetCount() < larger->GetCount()))
            larger = item;
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END; ++slot)
        inspect(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));
    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END; ++bagSlot)
    {
        Bag* bag = bot->GetBagByPos(bagSlot);
        if (!bag)
            continue;
        for (uint8 slot = 0; slot < bag->GetBagSize(); ++slot)
            inspect(bag->GetItemByPos(slot));
    }
    return larger;
}

bool FindNearestPoi(Player* bot, std::string const& poi, Position& outPos)
{
    if (!bot || !bot->IsInWorld())
        return false;
    if (poi == "mailbox")
    {
        if (GameObject* mailbox = bot->FindNearestGameObjectOfType(GAMEOBJECT_TYPE_MAILBOX, LeadSearchRange))
        {
            outPos = mailbox->GetPosition();
            return true;
        }
        return false;
    }

    uint32 requiredFlag = 0;
    if (poi == "auction")
        requiredFlag = UNIT_NPC_FLAG_AUCTIONEER;
    else if (poi == "bank")
        requiredFlag = UNIT_NPC_FLAG_BANKER;
    else if (poi == "inn")
        requiredFlag = UNIT_NPC_FLAG_INNKEEPER;
    else if (poi == "flight")
        requiredFlag = UNIT_NPC_FLAG_FLIGHTMASTER;
    else if (poi == "repair")
        requiredFlag = UNIT_NPC_FLAG_REPAIR;
    else
        return false;

    std::list<Unit*> units;
    Acore::AnyUnitInObjectRangeCheck check(bot, LeadSearchRange);
    Acore::UnitListSearcher<Acore::AnyUnitInObjectRangeCheck> searcher(bot, units, check);
    Cell::VisitObjects(bot, searcher, LeadSearchRange);

    Creature* best = nullptr;
    float bestDist = LeadSearchRange + 1.0f;
    for (Unit* u : units)
    {
        Creature* cr = u ? u->ToCreature() : nullptr;
        if (!cr || !cr->IsAlive() || cr->IsHostileTo(bot) || !cr->HasNpcFlag(NPCFlags(requiredFlag)))
            continue;
        float const d = bot->GetDistance(cr);
        if (d < bestDist)
        {
            bestDist = d;
            best = cr;
        }
    }
    if (!best)
        return false;
    outPos = best->GetPosition();
    return true;
}
}  // namespace

std::string PlayerbotAI::BuildSocialContextJson(Player* player, std::string_view addressMode) const
{
    return SocialContext::BuildJson(bot, player, addressMode, _social.actionName.empty() ? _social.intent : _social.actionName);
}

bool PlayerbotAI::TryDeferTurnBeforeMove(float x, float y, float z, bool generatePath)
{
    return HumanMotion::TryDeferTurnBeforeMove(bot, this, _humanMotion, x, y, z, generatePath);
}

void PlayerbotAI::NotifySocialListenTurn(Player* speaker)
{
    HumanMotion::StartListenTurn(bot, this, _humanMotion, speaker);
}

bool PlayerbotAI::OwnsSocialTrade() const
{
    return _social.phase == SocialPhase::Trading && bot->GetTrader() &&
           bot->GetTrader()->GetGUID() == _social.recipient && bot->GetTradeData() &&
           bot->GetTradeData()->IsInitiator();
}

std::string PlayerbotAI::DescribeSocialPlan() const
{
    if (_social.intent.empty())
        return "idle, last=" + _lastSocialResult;
    constexpr char const* phases[] = {"prepare", "casting", "approach", "trade", "follow", "lead", "summon"};
    std::ostringstream out;
    out << (_social.actionName.empty() ? _social.intent : _social.actionName) << " #" << _social.requestId
        << " target=" << _social.recipient.ToString() << " phase=" << phases[static_cast<unsigned>(_social.phase)]
        << " spell=" << _social.spell << " copper=" << _social.goldCopper << " item=" << (_social.product ? _social.product : _social.itemEntry)
        << " poi=" << _social.leadPoi << " elapsedMs=" << getMSTimeDiff(_social.started, getMSTime());
    return out.str();
}

bool PlayerbotAI::FinishSocialPlan(char const* status, char const* reasonCode, std::string const& detailJson)
{
    if (OwnsSocialTrade())
        bot->TradeCancel(true);
    if (_social.moved || _social.phase == SocialPhase::Following || _social.phase == SocialPhase::Leading)
    {
        MovementGeneratorType const slotType = bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE);
        if (slotType == POINT_MOTION_TYPE || slotType == FOLLOW_MOTION_TYPE)
            bot->GetMotionMaster()->MovementExpiredOnSlot(MOTION_SLOT_ACTIVE);
    }

    std::string const actionLabel = _social.actionName.empty() ? _social.intent : _social.actionName;
    if (!_social.voluntary && _social.requestId > 0)
        RecordSocialResult(_social.requestId, bot, _social.recipient, actionLabel, status, reasonCode, detailJson,
                           _social.followupPolicy);

    _lastSocialResult = actionLabel + " #" + std::to_string(_social.requestId) + " " + status + ":" + reasonCode;
    LOG_INFO("playerbots", "[BotLife] {} {}", bot->GetGUID().ToString(), _lastSocialResult);
    HumanMotion::ClearForSocialAction(bot, _humanMotion);
    _social = {};
    _lastSocialTime = getMSTime();
    return false;
}

bool PlayerbotAI::StartSocialPlan(Player* recipient, uint32 requestId, std::string const& intent, bool voluntary)
{
    SocialActionRequest req;
    req.outboxId = requestId;
    req.voluntary = voluntary;
    if (intent == "gold")
    {
        req.action = "trade_gold";
        req.argsJson = "{\"copper\":10000}";
    }
    else if (SocialSpells::IsBuffIntent(intent))
    {
        req.action = "cast_buff";
        req.argsJson = "{\"buff\":\"" + intent + "\"}";
    }
    else if (SocialSpells::IsConjureIntent(intent))
    {
        req.action = "conjure_and_trade";
        req.argsJson = "{\"kind\":\"" + intent + "\"}";
    }
    else if (SocialSpells::IsPortalIntent(intent))
    {
        req.action = "open_portal";
        req.argsJson = "{\"city\":\"" + intent + "\"}";
    }
    else if (intent == "quest_help")
    {
        req.action = "assist_combat";
    }
    else if (intent == "cancel")
    {
        req.action = "cancel_plan";
    }
    else
    {
        req.action = intent;
    }
    return StartSocialAction(recipient, req);
}

bool PlayerbotAI::StartSocialAction(Player* recipient, SocialActionRequest const& request)
{
    auto reject = [&](char const* reasonCode, std::string const& detail = "{}") -> bool
    {
        if (!request.voluntary && request.outboxId > 0 && recipient)
            RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), request.action, "failed", reasonCode, detail,
                               request.followupPolicy);
        _lastSocialResult = request.action + " #" + std::to_string(request.outboxId) + " rejected:" + reasonCode;
        return false;
    };

    if (!recipient || !bot || !bot->IsInWorld() || !bot->GetSession() || !IsRealPlayer(recipient) ||
        !sRandomPlayerbotMgr.IsRandomBot(bot))
        return reject("ineligible_actor");

    std::string const& action = request.action;
    if (action == "stop" || action == "cancel_plan" || action == "cancel")
    {
        HumanMotion::ClearForSocialAction(bot, _humanMotion);
        if (_social.intent.empty())
        {
            bot->StopMovingOnCurrentPos();
            if (!request.voluntary && request.outboxId > 0)
                RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), action, "succeeded", "stopped", "{}",
                                   request.followupPolicy);
            return true;
        }
        if (_social.recipient != recipient->GetGUID() && !bot->IsInSameRaidWith(recipient))
            return reject("not_plan_owner");
        if (_social.voluntary)
            return reject("voluntary_plan");
        if (_social.phase == SocialPhase::Casting && bot->IsNonMeleeSpellCast(true))
            bot->InterruptNonMeleeSpells(false, _social.spell);
        FinishSocialPlan("cancelled", "cancelled_by_player");
        if (!request.voluntary && request.outboxId > 0)
            RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), action, "succeeded", "cancelled", "{}",
                               request.followupPolicy);
        return true;
    }

    if (!_social.intent.empty())
        return reject("busy_active_plan");
    if (!request.voluntary && _lastSocialTime && getMSTimeDiff(_lastSocialTime, getMSTime()) < RequestCooldownMs)
        return reject("cooldown");
    if (GetMaster() && GetMaster() != recipient)
        return reject("has_other_master");
    if (bot->GetTrader())
        return reject("bot_trading");
    if (bot->IsNonMeleeSpellCast(true))
        return reject("bot_casting");

    // Resolve normalized internal intent & parameters from action + argsJson.
    std::string intent;
    uint32 goldCopper = 0;
    uint32 itemEntry = 0;
    uint32 itemCount = 0;
    uint32 durationMs = 0;
    std::string leadPoi;
    Position leadTarget;
    bool duelAccept = false;

    if (action == "trade_gold" || action == "gold")
    {
        intent = "gold";
        if (GetMaster())
            return reject("has_master");
        if (bot->GetLevel() < 60)
            return reject("level_too_low");
        goldCopper = ExtractJsonUInt(request.argsJson, "copper", GOLD);
        if (goldCopper < MinSingleGoldGift)
            return reject("gold_below_min");
        if (goldCopper > MaxSingleGoldGift)
            return reject("gold_cap_exceeded");
        uint32 const balance = bot->GetMoney();
        if (balance < MinGoldReserve + goldCopper)
            return reject("insufficient_gold");
        if (goldCopper > balance / 4)
            return reject("gold_ratio_exceeded");
        if (!sPlayerbotAIConfig.EnableRandomBotTrading)
            return reject("trade_disabled");
        if (recipient->GetTrader())
            return reject("target_trading");
    }
    else if (action == "trade_item")
    {
        intent = "trade_item";
        if (!sPlayerbotAIConfig.EnableRandomBotTrading)
            return reject("trade_disabled");
        if (recipient->GetTrader())
            return reject("target_trading");
        itemEntry = ExtractJsonUInt(request.argsJson, "item_entry", 0);
        itemCount = ExtractJsonUInt(request.argsJson, "count", 1);
        if (!itemEntry || itemCount == 0 || itemCount > MaxSingleItemGift)
            return reject("item_disallowed");
        Item* exactOrSmaller = nullptr;
        Item* larger = FindTradableConsumableByEntry(bot, itemEntry, itemCount, exactOrSmaller);
        if (!exactOrSmaller && !larger)
            return reject("item_unavailable");
    }
    else if (action == "cast_buff")
    {
        intent = ExtractJsonString(request.argsJson, "buff");
        if (!SocialSpells::IsBuffIntent(intent))
            return reject("unknown_buff");
    }
    else if (action == "heal" || action == "resurrect")
    {
        intent = action;
    }
    else if (action == "conjure_and_trade")
    {
        intent = ExtractJsonString(request.argsJson, "kind");
        if (!SocialSpells::IsConjureIntent(intent))
            return reject("unknown_conjure");
        if (!sPlayerbotAIConfig.EnableRandomBotTrading)
            return reject("trade_disabled");
        if (recipient->GetTrader())
            return reject("target_trading");
    }
    else if (action == "open_portal")
    {
        std::string const city = ExtractJsonString(request.argsJson, "city");
        intent = SocialSpells::NormalizePortalCity(city);
        if (intent.empty())
            return reject("unknown_portal");
    }
    else if (action == "summon_player")
    {
        intent = "summon_player";
    }
    else if (action == "assist_combat" || action == "quest_help")
    {
        intent = "quest_help";
    }
    else if (action == "come_here")
    {
        intent = "come_here";
    }
    else if (action == "follow")
    {
        intent = "follow";
        uint32 const sec = std::clamp(ExtractJsonUInt(request.argsJson, "duration_sec", 60), MinFollowSec, MaxFollowSec);
        durationMs = sec * 1000;
    }
    else if (action == "lead_to")
    {
        intent = "lead_to";
        leadPoi = ExtractJsonString(request.argsJson, "poi");
        if (!FindNearestPoi(bot, leadPoi, leadTarget))
            return reject("poi_not_found", "{\"poi\":\"" + JsonEscape(leadPoi) + "\"}");
        durationMs = LeadTimeoutMs;
    }
    else if (action == "duel_request")
    {
        intent = "duel_request";
    }
    else if (action == "duel_respond")
    {
        intent = "duel_respond";
        duelAccept = ExtractJsonBool(request.argsJson, "accept", false);
    }
    else
    {
        return reject("unsupported_action");
    }

    char const* meetReason = "unavailable";
    if (!CanMeet(bot, recipient, intent, &meetReason))
        return reject(meetReason);

    // Immediate non-plan actions: duel_request and duel_respond.
    if (intent == "duel_request")
    {
        if (!SocialContext::CanDuelHere(bot) || !SocialContext::CanDuelHere(recipient))
            return reject("duel_prohibited_zone");
        if (bot->duel || recipient->duel)
            return reject("already_dueling");
        if (bot->GetHealthPct() < 70.0f)
            return reject("bot_low_health");
        bot->StopMovingOnCurrentPos();
        bot->SetFacingToObject(recipient);
        if (bot->CastSpell(recipient, SocialSpells::SPELL_DUEL, false) != SPELL_CAST_OK)
            return reject("duel_cast_failed");
        HumanMotion::ClearForSocialAction(bot, _humanMotion);
        _lastSocialDuelOutboxId = request.outboxId;
        _lastSocialDuelOpponent = recipient->GetGUID();
        _lastSocialDuelFollowup = request.followupPolicy;
        _lastSocialDuelStarted = getMSTime();
        _lastSocialTime = getMSTime();
        RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), action, "succeeded", "duel_challenged", "{}",
                           request.followupPolicy);
        return true;
    }

    if (intent == "duel_respond")
    {
        if (!bot->duel || bot->duel->Opponent != recipient || bot->duel->Initiator != recipient ||
            bot->duel->State != DUEL_STATE_CHALLENGED)
            return reject("no_duel_challenge");
        ObjectGuid const flagGuid = recipient->GetGuidValue(PLAYER_DUEL_ARBITER);
        if (duelAccept)
        {
            if (!SocialContext::CanDuelHere(bot) || !SocialContext::CanDuelHere(recipient))
                return reject("duel_prohibited_zone");
            WorldPacket pkt(CMSG_DUEL_ACCEPTED, 8);
            pkt << flagGuid;
            bot->GetSession()->HandleDuelAcceptedOpcode(pkt);
            if (!bot->duel || bot->duel->State != DUEL_STATE_COUNTDOWN)
                return reject("duel_accept_failed");
            HumanMotion::ClearForSocialAction(bot, _humanMotion);
            ResetStrategies();
            _lastSocialDuelOutboxId = request.outboxId;
            _lastSocialDuelOpponent = recipient->GetGUID();
            _lastSocialDuelFollowup = request.followupPolicy;
            _lastSocialDuelStarted = getMSTime();
            _lastSocialTime = getMSTime();
            RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), action, "succeeded", "duel_accepted", "{}",
                               request.followupPolicy);
            return true;
        }
        WorldPacket pkt(CMSG_DUEL_CANCELLED, 8);
        pkt << flagGuid;
        bot->GetSession()->HandleDuelCancelledOpcode(pkt);
        _lastSocialTime = getMSTime();
        RecordSocialResult(request.outboxId, bot, recipient->GetGUID(), action, "succeeded", "duel_declined", "{}",
                           request.followupPolicy);
        return true;
    }

    uint32 const spell = SocialSpells::Select(bot, recipient, intent);
    bool const needsSpell = SocialSpells::IsBuffIntent(intent) || intent == "heal" || intent == "resurrect" ||
                            SocialSpells::IsConjureIntent(intent) || SocialSpells::IsPortalIntent(intent) ||
                            intent == "summon_player";
    if (needsSpell && !spell)
        return reject("spell_unavailable");

    uint32 const product = SocialSpells::Product(spell);
    if (intent == "healthstone" && product && !bot->HasItemCount(product) &&
        !bot->HasItemCount(SocialSpells::ITEM_SOUL_SHARD, 1))
        return reject("no_reagent");

    if (SocialSpells::IsPortalIntent(intent))
    {
        if (!bot->HasItemCount(SocialSpells::ITEM_PORTAL_RUNE, 1))
            return reject("no_reagent");
        if (!bot->IsInSameRaidWith(recipient))
            return reject("not_in_group");
    }

    if (intent == "summon_player")
    {
        if (!bot->IsInSameRaidWith(recipient))
            return reject("not_in_group");
        if (!bot->HasItemCount(SocialSpells::ITEM_SOUL_SHARD, 1))
            return reject("no_reagent");
        if (SocialContext::CountNearbySummonHelpers(bot, recipient) < 2)
            return reject("summon_no_helpers");
    }

    if (intent == "heal" && recipient->IsFullHealth())
        return reject("full_health");
    if (intent == "resurrect" && recipient->isResurrectRequested())
        return reject("resurrect_already_pending");
    if (SocialSpells::IsBuffIntent(intent) && recipient->GetAuraOfRankedSpell(spell))
        return reject("already_buffed");

    ObjectGuid assistEnemyGuid;
    if (intent == "quest_help")
    {
        Unit* selected = recipient->GetSelectedUnit();
        Creature* enemy = selected ? selected->ToCreature() : nullptr;
        if (!SocialContext::CanAssistEnemy(bot, recipient, enemy))
            return reject("assist_ineligible");
        assistEnemyGuid = enemy->GetGUID();
    }

    HumanMotion::ClearForSocialAction(bot, _humanMotion);
    _social = {};
    _social.intent = intent;
    _social.actionName = action;
    _social.followupPolicy = request.followupPolicy;
    _social.recipient = recipient->GetGUID();
    _social.enemy = assistEnemyGuid;
    _social.requestId = request.outboxId;
    _social.started = getMSTime();
    _social.spell = spell;
    _social.product = product;
    _social.goldCopper = goldCopper;
    _social.itemEntry = itemEntry;
    _social.itemCount = itemCount;
    _social.durationMs = durationMs;
    _social.leadPoi = leadPoi;
    _social.leadTarget = leadTarget;
    _social.voluntary = request.voluntary;

    if (intent == "come_here")
        _social.phase = SocialPhase::Approach;
    else if (intent == "follow")
        _social.phase = SocialPhase::Following;
    else if (intent == "lead_to")
        _social.phase = SocialPhase::Leading;
    else
        _social.phase = SocialPhase::Prepare;

    bot->StopMovingOnCurrentPos();
    bot->SetFacingToObject(recipient);
    return true;
}

void PlayerbotAI::NotifySocialDuelEnd(Player* opponent, bool botWon, bool fled)
{
    if (!opponent || !_lastSocialDuelOpponent || opponent->GetGUID() != _lastSocialDuelOpponent)
        return;
    if (_lastSocialDuelStarted && getMSTimeDiff(_lastSocialDuelStarted, getMSTime()) > DuelMemoryTtlMs)
    {
        _lastSocialDuelOpponent.Clear();
        _lastSocialDuelOutboxId = 0;
        return;
    }

    char const* reason = fled ? "duel_fled" : (botWon ? "duel_won" : "duel_lost");
    RecordSocialResult(_lastSocialDuelOutboxId, bot, opponent->GetGUID(), "duel_end", "succeeded", reason,
                       std::string("{\"bot_won\":") + (botWon ? "true" : "false") + "}", _lastSocialDuelFollowup);
    _lastSocialResult = std::string("duel_end ") + reason;
    _lastSocialDuelOpponent.Clear();
    _lastSocialDuelOutboxId = 0;
}

bool PlayerbotAI::UpdateSocialPlan(uint32 elapsed)
{
    if (bot->IsInCombat())
        return FinishSocialPlan("failed", "bot_in_combat");
    if (_social.nextCheckMs > elapsed)
    {
        _social.nextCheckMs -= elapsed;
        return true;
    }
    _social.nextCheckMs = SocialCheckMs;

    Player* recipient = ObjectAccessor::GetPlayer(*bot, _social.recipient);
    uint32 const timeoutMs = _social.durationMs ? _social.durationMs : PlanTimeoutMs;
    if (getMSTimeDiff(_social.started, getMSTime()) >= timeoutMs)
    {
        if (_social.phase == SocialPhase::Following)
            return FinishSocialPlan("succeeded", "follow_completed");
        return FinishSocialPlan("expired", "timeout");
    }

    char const* meetReason = "interrupted";
    if (!CanMeet(bot, recipient, _social.intent, &meetReason) || !IsRealPlayer(recipient) ||
        (GetMaster() && GetMaster() != recipient))
        return FinishSocialPlan("failed", meetReason);
    if (_social.intent == "gold" && GetMaster())
        return FinishSocialPlan("failed", "has_master");

    if (_social.phase == SocialPhase::Following || _social.phase == SocialPhase::Leading ||
        (_social.intent == "come_here" && _social.phase == SocialPhase::Approach))
        return UpdateSocialMovement(recipient);

    if (_social.phase == SocialPhase::Trading || _social.phase == SocialPhase::Approach)
        return UpdateSocialTrade(recipient);

    if (_social.phase == SocialPhase::Summoning)
        return UpdateSocialSummon(recipient);

    if (bot->GetTrader())
        return FinishSocialPlan("failed", "bot_trading");

    if (_social.phase == SocialPhase::Casting)
        return bot->IsNonMeleeSpellCast(true) || VerifySocialCast(recipient);

    if (_social.intent == "quest_help")
    {
        Creature* enemy = ObjectAccessor::GetCreature(*bot, _social.enemy);
        if (!SocialContext::CanAssistEnemy(bot, recipient, enemy) || !bot->Attack(enemy, true))
            return FinishSocialPlan("failed", "target_lost");
        bot->GetMotionMaster()->MoveChase(enemy);
        return FinishSocialPlan("succeeded", "assisting");
    }

    if (_social.intent == "gold" || _social.intent == "trade_item" ||
        (_social.product && bot->HasItemCount(_social.product)))
    {
        _social.phase = SocialPhase::Approach;
        return UpdateSocialTrade(recipient);
    }

    if (!_social.spell || !bot->HasSpell(_social.spell) ||
        (SocialSpells::IsPortalIntent(_social.intent) && !bot->IsInSameRaidWith(recipient)))
        return FinishSocialPlan("failed", "spell_unavailable");

    _social.before = recipient->GetHealth();
    Unit* target = (_social.product || SocialSpells::IsPortalIntent(_social.intent) || _social.intent == "summon_player")
                       ? static_cast<Unit*>(bot)
                       : static_cast<Unit*>(recipient);
    if (bot->CastSpell(target, _social.spell, false) != SPELL_CAST_OK)
        return FinishSocialPlan("failed", "cast_failed");
    _social.phase = _social.intent == "summon_player" ? SocialPhase::Summoning : SocialPhase::Casting;
    return true;
}

bool PlayerbotAI::UpdateSocialMovement(Player* recipient)
{
    if (_social.intent == "come_here")
    {
        if (bot->IsWithinDistInMap(recipient, ComeHereStopRange, false))
        {
            bot->StopMovingOnCurrentPos();
            bot->SetFacingToObject(recipient);
            return FinishSocialPlan("succeeded", "arrived");
        }
        if (!_social.moved || !bot->isMoving())
        {
            _social.moved = true;
            bot->GetMotionMaster()->MovePoint(ApproachPoint, recipient->GetPosition(), FORCED_MOVEMENT_NONE, 0.0f, true,
                                              false);
        }
        return true;
    }

    if (_social.phase == SocialPhase::Following)
    {
        if (!_social.moved)
        {
            _social.moved = true;
            bot->GetMotionMaster()->MoveFollow(recipient, 3.0f, float(M_PI));
        }
        return true;
    }

    // Leading to a verified same-map POI
    if (bot->GetDistance(_social.leadTarget) <= LeadArriveRange)
    {
        bot->StopMovingOnCurrentPos();
        bot->SetFacingToObject(recipient);
        return FinishSocialPlan("succeeded", "lead_arrived", "{\"poi\":\"" + JsonEscape(_social.leadPoi) + "\"}");
    }

    float const distToPlayer = bot->GetDistance(recipient);
    if (distToPlayer > LeadWaitRange)
    {
        if (!_social.waiting)
        {
            _social.waiting = true;
            _social.waitSince = getMSTime();
            bot->StopMovingOnCurrentPos();
            bot->SetFacingToObject(recipient);
        }
        else if (getMSTimeDiff(_social.waitSince, getMSTime()) >= LeadWaitTimeoutMs)
        {
            return FinishSocialPlan("failed", "player_fell_behind", "{\"poi\":\"" + JsonEscape(_social.leadPoi) + "\"}");
        }
        return true;
    }

    if (_social.waiting || !_social.moved)
    {
        _social.waiting = false;
        _social.moved = true;
        bot->GetMotionMaster()->MovePoint(LeadPoint, _social.leadTarget, FORCED_MOVEMENT_NONE, 0.0f, true, false);
    }
    return true;
}

bool PlayerbotAI::UpdateSocialSummon(Player* recipient)
{
    if (!bot->IsInSameRaidWith(recipient))
        return FinishSocialPlan("failed", "not_in_group");

    if (!_social.summonAssisted)
    {
        if (GameObject* ritual = bot->FindNearestGameObjectOfType(GAMEOBJECT_TYPE_SUMMONING_RITUAL, 10.0f))
        {
            if (ritual->GetOwnerGUID() == bot->GetGUID() && bot->GetCurrentSpell(CURRENT_CHANNELED_SPELL))
            {
                Group* group = bot->GetGroup();
                uint32 assisted = 0;
                if (group)
                {
                    for (GroupReference* itr = group->GetFirstMember(); itr != nullptr && assisted < 2; itr = itr->next())
                    {
                        Player* member = itr->GetSource();
                        if (!member || member == bot || member == recipient || !member->IsInWorld() ||
                            !member->IsAlive() || member->IsInCombat() || !sRandomPlayerbotMgr.IsRandomBot(member))
                            continue;
                        if (bot->IsWithinDistInMap(member, 25.0f))
                        {
                            ritual->Use(member);
                            ++assisted;
                        }
                    }
                }
                _social.summonAssisted = true;
                if (assisted >= 2 && recipient->IsInWorld() && recipient->IsAlive() && bot->IsInSameRaidWith(recipient))
                    return FinishSocialPlan("succeeded", "summon_portal_ready");
            }
        }
    }

    if (!bot->IsNonMeleeSpellCast(true))
    {
        if (_social.summonAssisted)
            return FinishSocialPlan("succeeded", "summon_portal_open");
        return FinishSocialPlan("failed", "summon_failed");
    }
    return true;
}

bool PlayerbotAI::VerifySocialCast(Player* recipient)
{
    if (_social.product)
    {
        if (!bot->HasItemCount(_social.product))
            return FinishSocialPlan("failed", "conjure_failed");
        _social.phase = SocialPhase::Approach;
        return UpdateSocialTrade(recipient);
    }
    if (SocialSpells::IsPortalIntent(_social.intent))
    {
        std::string const detail = "{\"portal\":\"" + JsonEscape(_social.intent) + "\"}";
        if (bot->GetGameObject(_social.spell))
            return FinishSocialPlan("succeeded", "portal_open", detail);
        if (SpellInfo const* info = sSpellMgr->GetSpellInfo(_social.spell))
        {
            for (SpellEffectInfo const& effect : info->Effects)
            {
                if (effect.MiscValue <= 0)
                    continue;
                GameObject* portal = bot->FindNearestGameObject(effect.MiscValue, 10.0f, true);
                if (portal && portal->GetOwnerGUID() == bot->GetGUID() && portal->GetSpellId() == _social.spell)
                    return FinishSocialPlan("succeeded", "portal_open", detail);
            }
        }
        return FinishSocialPlan("failed", "portal_unconfirmed", detail);
    }
    if (_social.intent == "resurrect")
        return recipient->isResurrectRequestedBy(bot->GetGUID()) ? FinishSocialPlan("succeeded", "resurrection_sent")
                                                                 : FinishSocialPlan("failed", "unconfirmed");
    if (_social.intent == "heal")
        return recipient->GetHealth() > _social.before ? FinishSocialPlan("succeeded", "health_increased")
                                                       : FinishSocialPlan("failed", "unconfirmed");
    return recipient->GetAuraOfRankedSpell(_social.spell, bot->GetGUID())
               ? FinishSocialPlan("succeeded", "buffed", "{\"buff\":\"" + JsonEscape(_social.intent) + "\"}")
               : FinishSocialPlan("failed", "unconfirmed");
}

bool PlayerbotAI::UpdateSocialTrade(Player* recipient)
{
    bool const isGold = _social.intent == "gold";
    bool const isCustomItem = _social.intent == "trade_item";
    uint32 const targetEntry = isCustomItem ? _social.itemEntry : _social.product;

    if (!sPlayerbotAIConfig.EnableRandomBotTrading || (!isGold && !targetEntry))
        return FinishSocialPlan("failed", "trade_disabled");

    if (_social.phase == SocialPhase::Approach)
    {
        if (bot->GetTrader() || recipient->GetTrader())
            return FinishSocialPlan("failed", "target_trading");
        // Both gold gifts and item gifts auto-approach within 30 yd to native TRADE_DISTANCE.
        if (!bot->IsWithinDistInMap(recipient, TRADE_DISTANCE, false))
        {
            if (!_social.moved || !bot->isMoving())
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

        if (!isGold)
        {
            Item* item = nullptr;
            if (isCustomItem)
            {
                Item* exactOrSmaller = nullptr;
                Item* larger = FindTradableConsumableByEntry(bot, targetEntry, _social.itemCount, exactOrSmaller);
                if (exactOrSmaller && exactOrSmaller->GetCount() == _social.itemCount)
                {
                    item = exactOrSmaller;
                }
                else if (larger)
                {
                    uint16 dstPos = 0;
                    if (FindEmptyBagSlot(bot, dstPos))
                    {
                        uint16 const srcPos = (static_cast<uint16>(larger->GetBagSlot()) << 8) | larger->GetSlot();
                        bot->SplitItem(srcPos, dstPos, _social.itemCount);
                        item = bot->GetItemByPos(dstPos);
                    }
                    else if (exactOrSmaller)
                    {
                        item = exactOrSmaller;
                    }
                    else
                    {
                        return FinishSocialPlan("failed", "bag_full_for_split");
                    }
                }
                else
                {
                    item = exactOrSmaller;
                }
                if (!item || !SocialContext::IsTradableConsumable(item, item->GetTemplate()))
                    return FinishSocialPlan("failed", "item_unavailable");
            }
            else
            {
                item = bot->GetItemByEntry(targetEntry);
                if (!item || !item->CanBeTraded(false, true) || item->IsInTrade())
                    return FinishSocialPlan("failed", "item_unavailable");
            }
            _social.item = item->GetGUID();
        }

        WorldPacket initiate(CMSG_INITIATE_TRADE, 8);
        initiate << _social.recipient;
        bot->GetSession()->HandleInitiateTradeOpcode(initiate);
        _social.phase = SocialPhase::Trading;
        if (!OwnsSocialTrade())
            return FinishSocialPlan("failed", "trade_failed");
        return true;
    }

    if (!OwnsSocialTrade() || recipient->GetTrader() != bot)
        return FinishSocialPlan("cancelled", "trade_cancelled");

    TradeData* offer = bot->GetTradeData();
    if (!offer->IsWindowOpen())
        return true;

    TradeData* other = recipient->GetTradeData();
    Item* item = isGold ? nullptr : bot->GetItemByGuid(_social.item);
    if ((!isGold && (!item || item->GetEntry() != targetEntry)) || !other || other->GetTrader() != bot ||
        other->GetMoney() || HasItemsOrSpell(other) || HasItemsOrSpell(offer, _social.offered ? item : nullptr))
        return FinishSocialPlan("failed", "trade_tampered");

    if (!_social.offered)
    {
        if (offer->GetMoney())
            return FinishSocialPlan("failed", "unexpected_money");
        if (isGold)
        {
            if (bot->GetMoney() < MinGoldReserve + _social.goldCopper)
                return FinishSocialPlan("failed", "insufficient_gold");
            WorldPacket payment(CMSG_SET_TRADE_GOLD, 4);
            payment << _social.goldCopper;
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

    if (offer->GetMoney() != (isGold ? _social.goldCopper : 0u))
        return FinishSocialPlan("failed", "offer_changed");
    if (!other->IsAccepted())
        return true;

    uint32 const before = isGold ? recipient->GetMoney() : recipient->GetItemCount(targetEntry);
    uint32 const amount = isGold ? _social.goldCopper : item->GetCount();
    WorldPacket accept(CMSG_ACCEPT_TRADE, 4);
    accept << other->GetServerStateIndex();
    bot->GetSession()->HandleAcceptTradeOpcode(accept);
    uint32 const after = isGold ? recipient->GetMoney() : recipient->GetItemCount(targetEntry);
    if (bot->GetTradeData() || after != before + amount)
        return FinishSocialPlan("failed", "trade_unconfirmed");

    if (isGold)
        return FinishSocialPlan("succeeded", "delivered", "{\"copper\":" + std::to_string(amount) + "}");
    return FinishSocialPlan(
        "succeeded", "delivered",
        "{\"item_entry\":" + std::to_string(targetEntry) + ",\"count\":" + std::to_string(amount) + "}");
}
