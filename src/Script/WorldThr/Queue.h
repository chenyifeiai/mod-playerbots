/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_QUEUE_H
#define PLAYERBOTS_QUEUE_H

#include "Action.h"
#include "Common.h"
#include <vector>

/**
 * @class Queue
 * @brief Manages a priority queue of actions for the playerbot system
 */
class Queue
{
public:
    Queue() = default;
    ~Queue() = default;

    void Push(ActionBasket* action);
    ActionNode* Pop();
    ActionBasket* Peek();
    uint32 Size();
    void RemoveExpired();

private:
    void updateExistingBasket(ActionBasket* existing, ActionBasket* newBasket);
    int32 findHighestRelevanceIndex() const;

    std::vector<ActionBasket*> actions;
    mutable int32 cachedMaxIdx = -1;
};

#endif
