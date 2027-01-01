/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "HumanMotion.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <sstream>
#include <vector>

#include "Group.h"
#include "Map.h"
#include "MotionMaster.h"
#include "MoveSpline.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "Position.h"
#include "Random.h"
#include "RandomPlayerbotMgr.h"
#include "Timer.h"

namespace
{
constexpr uint32 HUMAN_HOP_MOTION_ID = 486101;
constexpr uint32 CHECK_INTERVAL_MS = 250;
constexpr uint32 VIEWER_CACHE_TTL_MS = 500;
constexpr uint32 LISTEN_WATCHDOG_MS = 2800;
constexpr uint32 TURN_COOLDOWN_MS = 3000;
constexpr uint32 REAL_JUMP_TTL_MS = 1200;
constexpr uint32 REAL_JUMP_THROTTLE_MS = 1500;
constexpr uint32 GLOBAL_HOPS_PER_SEC_CAP = 4;
constexpr uint8 MAX_BOTS_PER_VIEWER_WINDOW = 14;
constexpr float VIEWER_RANGE_SQ = 55.0f * 55.0f;
constexpr float FOLLOW_JUMP_RANGE_SQ = 22.0f * 22.0f;
constexpr float TURN_TRIGGER_RAD = 2.0943951f;       // 120 degrees
constexpr float STRAIGHT_SEG_MAX_YAW_RAD = 0.2618f;  // 15 degrees
constexpr float FOOT_SPEED_Z = 7.80f;
constexpr float FOOT_AIR_TIME_S = 0.78f;
constexpr float MOUNT_SPEED_Z = 8.35f;
constexpr float MOUNT_AIR_TIME_S = 0.84f;

struct ViewerAnchor
{
    uint32 viewerGuid = 0;
    uint32 mapId = 0;
    uint32 instanceId = 0;
    uint32 phaseMask = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    uint32 secBucket = 0;
    uint8 hopsThisSec = 0;
    uint8 botsCheckedThisWindow = 0;
};

struct RealJumpEvent
{
    uint32 playerGuid = 0;
    uint32 groupGuid = 0;
    uint32 mapId = 0;
    uint32 instanceId = 0;
    uint32 phaseMask = 0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    uint32 jumpTimeMs = 0;
};

struct Personality
{
    uint8 runJumpChance = 0;     // % chance when all checks pass
    uint8 chainChance = 0;       // % chance to chain 2nd hop on landing
    uint8 maxChain = 0;          // max extra hops after initial hop
    uint8 followJumpChance = 0;  // % chance to follow-jump when real teammate jumps
};

struct AtomicStats
{
    std::atomic<uint64> runHops{0};
    std::atomic<uint64> chainHops{0};
    std::atomic<uint64> followHops{0};
    std::atomic<uint64> turnDelays{0};
    std::atomic<uint64> listenTurns{0};
    std::atomic<uint64> resumesOk{0};
    std::atomic<uint64> resumesAborted{0};
    std::atomic<uint64> rejectNoViewer{0};
    std::atomic<uint64> rejectRateLimit{0};
    std::atomic<uint64> rejectGeometry{0};
    std::atomic<uint64> rejectTerrain{0};
};

AtomicStats g_stats;

std::mutex g_viewerMutex;
std::vector<ViewerAnchor> g_viewers;
uint32 g_viewersUpdatedMs = 0;
uint32 g_globalHopSecBucket = 0;
uint32 g_globalHopsThisSec = 0;

std::mutex g_realJumpMutex;
std::vector<RealJumpEvent> g_recentRealJumps;

Personality GetPersonality(Player const* bot)
{
    uint32 const hash = (bot->GetGUID().GetCounter() * 2654435761u) % 100u;
    if (hash < 30)
        return {0, 0, 0, 10};  // Stoic: never random-hops while running
    if (hash < 75)
        return {18, 22, 1, 38};  // Normal: occasional hop + 2-hop chain
    return {34, 30, 2, 55};      // Lively spacebar-habit player: up to 3-hop chain
}

float SignedAngleDiff(float a, float b)
{
    float diff = Position::NormalizeOrientation(a - b);
    if (diff > static_cast<float>(M_PI))
        diff -= static_cast<float>(2.0 * M_PI);
    return diff;
}

bool TimeNotReached(uint32 nowMs, uint32 deadlineMs)
{
    return static_cast<int32>(nowMs - deadlineMs) < 0;
}

void CancelOwnedHopSpline(Player* bot, HumanMotion::State& state)
{
    if (!bot || !state.activeHop || !state.hopSplineId)
        return;
    if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) == EFFECT_MOTION_TYPE && bot->movespline &&
        bot->movespline->GetId() == state.hopSplineId)
    {
        bot->GetMotionMaster()->MovementExpiredOnSlot(MOTION_SLOT_CONTROLLED, false);
    }
}

uint32 FindMatchingViewerGuid(Player const* bot, bool countWindowBudget)
{
    std::lock_guard<std::mutex> lock(g_viewerMutex);
    if (g_viewers.empty())
        return 0;

    uint32 const mapId = bot->GetMapId();
    uint32 const instId = bot->GetInstanceId();
    uint32 const phase = bot->GetPhaseMask();
    float const bx = bot->GetPositionX();
    float const by = bot->GetPositionY();
    float const bz = bot->GetPositionZ();

    for (ViewerAnchor& v : g_viewers)
    {
        if (v.mapId != mapId || v.instanceId != instId || (v.phaseMask & phase) == 0)
            continue;
        float const dx = v.x - bx;
        float const dy = v.y - by;
        float const dz = v.z - bz;
        if (dx * dx + dy * dy <= VIEWER_RANGE_SQ && std::fabs(dz) <= 25.0f)
        {
            if (countWindowBudget)
            {
                if (v.botsCheckedThisWindow >= MAX_BOTS_PER_VIEWER_WINDOW)
                    return 0;
                ++v.botsCheckedThisWindow;
            }
            return v.viewerGuid;
        }
    }
    return 0;
}

bool TryConsumeHopBudget(uint32 viewerGuid, uint32 nowMs)
{
    if (!viewerGuid)
        return false;

    std::lock_guard<std::mutex> lock(g_viewerMutex);
    uint32 const secNow = nowMs / 1000u;
    if (g_globalHopSecBucket != secNow)
    {
        g_globalHopSecBucket = secNow;
        g_globalHopsThisSec = 0;
    }
    if (g_globalHopsThisSec >= GLOBAL_HOPS_PER_SEC_CAP)
        return false;

    uint32 const maxPerViewer = std::max<uint32>(1u, sPlayerbotAIConfig.HumanMotionMaxHopsPerViewerPerSec);
    for (ViewerAnchor& v : g_viewers)
    {
        if (v.viewerGuid != viewerGuid)
            continue;
        if (v.secBucket != secNow)
        {
            v.secBucket = secNow;
            v.hopsThisSec = 0;
        }
        if (v.hopsThisSec >= maxPerViewer)
            return false;
        ++v.hopsThisSec;
        ++g_globalHopsThisSec;
        return true;
    }
    return false;
}

uint32 FindRecentTeammateJumpMs(Player const* bot, PlayerbotAI* ai, uint32 nowMs, uint32 lastSeenMs)
{
    uint32 const myGroupGuid = bot->GetGroup() ? bot->GetGroup()->GetGUID().GetCounter() : 0u;
    Player* master = ai->GetMaster();
    uint32 const myMasterGuid = master ? master->GetGUID().GetCounter() : 0u;
    if (!myGroupGuid && !myMasterGuid)
        return 0;

    std::lock_guard<std::mutex> lock(g_realJumpMutex);
    if (g_recentRealJumps.empty())
        return 0;

    uint32 const mapId = bot->GetMapId();
    uint32 const instId = bot->GetInstanceId();
    uint32 const phase = bot->GetPhaseMask();
    float const bx = bot->GetPositionX();
    float const by = bot->GetPositionY();
    float const bz = bot->GetPositionZ();

    for (RealJumpEvent const& ev : g_recentRealJumps)
    {
        if (ev.jumpTimeMs == lastSeenMs || getMSTimeDiff(ev.jumpTimeMs, nowMs) > REAL_JUMP_TTL_MS)
            continue;
        bool const sameGroup = myGroupGuid && ev.groupGuid && ev.groupGuid == myGroupGuid;
        bool const isMyMaster = myMasterGuid && ev.playerGuid == myMasterGuid;
        if (!sameGroup && !isMyMaster)
            continue;
        if (ev.mapId != mapId || ev.instanceId != instId || (ev.phaseMask & phase) == 0)
            continue;
        float const dx = ev.x - bx;
        float const dy = ev.y - by;
        float const dz = ev.z - bz;
        if (dx * dx + dy * dy <= FOLLOW_JUMP_RANGE_SQ && std::fabs(dz) <= 10.0f)
            return ev.jumpTimeMs;
    }
    return 0;
}

bool IsBaseMotionSafe(Player* bot, PlayerbotAI* ai, bool allowMounted)
{
    if (!bot || !ai || !bot->IsInWorld() || !bot->IsAlive() || !bot->GetSession())
        return false;
    if (bot->IsInCombat() || bot->InBattleground() || bot->IsInFlight() || bot->IsBeingTeleported())
        return false;
    Map const* map = bot->GetMap();
    if (!map || map->Instanceable())
        return false;
    if (!allowMounted && bot->IsMounted())
        return false;
    if (bot->IsFlying() || bot->isSwimming() || bot->IsInWater() || bot->IsUnderWater() || bot->GetVehicle())
        return false;
    if (bot->IsNonMeleeSpellCast(true) || bot->GetTrader() || bot->isAFK() || bot->IsSitState() || bot->GetLootGUID())
        return false;
    if (bot->HasUnitState(UNIT_STATE_CONFUSED | UNIT_STATE_FLEEING | UNIT_STATE_IN_FLIGHT | UNIT_STATE_ROOT |
                          UNIT_STATE_STUNNED | UNIT_STATE_DISTRACTED | UNIT_STATE_CHARGING))
        return false;
    if (ai->HasActiveSocialPlan())
        return false;
    return true;
}

bool ValidateLandingPoint(Player* bot, float landX, float landY, float expectedZ, float& outLandZ)
{
    Map const* map = bot->GetMap();
    if (!map)
        return false;

    uint32 const phase = bot->GetPhaseMask();
    float const bx = bot->GetPositionX();
    float const by = bot->GetPositionY();
    float const bz = bot->GetPositionZ();
    float const colH = bot->GetCollisionHeight();

    // Sample 4 fractions (0.25, 0.50, 0.75, 1.00) only for the final candidate (<= 1-2 bots/sec server-wide)
    // to reject stairs, narrow walls, drops, bridges, and water boundaries cleanly.
    float prevZ = bz;
    float finalZ = bz;
    constexpr float kFracs[4] = {0.25f, 0.50f, 0.75f, 1.00f};
    for (float const f : kFracs)
    {
        float const sx = bx + (landX - bx) * f;
        float const sy = by + (landY - by) * f;
        float const refZ = bz + (expectedZ - bz) * f;
        float const sz = map->GetHeight(phase, sx, sy, refZ + 1.5f, true, 4.0f);
        if (sz <= INVALID_HEIGHT)
            return false;
        if (std::fabs(sz - prevZ) > 0.35f || std::fabs(sz - bz) > 0.50f)
            return false;
        if (map->IsInWater(phase, sx, sy, sz, colH))
            return false;
        prevZ = sz;
        finalZ = sz;
    }

    if (!bot->IsWithinLOS(landX, landY, finalZ + 1.0f))
        return false;

    outLandZ = finalZ;
    return true;
}

uint32 RollHopCooldownMs()
{
    uint32 const minCd = std::max<uint32>(3000u, sPlayerbotAIConfig.HumanMotionMinCooldownMs);
    uint32 const maxCd = std::max<uint32>(minCd, sPlayerbotAIConfig.HumanMotionMaxCooldownMs);
    return urand(minCd, maxCd);
}

bool LaunchForwardHopAlongVector(Player* bot, HumanMotion::State& state, float dirX, float dirY, float dirZ,
                                 float segDist, float speed, float destX, float destY, float destZ,
                                 uint32 viewerGuid, uint32 nowMs, uint8 hopKind)
{
    // hopKind: 0 = runHop, 1 = chainHop, 2 = followHop
    bool const mounted = bot->IsMounted();
    float const airTime = mounted ? MOUNT_AIR_TIME_S : FOOT_AIR_TIME_S;
    float const speedZ = mounted ? MOUNT_SPEED_Z : FOOT_SPEED_Z;
    float const maxDist = mounted ? 9.5f : 6.2f;
    float const hopDist = std::clamp(speed * airTime, 3.0f, maxDist);

    if (segDist < hopDist + 2.0f)
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    float const invSeg = 1.0f / segDist;
    float const landX = bot->GetPositionX() + dirX * invSeg * hopDist;
    float const landY = bot->GetPositionY() + dirY * invSeg * hopDist;
    float const expectedZ = bot->GetPositionZ() + dirZ * invSeg * hopDist;

    float landZ = 0.0f;
    if (!ValidateLandingPoint(bot, landX, landY, expectedZ, landZ))
    {
        g_stats.rejectTerrain.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (!TryConsumeHopBudget(viewerGuid, nowMs))
    {
        g_stats.rejectRateLimit.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bot->GetMotionMaster()->MoveJump(landX, landY, landZ, speed, speedZ, HUMAN_HOP_MOTION_ID);
    uint32 const newSplineId = bot->movespline ? bot->movespline->GetId() : 0u;

    state.savedMapId = bot->GetMapId();
    state.savedDestX = destX;
    state.savedDestY = destY;
    state.savedDestZ = destZ;
    state.hopHasSavedDest = true;
    state.activeHop = true;
    state.hopSplineId = newSplineId;
    state.hopStartedMs = nowMs;
    state.hopExpectedMs = static_cast<uint32>(airTime * 1000.0f);
    state.nextHopAllowedAtMs = nowMs + RollHopCooldownMs();

    if (hopKind == 1)
        g_stats.chainHops.fetch_add(1, std::memory_order_relaxed);
    else if (hopKind == 2)
        g_stats.followHops.fetch_add(1, std::memory_order_relaxed);
    else
        g_stats.runHops.fetch_add(1, std::memory_order_relaxed);
    return true;
}

bool TryLaunchCurrentSplineHop(Player* bot, HumanMotion::State& state, uint32 viewerGuid, uint32 nowMs,
                               Personality const& persona, bool allowChainRoll, uint8 hopKind)
{
    if (!bot->IsOutdoors())
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!bot->movespline || !bot->movespline->Initialized() || bot->movespline->Finalized() ||
        bot->movespline->isFalling() || bot->movespline->isCyclic() || bot->movespline->isBoarding() ||
        bot->movespline->onTransport)
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    float speed = bot->movespline->Velocity();
    if (speed <= 0.1f)
        speed = bot->GetSpeed(MOVE_RUN);
    if (speed < 5.5f || (!bot->IsMounted() && speed > 11.5f) || (bot->IsMounted() && speed > 16.5f))
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    G3D::Vector3 const nextPt = bot->movespline->CurrentDestination();
    G3D::Vector3 const finalPt = bot->movespline->FinalDestination();
    float const dx = nextPt.x - bot->GetPositionX();
    float const dy = nextPt.y - bot->GetPositionY();
    float const dz = nextPt.z - bot->GetPositionZ();
    float const segDist = std::sqrt(dx * dx + dy * dy);
    if (segDist < 5.0f)
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    float const segAngle = std::atan2(dy, dx);
    if (std::fabs(SignedAngleDiff(segAngle, bot->GetOrientation())) > STRAIGHT_SEG_MAX_YAW_RAD)
    {
        g_stats.rejectGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (!LaunchForwardHopAlongVector(bot, state, dx, dy, dz, segDist, speed, finalPt.x, finalPt.y, finalPt.z,
                                     viewerGuid, nowMs, hopKind))
        return false;

    if (allowChainRoll && !bot->IsMounted() && persona.maxChain > 0 && urand(1, 100) <= persona.chainChance)
        state.pendingChain = (persona.maxChain >= 2 && urand(1, 100) <= 25) ? 2 : 1;
    else
        state.pendingChain = 0;
    return true;
}

void ResumeSavedPointMove(Player* bot, float x, float y, float z, bool generatePath)
{
    bot->GetMotionMaster()->MovePoint(0, x, y, z, FORCED_MOVEMENT_NONE, 0.0f, 0.0f, generatePath, false);
}
}  // namespace

namespace HumanMotion
{
void UpdateViewerSnapshot()
{
    if (!sPlayerbotAIConfig.HumanMotionEnabled)
        return;

    uint32 const nowMs = getMSTime();
    std::vector<Player*> const players = sRandomPlayerbotMgr.GetPlayers();
    uint32 const secNow = nowMs / 1000u;

    std::lock_guard<std::mutex> lock(g_viewerMutex);
    if (g_viewersUpdatedMs && getMSTimeDiff(g_viewersUpdatedMs, nowMs) < VIEWER_CACHE_TTL_MS)
        return;

    std::vector<ViewerAnchor> prev;
    prev.swap(g_viewers);
    g_viewersUpdatedMs = nowMs;

    g_viewers.reserve(players.size());
    for (Player* rp : players)
    {
        if (!rp || !rp->IsInWorld() || !IsRealPlayer(rp))
            continue;
        if (rp->IsGameMaster() && !rp->isGMVisible())
            continue;
        Map const* map = rp->GetMap();
        if (!map || map->Instanceable())
            continue;

        ViewerAnchor anchor;
        anchor.viewerGuid = rp->GetGUID().GetCounter();
        anchor.mapId = rp->GetMapId();
        anchor.instanceId = rp->GetInstanceId();
        anchor.phaseMask = rp->GetPhaseMask();
        anchor.x = rp->GetPositionX();
        anchor.y = rp->GetPositionY();
        anchor.z = rp->GetPositionZ();
        anchor.secBucket = secNow;
        anchor.hopsThisSec = 0;
        anchor.botsCheckedThisWindow = 0;

        for (ViewerAnchor const& old : prev)
        {
            if (old.viewerGuid == anchor.viewerGuid && old.secBucket == secNow)
            {
                anchor.hopsThisSec = old.hopsThisSec;
                break;
            }
        }
        g_viewers.push_back(anchor);
    }
}

void OnRealPlayerJump(Player* realPlayer)
{
    if (!realPlayer || !realPlayer->IsInWorld() || !realPlayer->IsAlive() || realPlayer->IsInCombat())
        return;
    if (!sPlayerbotAIConfig.HumanMotionEnabled || !sPlayerbotAIConfig.HumanMotionFollowJumpEnabled)
        return;
    Map const* map = realPlayer->GetMap();
    if (!map || map->Instanceable() || realPlayer->InBattleground())
        return;

    uint32 const nowMs = getMSTime();
    uint32 const pGuid = realPlayer->GetGUID().GetCounter();
    uint32 const gGuid = realPlayer->GetGroup() ? realPlayer->GetGroup()->GetGUID().GetCounter() : 0u;

    // Record pure POD event only (zero traversal of Group/PlayerbotMgr/other Player objects on this thread).
    std::lock_guard<std::mutex> lock(g_realJumpMutex);
    g_recentRealJumps.erase(
        std::remove_if(g_recentRealJumps.begin(), g_recentRealJumps.end(),
                       [nowMs](RealJumpEvent const& ev) { return getMSTimeDiff(ev.jumpTimeMs, nowMs) > REAL_JUMP_TTL_MS; }),
        g_recentRealJumps.end());

    for (RealJumpEvent& ev : g_recentRealJumps)
    {
        if (ev.playerGuid == pGuid)
        {
            if (getMSTimeDiff(ev.jumpTimeMs, nowMs) < REAL_JUMP_THROTTLE_MS)
                return;
            ev.groupGuid = gGuid;
            ev.mapId = realPlayer->GetMapId();
            ev.instanceId = realPlayer->GetInstanceId();
            ev.phaseMask = realPlayer->GetPhaseMask();
            ev.x = realPlayer->GetPositionX();
            ev.y = realPlayer->GetPositionY();
            ev.z = realPlayer->GetPositionZ();
            ev.jumpTimeMs = nowMs ? nowMs : 1u;
            return;
        }
    }

    if (g_recentRealJumps.size() >= 64)
        g_recentRealJumps.erase(g_recentRealJumps.begin());

    RealJumpEvent ev;
    ev.playerGuid = pGuid;
    ev.groupGuid = gGuid;
    ev.mapId = realPlayer->GetMapId();
    ev.instanceId = realPlayer->GetInstanceId();
    ev.phaseMask = realPlayer->GetPhaseMask();
    ev.x = realPlayer->GetPositionX();
    ev.y = realPlayer->GetPositionY();
    ev.z = realPlayer->GetPositionZ();
    ev.jumpTimeMs = nowMs ? nowMs : 1u;
    g_recentRealJumps.push_back(ev);
}

bool HasNearbyRealViewer(Player const* bot)
{
    if (!bot || !bot->IsInWorld())
        return false;
    return FindMatchingViewerGuid(bot, false) != 0;
}

void ClearForSocialAction(Player* bot, State& state)
{
    CancelOwnedHopSpline(bot, state);
    state.activeHop = false;
    state.hopHasSavedDest = false;
    state.hopSplineId = 0;
    state.pendingChain = 0;
    state.pendingFollowJumpAtMs = 0;
    state.pendingTurnMove = false;
    state.listenActive = false;
    state.listenHadMove = false;
    state.listenTarget.Clear();
}

bool TryDeferTurnBeforeMove(Player* bot, PlayerbotAI* ai, State& state, float x, float y, float z, bool generatePath)
{
    if (!sPlayerbotAIConfig.HumanMotionEnabled || !sPlayerbotAIConfig.HumanMotionTurnBeforeMoveEnabled)
        return false;
    if (!bot || !ai || !sRandomPlayerbotMgr.IsRandomBot(bot))
        return false;
    if (state.activeHop || state.pendingTurnMove || state.listenActive)
        return false;
    if (bot->isMoving() || !IsBaseMotionSafe(bot, ai, true))
        return false;
    if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE)
        return false;

    float const dx = x - bot->GetPositionX();
    float const dy = y - bot->GetPositionY();
    if (dx * dx + dy * dy < 9.0f)  // < 3 yd short step: no pivot delay
        return false;

    float const targetAngle = bot->GetAngle(x, y);
    if (std::fabs(SignedAngleDiff(targetAngle, bot->GetOrientation())) <= TURN_TRIGGER_RAD)
        return false;

    uint32 const nowMs = getMSTime();
    if (state.lastTurnDelayAtMs && getMSTimeDiff(state.lastTurnDelayAtMs, nowMs) < TURN_COOLDOWN_MS)
        return false;
    if (!FindMatchingViewerGuid(bot, false))
        return false;

    bot->GetMotionMaster()->Clear();
    bot->SetFacingTo(targetAngle);
    state.pendingTurnMove = true;
    state.pendingTurnResumeAtMs = nowMs + urand(160, 240);
    state.lastTurnDelayAtMs = nowMs;
    state.turnMapId = bot->GetMapId();
    state.turnDestX = x;
    state.turnDestY = y;
    state.turnDestZ = z;
    state.turnGeneratePath = generatePath;
    g_stats.turnDelays.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void StartListenTurn(Player* bot, PlayerbotAI* ai, State& state, Player* speaker)
{
    if (!sPlayerbotAIConfig.HumanMotionEnabled || !sPlayerbotAIConfig.HumanMotionListenTurnEnabled)
        return;
    if (!bot || !ai || !speaker || !sRandomPlayerbotMgr.IsRandomBot(bot))
        return;
    if (state.activeHop || !IsBaseMotionSafe(bot, ai, true))
        return;
    if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE)
        return;
    if (!bot->IsWithinDistInMap(speaker, 25.0f))
        return;

    uint32 const nowMs = getMSTime();
    if (!state.listenActive)
    {
        state.listenHadMove = false;
        if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE && bot->movespline &&
            bot->movespline->Initialized() && !bot->movespline->Finalized())
        {
            G3D::Vector3 const dest = bot->movespline->FinalDestination();
            state.listenMapId = bot->GetMapId();
            state.listenDestX = dest.x;
            state.listenDestY = dest.y;
            state.listenDestZ = dest.z;
            state.listenHadMove = true;
        }
        bot->StopMovingOnCurrentPos();
        g_stats.listenTurns.fetch_add(1, std::memory_order_relaxed);
    }

    state.pendingTurnMove = false;
    state.listenActive = true;
    state.listenUntilMs = nowMs + LISTEN_WATCHDOG_MS;
    state.listenTarget = speaker->GetGUID();
    bot->SetFacingToObject(speaker);
}

bool Tick(Player* bot, PlayerbotAI* ai, State& state, uint32 /*elapsed*/)
{
    if (!bot || !ai)
        return false;

    uint32 const nowMs = getMSTime();

    // 1. Handle active hop landing & seamless resume / chain-hop
    if (state.activeHop)
    {
        bool const allowMounted = sPlayerbotAIConfig.HumanMotionMountedJumpEnabled;
        MovementGeneratorType const ctrlType = bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED);
        MovementGeneratorType const activeType = bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE);
        uint32 const currentSplineId = bot->movespline ? bot->movespline->GetId() : 0u;

        // Abort cleanly if combat/stun/teleport/social-plan interrupted us
        if (!sPlayerbotAIConfig.HumanMotionEnabled || !IsBaseMotionSafe(bot, ai, allowMounted))
        {
            CancelOwnedHopSpline(bot, state);
            state.activeHop = false;
            state.hopHasSavedDest = false;
            state.hopSplineId = 0;
            state.pendingChain = 0;
            g_stats.resumesAborted.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        // If another system replaced MOTION_SLOT_CONTROLLED (e.g. knockback/fear/charge), yield immediately without overwriting
        bool const isOurSpline = ctrlType == EFFECT_MOTION_TYPE && (!state.hopSplineId || currentSplineId == state.hopSplineId);
        if (ctrlType != NULL_MOTION_TYPE && !isOurSpline)
        {
            state.activeHop = false;
            state.hopHasSavedDest = false;
            state.hopSplineId = 0;
            state.pendingChain = 0;
            g_stats.resumesAborted.fetch_add(1, std::memory_order_relaxed);
            return false;
        }

        bool const timedOut = getMSTimeDiff(state.hopStartedMs, nowMs) >= state.hopExpectedMs + 250u;
        if (isOurSpline && !timedOut)
            return true;

        if (isOurSpline && timedOut)
            CancelOwnedHopSpline(bot, state);

        // Landed cleanly (controlled slot is now empty)
        state.activeHop = false;
        state.hopSplineId = 0;
        bool const hasDest = state.hopHasSavedDest && state.savedMapId == bot->GetMapId() &&
                             (activeType == NULL_MOTION_TYPE || activeType == POINT_MOTION_TYPE);
        float const destX = state.savedDestX;
        float const destY = state.savedDestY;
        float const destZ = state.savedDestZ;
        state.hopHasSavedDest = false;

        if (hasDest)
        {
            float const dx = destX - bot->GetPositionX();
            float const dy = destY - bot->GetPositionY();
            float const dz = destZ - bot->GetPositionZ();
            float const remDist = std::sqrt(dx * dx + dy * dy);

            // Optional 2nd/3rd chain hop if remaining straight distance & terrain allow
            if (state.pendingChain > 0 && remDist > 6.5f && bot->IsOutdoors())
            {
                float const segAngle = std::atan2(dy, dx);
                if (std::fabs(SignedAngleDiff(segAngle, bot->GetOrientation())) <= STRAIGHT_SEG_MAX_YAW_RAD)
                {
                    if (uint32 const viewerGuid = FindMatchingViewerGuid(bot, false))
                    {
                        float const runSpeed = bot->GetSpeed(MOVE_RUN);
                        --state.pendingChain;
                        if (LaunchForwardHopAlongVector(bot, state, dx, dy, dz, remDist, runSpeed, destX, destY, destZ,
                                                        viewerGuid, nowMs, 1))
                            return true;
                    }
                }
            }
            state.pendingChain = 0;

            if (remDist > 2.2f)
            {
                ResumeSavedPointMove(bot, destX, destY, destZ, true);
                g_stats.resumesOk.fetch_add(1, std::memory_order_relaxed);
            }
        }
        else
        {
            state.pendingChain = 0;
        }
        return false;
    }

    // 2. Handle 0.2s turn-before-move pivot release
    if (state.pendingTurnMove)
    {
        if (!sPlayerbotAIConfig.HumanMotionEnabled || !IsBaseMotionSafe(bot, ai, true) ||
            state.turnMapId != bot->GetMapId() ||
            bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE)
        {
            state.pendingTurnMove = false;
            return false;
        }
        if (TimeNotReached(nowMs, state.pendingTurnResumeAtMs))
            return true;

        state.pendingTurnMove = false;
        ResumeSavedPointMove(bot, state.turnDestX, state.turnDestY, state.turnDestZ, state.turnGeneratePath);
        return false;
    }

    // 3. Handle brief listen-turn watchdog on whisper / named / selected say
    if (state.listenActive)
    {
        if (!sPlayerbotAIConfig.HumanMotionEnabled || !IsBaseMotionSafe(bot, ai, true) ||
            bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE)
        {
            state.listenActive = false;
            state.listenHadMove = false;
            state.listenTarget.Clear();
            return false;
        }
        if (TimeNotReached(nowMs, state.listenUntilMs))
            return true;

        bool const resumeMove = state.listenHadMove && state.listenMapId == bot->GetMapId();
        float const lx = state.listenDestX;
        float const ly = state.listenDestY;
        float const lz = state.listenDestZ;
        state.listenActive = false;
        state.listenHadMove = false;
        state.listenTarget.Clear();

        if (resumeMove)
        {
            float const dx = lx - bot->GetPositionX();
            float const dy = ly - bot->GetPositionY();
            if (dx * dx + dy * dy > 4.0f)
                ResumeSavedPointMove(bot, lx, ly, lz, true);
        }
        return false;
    }

    // 4. Execute scheduled contagious follow-jump when its 0.3-0.8s reaction delay matures
    if (state.pendingFollowJumpAtMs)
    {
        if (TimeNotReached(nowMs, state.pendingFollowJumpAtMs))
            return false;

        state.pendingFollowJumpAtMs = 0;
        if (!sPlayerbotAIConfig.HumanMotionEnabled || !sPlayerbotAIConfig.HumanMotionFollowJumpEnabled)
            return false;
        if (!IsBaseMotionSafe(bot, ai, false) || !bot->IsOutdoors())
            return false;
        if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE)
            return false;

        uint32 const viewerGuid = FindMatchingViewerGuid(bot, false);
        if (!viewerGuid)
            return false;

        if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) == POINT_MOTION_TYPE && !bot->IsWalking())
        {
            Personality const persona = GetPersonality(bot);
            if (TryLaunchCurrentSplineHop(bot, state, viewerGuid, nowMs, persona, false, 2))
                return true;
        }
        if (!bot->isMoving() && TryConsumeHopBudget(viewerGuid, nowMs))
        {
            float const o = bot->GetOrientation();
            float const tx = bot->GetPositionX() + std::cos(o) * 0.28f;
            float const ty = bot->GetPositionY() + std::sin(o) * 0.28f;
            float const tz = bot->GetPositionZ();
            bot->GetMotionMaster()->MoveJump(tx, ty, tz, 0.36f, FOOT_SPEED_Z, HUMAN_HOP_MOTION_ID);
            state.activeHop = true;
            state.hopHasSavedDest = false;
            state.hopSplineId = bot->movespline ? bot->movespline->GetId() : 0u;
            state.pendingChain = 0;
            state.hopStartedMs = nowMs;
            state.hopExpectedMs = static_cast<uint32>(FOOT_AIR_TIME_S * 1000.0f);
            state.nextHopAllowedAtMs = nowMs + RollHopCooldownMs();
            g_stats.followHops.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        return false;
    }

    // 5. Wraparound-safe periodic throttle (immune to large frame diffs)
    if (!sPlayerbotAIConfig.HumanMotionEnabled)
        return false;
    if (state.nextCheckAtMs && TimeNotReached(nowMs, state.nextCheckAtMs))
        return false;
    state.nextCheckAtMs = nowMs + CHECK_INTERVAL_MS;

    // 5a. Poll contagious follow-jump POD snapshot safely on bot's own map thread
    if (sPlayerbotAIConfig.HumanMotionFollowJumpEnabled && (bot->GetGroup() || ai->GetMaster()))
    {
        if (uint32 const jumpMs = FindRecentTeammateJumpMs(bot, ai, nowMs, state.lastSeenRealJumpMs))
        {
            state.lastSeenRealJumpMs = jumpMs;
            if (IsBaseMotionSafe(bot, ai, false) && bot->IsOutdoors())
            {
                Personality const persona = GetPersonality(bot);
                if (urand(1, 100) <= persona.followJumpChance)
                {
                    uint32 const targetMs = nowMs + urand(300, 800);
                    state.pendingFollowJumpAtMs = targetMs ? targetMs : 1u;
                    return false;
                }
            }
        }
    }

    // 5b. Passive auto running-jump on straight outdoor PointMovement segments
    if (!sPlayerbotAIConfig.HumanMotionRunJumpEnabled)
        return false;
    if (state.nextHopAllowedAtMs && TimeNotReached(nowMs, state.nextHopAllowedAtMs))
        return false;
    if (!sRandomPlayerbotMgr.IsRandomBot(bot))
        return false;

    Personality const persona = GetPersonality(bot);
    if (persona.runJumpChance == 0)
        return false;

    bool const allowMounted = sPlayerbotAIConfig.HumanMotionMountedJumpEnabled;
    if (!IsBaseMotionSafe(bot, ai, allowMounted))
        return false;
    if (bot->IsWalking())
        return false;
    if (bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_CONTROLLED) != NULL_MOTION_TYPE ||
        bot->GetMotionMaster()->GetMotionSlotType(MOTION_SLOT_ACTIVE) != POINT_MOTION_TYPE)
        return false;

    // Roll cheap personality probability BEFORE checking viewers or terrain
    if (urand(1, 100) > persona.runJumpChance)
    {
        state.nextHopAllowedAtMs = nowMs + urand(2000, 4500);
        return false;
    }

    uint32 const viewerGuid = FindMatchingViewerGuid(bot, true);
    if (!viewerGuid)
    {
        g_stats.rejectNoViewer.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    if (TryLaunchCurrentSplineHop(bot, state, viewerGuid, nowMs, persona, true, 0))
        return true;

    state.nextHopAllowedAtMs = nowMs + urand(1500, 3000);
    return false;
}

StatsSnapshot GetStats()
{
    StatsSnapshot snap;
    snap.runHops = g_stats.runHops.load(std::memory_order_relaxed);
    snap.chainHops = g_stats.chainHops.load(std::memory_order_relaxed);
    snap.followHops = g_stats.followHops.load(std::memory_order_relaxed);
    snap.turnDelays = g_stats.turnDelays.load(std::memory_order_relaxed);
    snap.listenTurns = g_stats.listenTurns.load(std::memory_order_relaxed);
    snap.resumesOk = g_stats.resumesOk.load(std::memory_order_relaxed);
    snap.resumesAborted = g_stats.resumesAborted.load(std::memory_order_relaxed);
    snap.rejectNoViewer = g_stats.rejectNoViewer.load(std::memory_order_relaxed);
    snap.rejectRateLimit = g_stats.rejectRateLimit.load(std::memory_order_relaxed);
    snap.rejectGeometry = g_stats.rejectGeometry.load(std::memory_order_relaxed);
    snap.rejectTerrain = g_stats.rejectTerrain.load(std::memory_order_relaxed);
    return snap;
}

std::string FormatStats()
{
    StatsSnapshot const s = GetStats();
    std::ostringstream out;
    out << "HumanMotion[" << (sPlayerbotAIConfig.HumanMotionEnabled ? "ON" : "OFF")
        << " run=" << (sPlayerbotAIConfig.HumanMotionRunJumpEnabled ? 1 : 0)
        << " mount=" << (sPlayerbotAIConfig.HumanMotionMountedJumpEnabled ? 1 : 0)
        << " follow=" << (sPlayerbotAIConfig.HumanMotionFollowJumpEnabled ? 1 : 0)
        << " turn=" << (sPlayerbotAIConfig.HumanMotionTurnBeforeMoveEnabled ? 1 : 0)
        << " listen=" << (sPlayerbotAIConfig.HumanMotionListenTurnEnabled ? 1 : 0) << "]"
        << " runHops=" << s.runHops << " chainHops=" << s.chainHops
        << " followHops=" << s.followHops << " turnDelays=" << s.turnDelays
        << " listenTurns=" << s.listenTurns << " resumesOk=" << s.resumesOk
        << " resumesAborted=" << s.resumesAborted << " rejNoViewer=" << s.rejectNoViewer
        << " rejRate=" << s.rejectRateLimit << " rejGeom=" << s.rejectGeometry
        << " rejTerrain=" << s.rejectTerrain;
    return out.str();
}
}  // namespace HumanMotion
