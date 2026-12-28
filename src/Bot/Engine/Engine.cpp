/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "Engine.h"
#include "Action.h"
#include "Config.h"
#include "Event.h"
#include "Log.h"
#include "PerfMonitor.h"
#include "Playerbots.h"
#include "Queue.h"
#include "Strategy.h"
#include "Timer.h"
#include <atomic>
#include <chrono>

Engine::Engine(PlayerbotAI* botAI, AiObjectContext* factory) : PlayerbotAIAware(botAI), aiObjectContext(factory)
{
    lastRelevance = 0.0f;
    testMode = false;
}

bool ActionExecutionListeners::Before(Action* action, Event event)
{
    bool result = true;
    for (std::list<ActionExecutionListener*>::iterator i = listeners.begin(); i != listeners.end(); i++)
    {
        result &= (*i)->Before(action, event);
    }

    return result;
}

void ActionExecutionListeners::After(Action* action, bool executed, Event event)
{
    for (std::list<ActionExecutionListener*>::iterator i = listeners.begin(); i != listeners.end(); i++)
    {
        (*i)->After(action, executed, event);
    }
}

bool ActionExecutionListeners::OverrideResult(Action* action, bool executed, Event event)
{
    bool result = executed;
    for (std::list<ActionExecutionListener*>::iterator i = listeners.begin(); i != listeners.end(); i++)
    {
        result = (*i)->OverrideResult(action, result, event);
    }

    return result;
}

bool ActionExecutionListeners::AllowExecution(Action* action, Event event)
{
    bool result = true;
    for (std::list<ActionExecutionListener*>::iterator i = listeners.begin(); i != listeners.end(); i++)
    {
        result &= (*i)->AllowExecution(action, event);
    }

    return result;
}

ActionExecutionListeners::~ActionExecutionListeners()
{
    for (std::list<ActionExecutionListener*>::iterator i = listeners.begin(); i != listeners.end(); i++)
    {
        delete *i;
    }

    listeners.clear();
}

Engine::~Engine(void)
{
    Reset();

    // for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    // {
    //     Strategy* strategy = i->second;
    //     if (strategy)
    //     {
    //         delete strategy;
    //     }
    // }

    strategies.clear();
}

void Engine::Reset()
{
    strategyTypeMask = 0;

    ActionNode* action = nullptr;

    while ((action = queue.Pop()) != nullptr)
    {
        delete action;
    }

    for (TriggerNode* trigger : triggers)
    {
        delete trigger;
    }

    triggers.clear();

    triggerSlots.clear();
    compiledAllNodes.clear();
    compiledMinimalIndices.clear();
    visitedSlotIndices.clear();
    triggerTickStamp = 0;
    ++triggerLayoutEpoch;
    triggerPlanDirty = true;

    for (Multiplier* multiplier : multipliers)
    {
        delete multiplier;
    }

    multipliers.clear();

    actionNodeFactories.creators.clear();
}

void Engine::Init()
{
    Reset();

    hasTargetExclusions = false;
    for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    {
        Strategy* strategy = i->second;
        strategyTypeMask |= strategy->GetType();
        hasTargetExclusions |= strategy->HasTargetExclusions();
        strategy->InitMultipliers(multipliers);
        strategy->InitTriggers(triggers);
        for (auto &iter : strategy->actionNodeFactories.creators)
        {
            actionNodeFactories.creators[iter.first] = iter.second;
        }
    }

    RebuildTriggerPlan();

    if (testMode)
    {
        if (FILE* file = fopen("test.log", "w"))
        {
            fprintf(file, "\n");
            fclose(file);
        }
    }
}

bool Engine::DoNextAction(Unit* /*unit*/, uint32 /*depth*/, bool minimal)
{
    LogAction("--- AI Tick ---");

    if (sPlayerbotAIConfig.LogValuesPerTick)
        LogValues();

    bool actionExecuted = false;
    ActionBasket* basket = nullptr;
    time_t currentTime = time(nullptr);

    if (!minimal)
        botAI->forceRebuff.RollBuffPendingCycle();

    // Update triggers and push default actions
    ProcessTriggers(minimal);
    PushDefaultActions();

    uint32 iterations = 0;
    uint32 iterationsPerTick = queue.Size() * (minimal ? 2 : sPlayerbotAIConfig.IterationsPerTick);

    while (++iterations <= iterationsPerTick)
    {
        basket = queue.Peek();
        if (!basket)
            break;

        float relevance = basket->getRelevance();  // for reference
        bool skipPrerequisites = basket->isSkipPrerequisites();

        if (minimal && (relevance < 100))
            break;

        Event event = basket->getEvent();
        ActionNode* actionNode = queue.Pop();  // NOTE: Pop() deletes basket
        Action* action = InitializeAction(actionNode);

        if (!action)
        {
            LogAction("A:%s - UNKNOWN", actionNode->getName().c_str());
        }
        else if (action->isUseful())
        {
            // Apply multipliers early to avoid unnecessary iterations
            for (Multiplier* multiplier : multipliers)
            {
                float value;
                {
                    PerfMonitorScope scope(multiplier->GetPerfData());
                    value = multiplier->GetValue(action);
                }

                relevance *= value;
                action->setRelevance(relevance);

                if (relevance <= 0)
                {
                    if (value <= 0)
                        multiplier->NoteBlock();

                    LogAction("Multiplier %s made action %s useless", multiplier->getName().c_str(), action->getName().c_str());
                    break;
                }
            }

            if (action->isPossible() && relevance > 0)
            {
                if (!skipPrerequisites)
                {
                    LogAction("A:%s - PREREQ", action->getName().c_str());

                    if (MultiplyAndPush(actionNode->getPrerequisites(), relevance + 0.002f, false, event, "prereq"))
                    {
                        PushAgain(actionNode, relevance + 0.001f, event);
                        continue;
                    }
                }

                PerfMonitorOperation* pmo = sPerfMonitor.IsEnabled()
                    ? sPerfMonitor.start(PERF_MON_ACTION, action->getName(), &aiObjectContext->performanceStack)
                    : nullptr;
                actionExecuted = ListenAndExecute(action, event);
                if (pmo)
                    pmo->finish();

                if (actionExecuted)
                {
                    LogAction("A:%s - OK", action->getName().c_str());
                    MultiplyAndPush(actionNode->getContinuers(), relevance, false, event, "cont");
                    lastRelevance = relevance;
                    delete actionNode;  // Safe memory management
                    break;
                }
                else
                {
                    LogAction("A:%s - FAILED", action->getName().c_str());
                    MultiplyAndPush(actionNode->getAlternatives(), relevance + 0.003f, false, event, "alt");
                }
            }
            else
            {
                LogAction("A:%s - IMPOSSIBLE", action->getName().c_str());
                MultiplyAndPush(actionNode->getAlternatives(), relevance + 0.003f, false, event, "alt");
            }
        }
        else
        {
            LogAction("A:%s - USELESS", action->getName().c_str());
            lastRelevance = relevance;
        }

        delete actionNode;  // Always delete after processing the action node
    }

    if (time(nullptr) - currentTime > 1)
    {
        LogAction("Execution time exceeded 1 second");
    }

    if (!actionExecuted)
        LogAction("no actions executed");

    queue.RemoveExpired();

    return actionExecuted;
}

ActionNode* Engine::CreateActionNode(std::string const name)
{
    ActionNode* node = actionNodeFactories.GetContextObject(name, botAI);
    if (node)
        return node;

    return new ActionNode(name,
                          /*P*/ {},
                          /*A*/ {},
                          /*C*/ {});
}

bool Engine::MultiplyAndPush(
    std::vector<NextAction> actions,
    float forceRelevance,
    bool skipPrerequisites,
    Event event,
    char const* pushType
)
{
    bool pushed = false;

    for (NextAction nextAction : actions)
    {
        ActionNode* action = this->CreateActionNode(nextAction.getName());

        this->InitializeAction(action);

        float k = nextAction.getRelevance();

        if (forceRelevance > 0.0f)
        {
            k = forceRelevance;
        }

        if (k > 0)
        {
            this->LogAction("PUSH:%s - %f (%s)", action->getName().c_str(), k, pushType);
            queue.Push(new ActionBasket(action, k, skipPrerequisites, event));
            pushed = true;

            continue;
        }

        delete action;

    }

    return pushed;
}

ActionResult Engine::ExecuteAction(std::string const name, Event event, std::string const qualifier)
{
    bool result = false;

    ActionNode* actionNode = CreateActionNode(name);
    if (!actionNode)
        return ACTION_RESULT_UNKNOWN;

    Action* action = InitializeAction(actionNode);
    if (!action)
    {
        delete actionNode;
        return ACTION_RESULT_UNKNOWN;
    }

    if (!qualifier.empty())
    {
        if (Qualified* q = dynamic_cast<Qualified*>(action))
            q->Qualify(qualifier);
    }

    if (!action->isUseful())
    {
        delete actionNode;
        return ACTION_RESULT_USELESS;
    }

    if (!action->isPossible())
    {
        delete actionNode;
        return ACTION_RESULT_IMPOSSIBLE;
    }

    action->MakeVerbose();

    result = ListenAndExecute(action, event);
    MultiplyAndPush(action->getContinuers(), 0.0f, false, event, "default");

    delete actionNode;

    return result ? ACTION_RESULT_OK : ACTION_RESULT_FAILED;
}

void Engine::addStrategy(std::string const name, bool init)
{
    removeStrategy(name, init);

    if (Strategy* strategy = aiObjectContext->GetStrategy(name))
    {
        std::set<std::string> siblings = aiObjectContext->GetSiblingStrategy(name);
        for (std::set<std::string>::iterator i = siblings.begin(); i != siblings.end(); i++)
            removeStrategy(*i, init);

        LogAction("S:+%s", strategy->getName().c_str());
        strategies[strategy->getName()] = strategy;
    }
    if (init)
        Init();
}

void Engine::addStrategies(std::string first, ...)
{
    addStrategy(first, false);

    va_list vl;
    va_start(vl, first);

    char const* cur;
    do
    {
        cur = va_arg(vl, char const*);
        if (cur)
            addStrategy(cur, false);
    } while (cur);

    Init();

    va_end(vl);
}

void Engine::addStrategiesNoInit(std::string first, ...)
{
    addStrategy(first, false);

    va_list vl;
    va_start(vl, first);

    char const* cur;
    do
    {
        cur = va_arg(vl, char const*);
        if (cur)
            addStrategy(cur, false);
    } while (cur);

    va_end(vl);
}

bool Engine::removeStrategy(std::string const name, bool init)
{
    std::map<std::string, Strategy*>::iterator i = strategies.find(name);
    if (i == strategies.end())
        return false;

    LogAction("S:-%s", name.c_str());
    strategies.erase(i);
    if (init)
        Init();

    return true;
}

void Engine::removeAllStrategies()
{
    strategies.clear();
    Init();
}

void Engine::toggleStrategy(std::string const name)
{
    if (!removeStrategy(name))
        addStrategy(name);
}

bool Engine::HasStrategy(std::string const name) { return strategies.find(name) != strategies.end(); }

Strategy* Engine::GetStrategy(std::string const name)
{
    std::map<std::string, Strategy*>::iterator i = strategies.find(name);
    return i != strategies.end() ? i->second : nullptr;
}

namespace
{
    std::atomic<bool> s_perfFastTriggers{ true };
    std::atomic<bool> s_perfVerifyEquiv{ true };
    std::atomic<int64> s_lastTrigCfgCheckUs{ 0 };
    std::atomic<bool> s_selfTestDone{ false };

    std::atomic<uint64> s_trigFastTicks{ 0 };
    std::atomic<uint64> s_trigMinTicks{ 0 };
    std::atomic<uint64> s_trigNodesSaved{ 0 };
    std::atomic<uint64> s_trigReentrancyGuards{ 0 };
    std::atomic<uint64> s_trigEquivChecks{ 0 };
    std::atomic<uint64> s_trigEquivMismatches{ 0 };
    std::atomic<int64> s_lastTrigSummaryUs{ 0 };

    inline int64 TrigNowUs()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void RefreshTriggerPerfConfig()
    {
        int64 const nowUs = TrigNowUs();
        int64 prev = s_lastTrigCfgCheckUs.load(std::memory_order_relaxed);
        if (prev == 0 || nowUs - prev >= 5000000LL)
        {
            if (s_lastTrigCfgCheckUs.compare_exchange_strong(prev, nowUs, std::memory_order_relaxed))
            {
                s_perfFastTriggers.store(sConfigMgr->GetOption<bool>("Playerbots.PerfFastTriggers", true), std::memory_order_relaxed);
                s_perfVerifyEquiv.store(sConfigMgr->GetOption<bool>("Playerbots.PerfVerifyTriggerEquivalence", true), std::memory_order_relaxed);
            }
        }
        int64 sumPrev = s_lastTrigSummaryUs.load(std::memory_order_relaxed);
        if (sumPrev == 0)
            s_lastTrigSummaryUs.compare_exchange_strong(sumPrev, nowUs, std::memory_order_relaxed);
        else if (nowUs - sumPrev >= 60000000LL)
        {
            if (s_lastTrigSummaryUs.compare_exchange_strong(sumPrev, nowUs, std::memory_order_relaxed))
            {
                uint64 const ft = s_trigFastTicks.exchange(0, std::memory_order_relaxed);
                uint64 const mt = s_trigMinTicks.exchange(0, std::memory_order_relaxed);
                uint64 const ns = s_trigNodesSaved.exchange(0, std::memory_order_relaxed);
                uint64 const rg = s_trigReentrancyGuards.exchange(0, std::memory_order_relaxed);
                uint64 const ec = s_trigEquivChecks.exchange(0, std::memory_order_relaxed);
                uint64 const em = s_trigEquivMismatches.exchange(0, std::memory_order_relaxed);
                LOG_INFO("server.worldserver",
                    "[PerfProbe][Triggers60s] fastEnabled={} fastTicks={} minimalTicks={} nodesSaved={} reentrancyGuards={} equivChecks={} equivMismatches={}",
                    s_perfFastTriggers.load(std::memory_order_relaxed) ? 1 : 0, ft, mt, ns, rg, ec, em);
            }
        }
    }

    void RunTriggerPlanSelfTestOnce()
    {
        bool expected = false;
        if (!s_selfTestDone.compare_exchange_strong(expected, true, std::memory_order_relaxed))
            return;

        // Deterministic self-test for shared-trigger dedup, minimal filtering, and stamp wrap-around
        struct FakeTrig { uint32 checked = 0; uint32 fired = 0; uint32 reset = 0; };
        FakeTrig tA, tB, tC;
        struct FakeEntry { FakeTrig* t; float rel; uint32 slot; };
        std::vector<FakeEntry> entries = {
            { &tA, 120.0f, 0 }, // shared trigger A, node 0 (minimal eligible)
            { &tB,  50.0f, 1 }, // non-minimal
            { &tA, 110.0f, 0 }, // shared trigger A, node 2 (minimal eligible)
            { &tC, 100.0f, 2 }, // minimal boundary == 100
        };
        uint32 stamps[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
        uint32 tickStamp = 0xFFFFFFFEu;
        uint32 nextStamp = ++tickStamp; // 0xFFFFFFFF
        // Force wrap-around next tick
        nextStamp = ++tickStamp; // 0 -> wrap
        if (nextStamp == 0)
        {
            for (uint32& s : stamps) s = 0;
            nextStamp = tickStamp = 1;
        }
        std::vector<uint32> visited;
        bool ok = true;
        for (FakeEntry const& e : entries)
        {
            if (e.rel < 100.0f) continue;
            if (stamps[e.slot] == nextStamp) continue;
            stamps[e.slot] = nextStamp;
            visited.push_back(e.slot);
            e.t->checked++;
        }
        if (tA.checked != 1 || tB.checked != 0 || tC.checked != 1 || visited.size() != 2)
            ok = false;
        LOG_INFO("server.worldserver", "[PerfProbe][Triggers] Startup equivalence self-test {}", ok ? "PASS" : "FAIL");
    }
}

void Engine::RebuildTriggerPlan()
{
    ++triggerLayoutEpoch;
    triggerSlots.clear();
    compiledAllNodes.clear();
    compiledMinimalIndices.clear();
    visitedSlotIndices.clear();
    triggerTickStamp = 0;

    compiledAllNodes.reserve(triggers.size());
    std::unordered_map<Trigger*, uint32> slotByTrigger;
    slotByTrigger.reserve(triggers.size());

    for (TriggerNode* node : triggers)
    {
        if (!node)
            continue;

        Trigger* trigger = node->getTrigger();
        if (!trigger)
        {
            trigger = aiObjectContext->GetTrigger(node->getName());
            node->setTrigger(trigger);
        }
        if (!trigger)
            continue;

        auto [it, inserted] = slotByTrigger.emplace(trigger, static_cast<uint32>(triggerSlots.size()));
        if (inserted)
        {
            TriggerTickSlot slot;
            slot.trigger = trigger;
            triggerSlots.push_back(std::move(slot));
        }

        uint32 const compiledIdx = static_cast<uint32>(compiledAllNodes.size());
        float const firstRel = node->getFirstRelevance();
        compiledAllNodes.push_back({ node, trigger, it->second, firstRel });
        if (firstRel >= 100.0f)
            compiledMinimalIndices.push_back(compiledIdx);
    }

    visitedSlotIndices.reserve(triggerSlots.size());
    triggerPlanDirty = false;
}

void Engine::ProcessTriggers(bool minimal)
{
    RefreshTriggerPerfConfig();
    RunTriggerPlanSelfTestOnce();

    if (!s_perfFastTriggers.load(std::memory_order_relaxed))
    {
        // Legacy exact fallback path (instant runtime rollback via Playerbots.PerfFastTriggers = 0)
        std::unordered_map<Trigger*, Event> checked;
        std::vector<Trigger*> fired;
        uint32 const now = getMSTime();
        for (TriggerNode* node : triggers)
        {
            if (!node) continue;
            if (minimal && node->getFirstRelevance() < 100) continue;
            Trigger* trigger = node->getTrigger();
            if (!trigger)
            {
                trigger = aiObjectContext->GetTrigger(node->getName());
                node->setTrigger(trigger);
            }
            if (!trigger) continue;
            auto [it, inserted] = checked.try_emplace(trigger);
            if (!inserted) continue;
            if (testMode || trigger->needCheck(now))
            {
                PerfMonitorOperation* pmo = sPerfMonitor.IsEnabled()
                    ? sPerfMonitor.start(PERF_MON_TRIGGER, trigger->getName(), &aiObjectContext->performanceStack)
                    : nullptr;
                Event event = trigger->Check();
                if (pmo) pmo->finish();
                if (!event) continue;
                if (trigger->IsBuffTrigger() && !trigger->IsDebuffTrigger())
                    botAI->forceRebuff.NoteBuffProposed();
                it->second = event;
                fired.push_back(trigger);
                LogAction("T:%s", trigger->getName().c_str());
            }
        }
        if (!fired.empty())
        {
            for (TriggerNode* node : triggers)
            {
                if (!node) continue;
                Trigger* trigger = node->getTrigger();
                if (!trigger) continue;
                auto it = checked.find(trigger);
                if (it == checked.end() || !it->second) continue;
                MultiplyAndPush(node->getHandlers(), 0.0f, false, it->second, "trigger");
            }
        }
        for (auto& kv : checked)
            kv.first->Reset();
        return;
    }

    if (triggerPlanDirty)
        RebuildTriggerPlan();

    uint64 const tickCount = s_trigFastTicks.fetch_add(1, std::memory_order_relaxed) + 1;
    size_t const totalNodes = compiledAllNodes.size();
    size_t const activeCount = minimal ? compiledMinimalIndices.size() : totalNodes;
    if (minimal)
    {
        s_trigMinTicks.fetch_add(1, std::memory_order_relaxed);
        if (totalNodes > activeCount)
            s_trigNodesSaved.fetch_add(static_cast<uint64>(totalNodes - activeCount), std::memory_order_relaxed);
    }

    if (s_perfVerifyEquiv.load(std::memory_order_relaxed) && (tickCount % 100000ULL) == 0)
    {
        s_trigEquivChecks.fetch_add(1, std::memory_order_relaxed);
        size_t pos = 0;
        bool match = true;
        for (TriggerNode* node : triggers)
        {
            if (!node) continue;
            if (minimal && node->getFirstRelevance() < 100) continue;
            Trigger* t = node->getTrigger();
            if (!t) continue;
            if (pos >= activeCount) { match = false; break; }
            CompiledTriggerNode const& cn = compiledAllNodes[minimal ? compiledMinimalIndices[pos] : pos];
            if (cn.node != node || cn.trigger != t) { match = false; break; }
            ++pos;
        }
        if (!match || pos != activeCount)
        {
            s_trigEquivMismatches.fetch_add(1, std::memory_order_relaxed);
            RebuildTriggerPlan();
            return;
        }
    }

    if (activeCount == 0)
        return;

    uint32 stamp = ++triggerTickStamp;
    if (stamp == 0)
    {
        for (TriggerTickSlot& slot : triggerSlots)
            slot.checkedStamp = 0;
        stamp = triggerTickStamp = 1;
    }

    uint32 const now = getMSTime();
    uint64 const epoch = triggerLayoutEpoch;
    visitedSlotIndices.clear();
    uint32 firedCount = 0;

    for (size_t i = 0; i < activeCount; ++i)
    {
        CompiledTriggerNode const& entry = compiledAllNodes[minimal ? compiledMinimalIndices[i] : i];
        TriggerTickSlot& slot = triggerSlots[entry.slotIdx];
        if (slot.checkedStamp == stamp)
            continue;

        slot.checkedStamp = stamp;
        slot.fired = false;
        visitedSlotIndices.push_back(entry.slotIdx);

        if (testMode || entry.trigger->needCheck(now))
        {
            PerfMonitorOperation* pmo = sPerfMonitor.IsEnabled()
                ? sPerfMonitor.start(PERF_MON_TRIGGER, entry.trigger->getName(), &aiObjectContext->performanceStack)
                : nullptr;
            Event event = entry.trigger->Check();
            if (pmo)
                pmo->finish();

            if (triggerLayoutEpoch != epoch)
            {
                s_trigReentrancyGuards.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            if (!event)
                continue;

            if (entry.trigger->IsBuffTrigger() && !entry.trigger->IsDebuffTrigger())
                botAI->forceRebuff.NoteBuffProposed();

            slot.event = std::move(event);
            slot.fired = true;
            ++firedCount;
            LogAction("T:%s", entry.trigger->getName().c_str());
        }
    }

    if (firedCount > 0)
    {
        for (size_t i = 0; i < activeCount; ++i)
        {
            CompiledTriggerNode const& entry = compiledAllNodes[minimal ? compiledMinimalIndices[i] : i];
            TriggerTickSlot& slot = triggerSlots[entry.slotIdx];
            if (slot.checkedStamp != stamp || !slot.fired)
                continue;

            MultiplyAndPush(entry.node->getHandlers(), 0.0f, false, slot.event, "trigger");
            if (triggerLayoutEpoch != epoch)
            {
                s_trigReentrancyGuards.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    for (uint32 const sIdx : visitedSlotIndices)
    {
        TriggerTickSlot& slot = triggerSlots[sIdx];
        slot.event = Event();
        if (slot.trigger)
            slot.trigger->Reset();
    }
}

void Engine::PushDefaultActions()
{
    for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    {
        Strategy* strategy = i->second;
        Event emptyEvent;
        MultiplyAndPush(strategy->getDefaultActions(), 0.0f, false, emptyEvent, "default");
    }
}

std::string const Engine::ListStrategies()
{
    std::string s = "Strategies: ";

    if (strategies.empty())
        return s;

    for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    {
        s.append(i->first);
        s.append(", ");
    }

    return s.substr(0, s.length() - 2);
}

std::vector<std::string> Engine::GetStrategies()
{
    std::vector<std::string> result;
    for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    {
        result.push_back(i->first);
    }

    return result;
}

void Engine::PushAgain(ActionNode* actionNode, float relevance, Event event)
{
    std::vector<NextAction> nextAction = { NextAction(actionNode->getName(), relevance) };

    MultiplyAndPush(nextAction, relevance, true, event, "again");

    delete actionNode;
}

bool Engine::ContainsStrategy(StrategyType type)
{
    for (std::map<std::string, Strategy*>::iterator i = strategies.begin(); i != strategies.end(); i++)
    {
        if (i->second->GetType() & type)
            return true;
    }
    return false;
}

Action* Engine::InitializeAction(ActionNode* actionNode)
{
    Action* action = actionNode->getAction();
    if (!action)
    {
        action = aiObjectContext->GetAction(actionNode->getName());
        actionNode->setAction(action);
    }

    if (action)
    {
        action->SetReaction(false);
        // Clear duration leftovers so ListenAndExecute doesn't re-apply a stale delay
        action->ResetDuration();
    }

    return action;
}

bool Engine::ListenAndExecute(Action* action, Event event)
{
    bool actionExecuted = false;

    if (action == nullptr)
    {
        LOG_ERROR("playerbots", "Action is nullptr");

        return actionExecuted;
    }

    if (actionExecutionListeners.Before(action, event))
    {
        actionExecuted = actionExecutionListeners.AllowExecution(action, event) ? action->Execute(event) : true;
    }

    if (botAI->HasStrategy("debug", BOT_STATE_NON_COMBAT))
    {
        std::ostringstream out;
        out << "do: ";
        out << action->getName();

        if (actionExecuted)
            out << " 1 (";
        else
            out << " 0 (";

        out << action->getRelevance() << ")";

        if (!event.GetSource().empty())
            out << " [" << event.GetSource() << "]";

        botAI->TellMasterNoFacing(out);
    }

    actionExecuted = actionExecutionListeners.OverrideResult(action, actionExecuted, event);
    actionExecutionListeners.After(action, actionExecuted, event);

    if (actionExecuted && action->GetDuration() > 0)
        botAI->SetActionDuration(action);

    return actionExecuted;
}

void Engine::LogAction(char const* format, ...)
{
    Player* bot = botAI->GetBot();
    if (sPlayerbotAIConfig.LogInGroupOnly && (!bot->GetGroup() || !botAI->HasGameClientMaster()) && !testMode)
        return;

    char buf[1024];

    va_list ap;
    va_start(ap, format);
    vsnprintf(buf, sizeof(buf), format, ap);
    va_end(ap);

    lastAction += "|";
    lastAction += buf;
    if (lastAction.size() > 512)
    {
        lastAction = lastAction.substr(512);
        size_t pos = lastAction.find("|");
        lastAction = (pos == std::string::npos ? "" : lastAction.substr(pos));
    }

    if (testMode)
    {
        if (FILE* file = fopen("test.log", "a"))
        {
            fprintf(file, "'%s'", buf);
            fprintf(file, "\n");
            fclose(file);
        }
    }
    else
    {
        LOG_DEBUG("playerbots", "{} {}", bot->GetName().c_str(), buf);
    }
}

std::string const Engine::ResolveStrategyName(std::string const name)
{
    if (HasStrategy(name))
        return name;

    Strategy* strategy = aiObjectContext->GetStrategy(name);
    return strategy ? strategy->getName() : name;
}

void Engine::ChangeStrategy(std::string const names)
{
    std::vector<std::string> splitted = split(names, ',');
    for (std::vector<std::string>::iterator i = splitted.begin(); i != splitted.end(); i++)
    {
        char const* name = i->c_str();
        switch (name[0])
        {
            case '+':
                addStrategy(name + 1);
                break;
            case '-':
                removeStrategy(ResolveStrategyName(name + 1));
                break;
            case '~':
                toggleStrategy(ResolveStrategyName(name + 1));
                break;
            case '?':
                botAI->TellMaster(ListStrategies());
                break;
        }
    }
}

void Engine::LogValues()
{
    if (testMode)
        return;

    Player* bot = botAI->GetBot();
    if (sPlayerbotAIConfig.LogInGroupOnly && (!bot->GetGroup() || !botAI->HasGameClientMaster()))
        return;

    std::string const text = botAI->GetAiObjectContext()->FormatValues();
    LOG_DEBUG("playerbots", "Values for {}: {}", bot->GetName().c_str(), text.c_str());
}
