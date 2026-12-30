/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_SOCIALSPELLS_H
#define PLAYERBOTS_SOCIALSPELLS_H

#include <string_view>

#include "Define.h"

class Player;

namespace SocialSpells
{
uint32 Select(Player* bot, Player* recipient, std::string_view intent);
uint32 Product(uint32 spellId);
}  // namespace SocialSpells

#endif
