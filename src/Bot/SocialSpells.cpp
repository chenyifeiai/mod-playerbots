/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "SocialSpells.h"

#include <array>
#include <cstddef>

#include "ItemTemplate.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "SharedDefines.h"
#include "SpellInfo.h"
#include "SpellMgr.h"

namespace
{
constexpr uint32 SPELL_ARCANE_INTELLECT = 1459;
constexpr uint32 SPELL_POWER_WORD_FORTITUDE = 1243;
constexpr uint32 SPELL_DIVINE_SPIRIT = 14752;
constexpr uint32 SPELL_MARK_OF_THE_WILD = 1126;
constexpr uint32 SPELL_THORNS = 467;
constexpr uint32 SPELL_BLESSING_OF_KINGS = 20217;
constexpr uint32 SPELL_BLESSING_OF_MIGHT = 19740;
constexpr uint32 SPELL_BLESSING_OF_WISDOM = 19742;
constexpr uint32 SPELL_WATER_WALKING = 546;
constexpr uint32 SPELL_UNENDING_BREATH = 5697;

constexpr uint32 SPELL_FLASH_HEAL = 2061;
constexpr uint32 SPELL_GREATER_HEAL = 2060;
constexpr uint32 SPELL_LESSER_HEAL = 2050;
constexpr uint32 SPELL_HOLY_LIGHT = 635;
constexpr uint32 SPELL_HEALING_WAVE = 331;
constexpr uint32 SPELL_HEALING_TOUCH = 5185;

constexpr uint32 SPELL_RESURRECTION = 2006;
constexpr uint32 SPELL_REDEMPTION = 7328;
constexpr uint32 SPELL_ANCESTRAL_SPIRIT = 2008;
constexpr uint32 SPELL_REVIVE = 50769;

constexpr uint32 SPELL_CONJURE_WATER = 5504;
constexpr uint32 SPELL_CONJURE_FOOD = 587;
constexpr uint32 SPELL_CREATE_HEALTHSTONE = 6201;

// All 12 WotLK 3.3.5 capital portals
constexpr uint32 SPELL_PORTAL_ORGRIMMAR = 11417;
constexpr uint32 SPELL_PORTAL_UNDERCITY = 11418;
constexpr uint32 SPELL_PORTAL_THUNDER_BLUFF = 11420;
constexpr uint32 SPELL_PORTAL_SILVERMOON = 32267;
constexpr uint32 SPELL_PORTAL_STONARD = 49361;

constexpr uint32 SPELL_PORTAL_STORMWIND = 10059;
constexpr uint32 SPELL_PORTAL_IRONFORGE = 11416;
constexpr uint32 SPELL_PORTAL_DARNASSUS = 11419;
constexpr uint32 SPELL_PORTAL_EXODAR = 32266;
constexpr uint32 SPELL_PORTAL_THERAMORE = 49360;

constexpr uint32 SPELL_PORTAL_SHATTRATH_ALLIANCE = 33691;
constexpr uint32 SPELL_PORTAL_SHATTRATH_HORDE = 35717;
constexpr uint32 SPELL_PORTAL_DALARAN = 53142;

constexpr uint32 MAX_SPELL_CHAIN_STEPS = 32;

constexpr std::array<uint32, 6> HEAL_BASE_SPELLS = {
    SPELL_FLASH_HEAL, SPELL_GREATER_HEAL, SPELL_LESSER_HEAL, SPELL_HOLY_LIGHT, SPELL_HEALING_WAVE, SPELL_HEALING_TOUCH,
};

constexpr std::array<uint32, 4> RESURRECT_BASE_SPELLS = {
    SPELL_RESURRECTION,
    SPELL_REDEMPTION,
    SPELL_ANCESTRAL_SPIRIT,
    SPELL_REVIVE,
};

struct BuffDef
{
    char const* name;
    uint32 baseSpell;
};

constexpr std::array<BuffDef, 10> BUFF_DEFS = {{
    {"intellect", SPELL_ARCANE_INTELLECT},
    {"stamina", SPELL_POWER_WORD_FORTITUDE},
    {"spirit", SPELL_DIVINE_SPIRIT},
    {"mark", SPELL_MARK_OF_THE_WILD},
    {"thorns", SPELL_THORNS},
    {"kings", SPELL_BLESSING_OF_KINGS},
    {"might", SPELL_BLESSING_OF_MIGHT},
    {"wisdom", SPELL_BLESSING_OF_WISDOM},
    {"water_walking", SPELL_WATER_WALKING},
    {"unending_breath", SPELL_UNENDING_BREATH},
}};

struct PortalDef
{
    char const* intent;
    char const* city;
    uint32 allianceSpell;
    uint32 hordeSpell;
};

constexpr std::array<PortalDef, 12> PORTAL_DEFS = {{
    {"portal_org", "orgrimmar", 0, SPELL_PORTAL_ORGRIMMAR},
    {"portal_uc", "undercity", 0, SPELL_PORTAL_UNDERCITY},
    {"portal_tb", "thunder_bluff", 0, SPELL_PORTAL_THUNDER_BLUFF},
    {"portal_smc", "silvermoon", 0, SPELL_PORTAL_SILVERMOON},
    {"portal_stonard", "stonard", 0, SPELL_PORTAL_STONARD},
    {"portal_sw", "stormwind", SPELL_PORTAL_STORMWIND, 0},
    {"portal_if", "ironforge", SPELL_PORTAL_IRONFORGE, 0},
    {"portal_darn", "darnassus", SPELL_PORTAL_DARNASSUS, 0},
    {"portal_exodar", "exodar", SPELL_PORTAL_EXODAR, 0},
    {"portal_theramore", "theramore", SPELL_PORTAL_THERAMORE, 0},
    {"portal_shatt", "shattrath", SPELL_PORTAL_SHATTRATH_ALLIANCE, SPELL_PORTAL_SHATTRATH_HORDE},
    {"portal_dalaran", "dalaran", SPELL_PORTAL_DALARAN, SPELL_PORTAL_DALARAN},
}};

uint32 SelectHighestLearned(Player const* bot, uint32 firstSpellId)
{
    if (!bot || !firstSpellId)
        return 0;

    uint32 best = 0;
    uint32 current = firstSpellId;
    for (uint32 step = 0; step < MAX_SPELL_CHAIN_STEPS && current; ++step)
    {
        if (bot->HasSpell(current) && sSpellMgr->GetSpellInfo(current))
            best = current;

        uint32 const next = sSpellMgr->GetNextSpellInChain(current);
        if (!next || next == current)
            break;

        current = next;
    }

    return best;
}

template <std::size_t N>
uint32 SelectFirstChain(Player const* bot, std::array<uint32, N> const& baseSpells)
{
    for (uint32 const baseSpell : baseSpells)
    {
        if (uint32 const selected = SelectHighestLearned(bot, baseSpell))
            return selected;
    }

    return 0;
}

uint32 SelectBuff(Player const* bot, Player const* recipient, uint32 firstSpellId)
{
    uint32 const learned = SelectHighestLearned(bot, firstSpellId);
    if (!learned)
        return 0;

    SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(learned);
    if (!spellInfo)
        return 0;

    SpellInfo const* rank = spellInfo->GetAuraRankForLevel(recipient->GetLevel());
    if (!rank)
        return learned;

    for (uint32 step = 0; step < MAX_SPELL_CHAIN_STEPS && rank; ++step)
    {
        if (bot->HasSpell(rank->Id))
            return rank->Id;

        SpellInfo const* prev = rank->GetPrevRankSpell();
        if (!prev || prev == rank)
            break;

        rank = prev;
    }

    return bot->HasSpell(learned) ? learned : 0;
}

uint32 SelectConjure(Player const* bot, Player const* recipient, uint32 firstSpellId)
{
    uint32 const recipientLevel = recipient->GetLevel();
    uint32 best = 0;
    uint32 current = firstSpellId;
    for (uint32 step = 0; step < MAX_SPELL_CHAIN_STEPS && current; ++step)
    {
        if (bot->HasSpell(current))
        {
            if (uint32 const itemId = SocialSpells::Product(current))
            {
                ItemTemplate const* itemTemplate = sObjectMgr->GetItemTemplate(itemId);
                if (itemTemplate && itemTemplate->RequiredLevel <= recipientLevel)
                    best = current;
            }
        }

        uint32 const next = sSpellMgr->GetNextSpellInChain(current);
        if (!next || next == current)
            break;

        current = next;
    }

    return best;
}

uint32 SelectPortalByDef(Player const* bot, Player const* recipient, PortalDef const& def)
{
    if (!bot || !recipient || bot->GetTeamId() != recipient->GetTeamId())
        return 0;

    uint32 const spellId = bot->GetTeamId() == TEAM_ALLIANCE ? def.allianceSpell : def.hordeSpell;
    if (!spellId)
        return 0;

    return SelectHighestLearned(bot, spellId);
}
}  // namespace

namespace SocialSpells
{
uint32 Product(uint32 spellId)
{
    if (!spellId)
        return 0;

    SpellInfo const* spellInfo = sSpellMgr->GetSpellInfo(spellId);
    if (!spellInfo)
        return 0;

    for (SpellEffectInfo const& effect : spellInfo->Effects)
    {
        if (effect.Effect == SPELL_EFFECT_CREATE_ITEM && effect.ItemType)
            return effect.ItemType;
    }

    return 0;
}

bool IsBuffIntent(std::string_view intent)
{
    for (BuffDef const& def : BUFF_DEFS)
        if (intent == def.name)
            return true;
    return false;
}

bool IsPortalIntent(std::string_view intent)
{
    for (PortalDef const& def : PORTAL_DEFS)
        if (intent == def.intent)
            return true;
    return false;
}

bool IsConjureIntent(std::string_view intent)
{
    return intent == "water" || intent == "food" || intent == "healthstone";
}

std::string NormalizePortalCity(std::string_view city)
{
    if (city == "org" || city == "orgrimmar" || city == "portal_org")
        return "portal_org";
    if (city == "uc" || city == "undercity" || city == "portal_uc")
        return "portal_uc";
    if (city == "tb" || city == "thunder_bluff" || city == "thunderbluff" || city == "portal_tb")
        return "portal_tb";
    if (city == "smc" || city == "silvermoon" || city == "portal_smc")
        return "portal_smc";
    if (city == "stonard" || city == "portal_stonard")
        return "portal_stonard";
    if (city == "sw" || city == "stormwind" || city == "portal_sw")
        return "portal_sw";
    if (city == "if" || city == "ironforge" || city == "portal_if")
        return "portal_if";
    if (city == "darn" || city == "darnassus" || city == "portal_darn")
        return "portal_darn";
    if (city == "exodar" || city == "portal_exodar")
        return "portal_exodar";
    if (city == "theramore" || city == "portal_theramore")
        return "portal_theramore";
    if (city == "shatt" || city == "shattrath" || city == "portal_shatt")
        return "portal_shatt";
    if (city == "dalaran" || city == "dal" || city == "portal_dalaran")
        return "portal_dalaran";
    return {};
}

uint32 Select(Player* bot, Player* recipient, std::string_view intent)
{
    if (!bot || !recipient)
        return 0;

    for (BuffDef const& def : BUFF_DEFS)
    {
        if (intent == def.name)
            return SelectBuff(bot, recipient, def.baseSpell);
    }

    if (intent == "heal")
        return SelectFirstChain(bot, HEAL_BASE_SPELLS);
    if (intent == "resurrect")
        return SelectFirstChain(bot, RESURRECT_BASE_SPELLS);
    if (intent == "water")
        return SelectConjure(bot, recipient, SPELL_CONJURE_WATER);
    if (intent == "food")
        return SelectConjure(bot, recipient, SPELL_CONJURE_FOOD);
    if (intent == "healthstone")
        return SelectConjure(bot, recipient, SPELL_CREATE_HEALTHSTONE);
    if (intent == "summon" || intent == "summon_player")
        return SelectHighestLearned(bot, SPELL_RITUAL_OF_SUMMONING);

    for (PortalDef const& def : PORTAL_DEFS)
    {
        if (intent == def.intent || intent == def.city)
            return SelectPortalByDef(bot, recipient, def);
    }

    return 0;
}

std::vector<std::string> CollectAvailableBuffs(Player* bot, Player* recipient)
{
    std::vector<std::string> out;
    if (!bot || !recipient)
        return out;

    for (BuffDef const& def : BUFF_DEFS)
    {
        if (SelectBuff(bot, recipient, def.baseSpell))
            out.emplace_back(def.name);
    }
    return out;
}

std::vector<std::string> CollectAvailablePortals(Player* bot, Player* recipient)
{
    std::vector<std::string> out;
    if (!bot || !recipient)
        return out;

    for (PortalDef const& def : PORTAL_DEFS)
    {
        if (SelectPortalByDef(bot, recipient, def))
            out.emplace_back(def.city);
    }
    return out;
}

std::vector<std::string> CollectAvailableConjures(Player* bot, Player* recipient)
{
    std::vector<std::string> out;
    if (!bot || !recipient)
        return out;

    if (SelectConjure(bot, recipient, SPELL_CONJURE_WATER))
        out.emplace_back("water");
    if (SelectConjure(bot, recipient, SPELL_CONJURE_FOOD))
        out.emplace_back("food");
    if (SelectConjure(bot, recipient, SPELL_CREATE_HEALTHSTONE) && bot->HasItemCount(ITEM_SOUL_SHARD, 1))
        out.emplace_back("healthstone");
    return out;
}
}  // namespace SocialSpells
