/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_SOCIALSPELLS_H
#define PLAYERBOTS_SOCIALSPELLS_H

#include <string>
#include <string_view>
#include <vector>

#include "Define.h"

class Player;

namespace SocialSpells
{
constexpr uint32 ITEM_PORTAL_RUNE = 17032;
constexpr uint32 ITEM_SOUL_SHARD = 6265;
constexpr uint32 SPELL_RITUAL_OF_SUMMONING = 698;
constexpr uint32 SPELL_DUEL = 7266;

uint32 Select(Player* bot, Player* recipient, std::string_view intent);
uint32 Product(uint32 spellId);
bool IsBuffIntent(std::string_view intent);
bool IsPortalIntent(std::string_view intent);
bool IsConjureIntent(std::string_view intent);
std::string NormalizePortalCity(std::string_view city);
std::vector<std::string> CollectAvailableBuffs(Player* bot, Player* recipient);
std::vector<std::string> CollectAvailablePortals(Player* bot, Player* recipient);
std::vector<std::string> CollectAvailableConjures(Player* bot, Player* recipient);
}  // namespace SocialSpells

#endif
