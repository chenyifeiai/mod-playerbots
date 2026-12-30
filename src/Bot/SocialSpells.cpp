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
constexpr uint32 SPELL_MARK_OF_THE_WILD = 1126;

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

constexpr uint32 SPELL_PORTAL_ORGRIMMAR = 11417;
constexpr uint32 SPELL_PORTAL_STORMWIND = 10059;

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

uint32 SelectHighestLearned(Player const* bot, uint32 firstSpellId)
{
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
    for (uint32 step = 0; step < MAX_SPELL_CHAIN_STEPS && rank; ++step)
    {
        if (bot->HasSpell(rank->Id))
            return rank->Id;

        SpellInfo const* prev = rank->GetPrevRankSpell();
        if (!prev || prev == rank)
            break;

        rank = prev;
    }

    return 0;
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

uint32 SelectPortal(Player const* bot, Player const* recipient, uint32 spellId, TeamId requiredTeam)
{
    if (bot->GetTeamId() != requiredTeam || recipient->GetTeamId() != requiredTeam)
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

uint32 Select(Player* bot, Player* recipient, std::string_view intent)
{
    if (!bot || !recipient)
        return 0;

    if (intent == "intellect")
        return SelectBuff(bot, recipient, SPELL_ARCANE_INTELLECT);
    if (intent == "stamina")
        return SelectBuff(bot, recipient, SPELL_POWER_WORD_FORTITUDE);
    if (intent == "mark")
        return SelectBuff(bot, recipient, SPELL_MARK_OF_THE_WILD);
    if (intent == "heal")
        return SelectFirstChain(bot, HEAL_BASE_SPELLS);
    if (intent == "resurrect")
        return SelectFirstChain(bot, RESURRECT_BASE_SPELLS);
    if (intent == "water")
        return SelectConjure(bot, recipient, SPELL_CONJURE_WATER);
    if (intent == "food")
        return SelectConjure(bot, recipient, SPELL_CONJURE_FOOD);
    if (intent == "portal_org")
        return SelectPortal(bot, recipient, SPELL_PORTAL_ORGRIMMAR, TEAM_HORDE);
    if (intent == "portal_sw")
        return SelectPortal(bot, recipient, SPELL_PORTAL_STORMWIND, TEAM_ALLIANCE);

    return 0;
}
}  // namespace SocialSpells
