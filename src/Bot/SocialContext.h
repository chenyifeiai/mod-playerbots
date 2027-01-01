/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_SOCIALCONTEXT_H
#define PLAYERBOTS_SOCIALCONTEXT_H

#include <string>
#include <string_view>

#include "Define.h"

class Creature;
class Item;
struct ItemTemplate;
class Player;

namespace SocialContext
{
constexpr float SOCIAL_ASSIST_RANGE = 30.0f;
constexpr uint32 MAX_ASSIST_LEVEL_GAP = 12;

bool CanDuelHere(Player const* bot);
bool IsTradableConsumable(Item const* item, ItemTemplate const* proto);
bool CanAssistEnemy(Player* bot, Player* recipient, Creature* enemy);
uint32 CountNearbySummonHelpers(Player* bot, Player* recipient);
std::string BuildJson(Player* bot, Player* player, std::string_view addressMode, std::string_view activePlan);
}  // namespace SocialContext

#endif
