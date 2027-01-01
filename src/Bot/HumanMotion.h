/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_HUMANMOTION_H
#define PLAYERBOTS_HUMANMOTION_H

#include <string>

#include "Define.h"
#include "ObjectGuid.h"

class Player;
class PlayerbotAI;

namespace HumanMotion
{
struct State
{
    // Wraparound-safe absolute deadlines (all fields accessed solely on the bot's own UpdateAI thread)
    uint32 nextCheckAtMs = 0;
    uint32 nextHopAllowedAtMs = 0;
    uint32 lastTurnDelayAtMs = 0;

    // Active running/chaining stride hop state (resumes saved destination cleanly on landing)
    bool activeHop = false;
    bool hopHasSavedDest = false;
    uint32 hopSplineId = 0;
    uint32 hopStartedMs = 0;
    uint32 hopExpectedMs = 0;
    uint32 savedMapId = 0;
    float savedDestX = 0.0f;
    float savedDestY = 0.0f;
    float savedDestZ = 0.0f;
    uint8 pendingChain = 0;

    // Contagious follow-jump state (polled safely from POD jump snapshot on bot's own map thread)
    uint32 lastSeenRealJumpMs = 0;
    uint32 pendingFollowJumpAtMs = 0;

    // Brief natural turn-before-move pivot when starting from rest with >120 deg turn
    bool pendingTurnMove = false;
    uint32 pendingTurnResumeAtMs = 0;
    uint32 turnMapId = 0;
    float turnDestX = 0.0f;
    float turnDestY = 0.0f;
    float turnDestZ = 0.0f;
    bool turnGeneratePath = true;

    // Brief face-player pause while AI thinks on whisper / named / selected say (2.8s watchdog)
    bool listenActive = false;
    bool listenHadMove = false;
    uint32 listenUntilMs = 0;
    uint32 listenMapId = 0;
    float listenDestX = 0.0f;
    float listenDestY = 0.0f;
    float listenDestZ = 0.0f;
    ObjectGuid listenTarget;
};

struct StatsSnapshot
{
    uint64 runHops = 0;
    uint64 chainHops = 0;
    uint64 followHops = 0;
    uint64 turnDelays = 0;
    uint64 listenTurns = 0;
    uint64 resumesOk = 0;
    uint64 resumesAborted = 0;
    uint64 rejectNoViewer = 0;
    uint64 rejectRateLimit = 0;
    uint64 rejectGeometry = 0;
    uint64 rejectTerrain = 0;
};

// World-thread only: refreshes real-player viewer POD cache once every 500ms.
void UpdateViewerSnapshot();

// World-thread only (CanPacketReceive): records a plain POD jump event for real player (zero cross-thread object access).
void OnRealPlayerJump(Player* realPlayer);

// Main tick hook called from PlayerbotAI::UpdateAI (bot's own map thread).
// Returns true only when temporarily holding motion (active hop, 0.2s turn pivot, or brief listen turn).
bool Tick(Player* bot, PlayerbotAI* ai, State& state, uint32 elapsed);

// Called from MovementAction::DoMovePoint for stationary >120-degree pivots.
bool TryDeferTurnBeforeMove(Player* bot, PlayerbotAI* ai, State& state, float x, float y, float z, bool generatePath);

// Called from LLMChatterPlayer on whisper / named / selected say to face the speaker while AI thinks.
void StartListenTurn(Player* bot, PlayerbotAI* ai, State& state, Player* speaker);

// Immediately clears listen/turn/hop state (and safely expires our own hop spline if active) when SocialPlan takes over.
void ClearForSocialAction(Player* bot, State& state);

// Fast O(real players) thread-safe check whether any visible real player is within sight range.
bool HasNearbyRealViewer(Player const* bot);

StatsSnapshot GetStats();
std::string FormatStats();
}  // namespace HumanMotion

#endif
