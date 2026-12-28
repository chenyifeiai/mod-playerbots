/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "Queue.h"
#include "Log.h"
#include "PlayerbotAIConfig.h"

void Queue::Push(ActionBasket* action)
{
    if (!action)
        return;

    std::string const& newName = action->getAction()->getName();
    for (ActionBasket* basket : actions)
    {
        if (!basket)
            continue;
        std::string const& existName = basket->getAction()->getName();
        if (newName.size() == existName.size() && newName == existName)
        {
            updateExistingBasket(basket, action);
            cachedMaxIdx = -1;
            return;
        }
    }

    int32 const newIdx = static_cast<int32>(actions.size());
    actions.push_back(action);
    if (cachedMaxIdx >= 0 && cachedMaxIdx < newIdx && actions[cachedMaxIdx])
    {
        if (action->getRelevance() > actions[cachedMaxIdx]->getRelevance())
            cachedMaxIdx = newIdx;
    }
    else
    {
        cachedMaxIdx = -1;
    }
}

ActionNode* Queue::Pop()
{
    int32 const idx = findHighestRelevanceIndex();
    if (idx < 0 || static_cast<size_t>(idx) >= actions.size())
        return nullptr;

    ActionBasket* basket = actions[idx];
    ActionNode* action = basket->getAction();
    actions.erase(actions.begin() + idx);
    cachedMaxIdx = -1;
    delete basket;
    return action;
}

ActionBasket* Queue::Peek()
{
    int32 const idx = findHighestRelevanceIndex();
    if (idx < 0 || static_cast<size_t>(idx) >= actions.size())
        return nullptr;
    return actions[idx];
}

uint32 Queue::Size()
{
    return static_cast<uint32>(actions.size());
}

void Queue::RemoveExpired()
{
    if (!sPlayerbotAIConfig.ExpireActionTime || actions.empty())
        return;

    uint32 const expiryTime = sPlayerbotAIConfig.ExpireActionTime;
    size_t writeIdx = 0;
    for (size_t i = 0; i < actions.size(); ++i)
    {
        ActionBasket* basket = actions[i];
        if (!basket || basket->isExpired(expiryTime))
        {
            if (basket)
            {
                if (ActionNode* action = basket->getAction())
                    delete action;
                delete basket;
            }
            continue;
        }
        actions[writeIdx++] = basket;
    }
    actions.resize(writeIdx);
    cachedMaxIdx = -1;
}

void Queue::updateExistingBasket(ActionBasket* existing, ActionBasket* newBasket)
{
    if (existing->getRelevance() < newBasket->getRelevance())
        existing->setRelevance(newBasket->getRelevance());

    if (ActionNode* actionNode = newBasket->getAction())
        delete actionNode;

    delete newBasket;
}

int32 Queue::findHighestRelevanceIndex() const
{
    if (actions.empty())
        return -1;

    if (cachedMaxIdx >= 0 && static_cast<size_t>(cachedMaxIdx) < actions.size() && actions[cachedMaxIdx])
        return cachedMaxIdx;

    float maxRelevance = -1.0f;
    int32 selection = -1;

    for (size_t i = 0; i < actions.size(); ++i)
    {
        ActionBasket* basket = actions[i];
        if (!basket)
            continue;

        if (basket->getRelevance() > maxRelevance)
        {
            maxRelevance = basket->getRelevance();
            selection = static_cast<int32>(i);
        }
    }

    cachedMaxIdx = selection;
    return selection;
}
