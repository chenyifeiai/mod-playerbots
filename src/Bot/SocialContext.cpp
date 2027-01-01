/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "SocialContext.h"

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <unordered_set>
#include <vector>

#include "Bag.h"
#include "Creature.h"
#include "DBCEnums.h"
#include "DBCStores.h"
#include "Group.h"
#include "Item.h"
#include "ItemTemplate.h"
#include "JsonUtils.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "SocialSpells.h"

namespace
{
constexpr std::size_t MAX_SNAPSHOT_CONSUMABLES = 6;

char const* ConsumableSubclassName(uint32 subClass)
{
    switch (subClass)
    {
        case ITEM_SUBCLASS_POTION:
            return "potion";
        case ITEM_SUBCLASS_ELIXIR:
            return "elixir";
        case ITEM_SUBCLASS_FLASK:
            return "flask";
        case ITEM_SUBCLASS_SCROLL:
            return "scroll";
        case ITEM_SUBCLASS_FOOD:
            return "food";
        case ITEM_SUBCLASS_BANDAGE:
            return "bandage";
        case ITEM_SUBCLASS_CONSUMABLE:
        case ITEM_SUBCLASS_CONSUMABLE_OTHER:
            return "consumable";
        default:
            return nullptr;
    }
}

void WriteStringArray(std::ostringstream& out, std::vector<std::string> const& items)
{
    out << '[';
    for (std::size_t i = 0; i < items.size(); ++i)
    {
        if (i)
            out << ',';
        out << '"' << JsonEscape(items[i]) << '"';
    }
    out << ']';
}
}  // namespace

namespace SocialContext
{
bool CanDuelHere(Player const* bot)
{
    if (!bot || !bot->IsInWorld() || !bot->IsAlive() || bot->InBattleground() || bot->IsInFlight())
        return false;
    if (Map const* map = bot->GetMap(); !map || map->Instanceable())
        return false;
    if (sPlayerbotAIConfig.IsInPvpProhibitedZone(bot->GetZoneId()))
        return false;
    AreaTableEntry const* area = sAreaTableStore.LookupEntry(bot->GetAreaId());
    if (area && !(area->flags & AREA_FLAG_ALLOW_DUELS))
        return false;
    return true;
}

bool IsTradableConsumable(Item const* item, ItemTemplate const* proto)
{
    if (!item || !proto || item->IsInTrade() || !item->CanBeTraded(false, true))
        return false;
    if (proto->Class != ITEM_CLASS_CONSUMABLE)
        return false;
    if (!ConsumableSubclassName(proto->SubClass))
        return false;
    // Exclude epic/legendary/quest/unique items as defense-in-depth.
    if (proto->Quality >= ITEM_QUALITY_EPIC || proto->StartQuest != 0 || proto->MaxCount == 1)
        return false;
    return true;
}

bool CanAssistEnemy(Player* bot, Player* recipient, Creature* enemy)
{
    if (!bot || !recipient || !enemy)
        return false;
    if (!enemy->IsAlive() || enemy->IsControlledByPlayer() || !enemy->isTappedBy(recipient) ||
        !enemy->IsInCombatWith(recipient) || !bot->IsValidAttackTarget(enemy) ||
        !bot->IsWithinDistInMap(enemy, SOCIAL_ASSIST_RANGE) || !bot->IsWithinLOSInMap(enemy))
        return false;
    if (enemy->GetLevel() > bot->GetLevel() + 3)
        return false;
    // Anti-powerleveling bound: prevent high-level random bots from carrying lowbies endlessly.
    if (bot->GetLevel() > recipient->GetLevel() + MAX_ASSIST_LEVEL_GAP)
        return false;
    return true;
}

uint32 CountNearbySummonHelpers(Player* bot, Player* recipient)
{
    if (!bot || !recipient || !bot->IsInSameRaidWith(recipient))
        return 0;
    Group* group = bot->GetGroup();
    if (!group)
        return 0;

    uint32 helpers = 0;
    for (GroupReference* itr = group->GetFirstMember(); itr != nullptr; itr = itr->next())
    {
        Player* member = itr->GetSource();
        if (!member || member == bot || member == recipient || !member->IsInWorld() || !member->IsAlive() ||
            member->IsInCombat() || member->IsBeingTeleported())
            continue;
        if (bot->IsWithinDistInMap(member, 25.0f))
            ++helpers;
    }
    return helpers;
}

std::string BuildJson(Player* bot, Player* player, std::string_view addressMode, std::string_view activePlan)
{
    if (!bot || !player)
        return "{}";

    bool const sameMap = bot->IsInWorld() && player->IsInWorld() && bot->GetMapId() == player->GetMapId() &&
                         bot->GetInstanceId() == player->GetInstanceId();
    float const dist = sameMap ? bot->GetDistance(player) : -1.0f;
    bool const inLos = sameMap && dist <= 60.0f && bot->IsWithinLOSInMap(player);

    PlayerbotAI* botAi = GET_PLAYERBOT_AI(bot);
    bool const hasMaster = botAi && botAi->GetMaster() != nullptr;

    std::vector<std::string> const buffs = SocialSpells::CollectAvailableBuffs(bot, player);
    std::vector<std::string> const portals = SocialSpells::CollectAvailablePortals(bot, player);
    std::vector<std::string> const conjures = SocialSpells::CollectAvailableConjures(bot, player);
    bool const canHeal = SocialSpells::Select(bot, player, "heal") != 0;
    bool const canResurrect = SocialSpells::Select(bot, player, "resurrect") != 0;
    bool const hasPortalRune = bot->HasItemCount(SocialSpells::ITEM_PORTAL_RUNE, 1);
    bool const hasSoulShard = bot->HasItemCount(SocialSpells::ITEM_SOUL_SHARD, 1);
    bool const hasSummonSpell = SocialSpells::Select(bot, player, "summon") != 0;
    uint32 const summonHelpers = hasSummonSpell && hasSoulShard ? CountNearbySummonHelpers(bot, player) : 0;
    bool const summonReady = hasSummonSpell && hasSoulShard && bot->IsInSameRaidWith(player) && summonHelpers >= 2;
    bool const canDuelHere = CanDuelHere(bot) && CanDuelHere(player) && sameMap && dist <= 30.0f;

    struct ConsumableSnap
    {
        uint32 entry;
        uint32 count;
        char const* subclass;
    };
    std::vector<ConsumableSnap> consumables;
    std::unordered_set<uint32> seenEntries;

    auto collectSlot = [&](Item* item)
    {
        if (!item || consumables.size() >= MAX_SNAPSHOT_CONSUMABLES)
            return;
        ItemTemplate const* proto = item->GetTemplate();
        if (!IsTradableConsumable(item, proto))
            return;
        if (!seenEntries.insert(proto->ItemId).second)
            return;
        consumables.push_back({proto->ItemId, bot->GetItemCount(proto->ItemId, false), ConsumableSubclassName(proto->SubClass)});
    };

    for (uint8 slot = INVENTORY_SLOT_ITEM_START; slot < INVENTORY_SLOT_ITEM_END && consumables.size() < MAX_SNAPSHOT_CONSUMABLES; ++slot)
        collectSlot(bot->GetItemByPos(INVENTORY_SLOT_BAG_0, slot));

    for (uint8 bagSlot = INVENTORY_SLOT_BAG_START; bagSlot < INVENTORY_SLOT_BAG_END && consumables.size() < MAX_SNAPSHOT_CONSUMABLES; ++bagSlot)
    {
        Bag* bag = bot->GetBagByPos(bagSlot);
        if (!bag)
            continue;
        for (uint8 slot = 0; slot < bag->GetBagSize() && consumables.size() < MAX_SNAPSHOT_CONSUMABLES; ++slot)
            collectSlot(bag->GetItemByPos(slot));
    }

    Unit* selected = player->GetSelectedUnit();
    Creature* selectedCreature = selected ? selected->ToCreature() : nullptr;
    bool const assistable = sameMap && CanAssistEnemy(bot, player, selectedCreature);
    int32 const enemyLevelDiff = assistable ? static_cast<int32>(selectedCreature->GetLevel()) - static_cast<int32>(bot->GetLevel()) : 0;
    float const rawHpPct = player->GetHealthPct();
    uint32 const hpPct = static_cast<uint32>(std::clamp(std::isfinite(rawHpPct) ? std::round(rawHpPct) : 0.0f, 0.0f, 100.0f));

    std::ostringstream out;
    out << std::fixed << std::setprecision(1);
    out << "{\"capture\":{\"address_mode\":\"" << JsonEscape(std::string(addressMode)) << "\"},"
        << "\"bot\":{"
        << "\"money_copper\":" << bot->GetMoney() << ','
        << "\"same_map\":" << (sameMap ? "true" : "false") << ','
        << "\"distance_yd\":" << dist << ','
        << "\"in_los\":" << (inLos ? "true" : "false") << ','
        << "\"in_bg\":" << (bot->InBattleground() ? "true" : "false") << ','
        << "\"has_master\":" << (hasMaster ? "true" : "false") << ','
        << "\"active_plan\":\"" << JsonEscape(std::string(activePlan)) << "\","
        << "\"can_duel_here\":" << (canDuelHere ? "true" : "false") << ','
        << "\"capabilities\":{"
        << "\"buffs\":";
    WriteStringArray(out, buffs);
    out << ",\"heal\":" << (canHeal ? "true" : "false")
        << ",\"resurrect\":" << (canResurrect ? "true" : "false")
        << ",\"conjure\":";
    WriteStringArray(out, conjures);
    out << ",\"portals\":";
    WriteStringArray(out, portals);
    out << ",\"has_portal_rune\":" << (hasPortalRune ? "true" : "false")
        << ",\"has_soul_shard\":" << (hasSoulShard ? "true" : "false")
        << ",\"summon_helpers\":" << summonHelpers
        << ",\"summon_ready\":" << (summonReady ? "true" : "false")
        << "},\"tradable_consumables\":[";

    for (std::size_t i = 0; i < consumables.size(); ++i)
    {
        if (i)
            out << ',';
        out << "{\"entry\":" << consumables[i].entry
            << ",\"count\":" << consumables[i].count
            << ",\"subclass\":\"" << consumables[i].subclass << "\"}";
    }

    out << "]},\"player\":{"
        << "\"alive\":" << (player->IsAlive() ? "true" : "false") << ','
        << "\"hp_pct\":" << hpPct << ','
        << "\"in_combat\":" << (player->IsInCombat() ? "true" : "false") << ','
        << "\"in_group\":" << (player->GetGroup() != nullptr ? "true" : "false") << ','
        << "\"same_group\":" << (bot->IsInSameRaidWith(player) ? "true" : "false") << ','
        << "\"assistable_enemy\":{\"available\":" << (assistable ? "true" : "false")
        << ",\"level_diff\":" << enemyLevelDiff << "}}}";

    return out.str();
}
}  // namespace SocialContext
