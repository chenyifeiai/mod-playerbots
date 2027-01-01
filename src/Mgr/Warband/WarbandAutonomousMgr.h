/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_WARBAND_AUTONOMOUS_MGR_H
#define PLAYERBOTS_WARBAND_AUTONOMOUS_MGR_H

#include "ObjectGuid.h"
#include "PlayerbotMgr.h"
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class ChatHandler;
class Player;

enum WarbandAutonomousMode : uint8
{
    WARBAND_AUTO_MODE_PINNED    = 0, // 定点休整（不自主上线）
    WARBAND_AUTO_MODE_ADVENTURE = 1, // 自主历练（野外任务/打怪/自理买卖修装学技能）
    WARBAND_AUTO_MODE_GATHER    = 2  // 自主采集与日常（等级追平大号或切采集日常）
};

struct WarbandAutonomousRecord
{
    uint32 guidLow = 0;
    uint32 accountId = 0;
    uint8 mode = WARBAND_AUTO_MODE_PINNED;
    uint32 energySec = 0;
    uint8 maxOwnerLevel = 80;
    uint64 lastHumanLogoutAt = 0;
    uint32 lastMap = 0;
    uint32 lastZone = 0;
    uint8 lastLevel = 1;
    uint8 returnHomePending = 0;
};

class WarbandAutonomousMgr : public PlayerbotHolder
{
public:
    static WarbandAutonomousMgr& instance()
    {
        static WarbandAutonomousMgr inst;
        return inst;
    }

    void Initialize();
    void ReloadConfig();
    void SyncFromDB();

    void UpdateAIInternal(uint32 elapsed, bool minimal = false) override;

    // Lifecycle hooks for real human logins/logouts and SecureLogin takeover
    void OnHumanPlayerLogin(Player* player);
    void OnHumanPlayerLogout(Player* player);
    void NotifyHumanTakeover(ObjectGuid guid);
    void FlushAccountBotsToDB(uint32 accountId);

    // Seamless bidirectional ownership handoff with PlayerbotMgr (zero relog pop-in)
    bool TryAdoptFromMaster(Player* master, Player* bot);
    bool HandOffToMaster(Player* bot, Player* master);

    // Routing predicates for PlayerbotHolder / AiFactory / PlayerbotAI / Security
    bool IsPendingOrManaged(ObjectGuid guid) const;
    bool IsAutonomousAlt(Player const* player) const;
    uint8 GetAutonomousMode(Player const* player) const;
    bool HasSameAccountHumanInGroup(Player const* bot) const;
    bool CanAcceptGroupInviteFrom(Player* bot, Player* inviter) const;
    void EnforceStrangerGroupGuardrails(Player* bot, char const* reasonMsg = nullptr);

    // Level cap gate for solo offline/autonomous XP
    bool ShouldClampAutonomousXP(Player* bot);

    // Open-world real rendezvous (Hearthstone + real DBC flight path + mount, zero fake teleport)
    void UpdateMasterRendezvous();

    // Circuit breaker & console/GM inspection
    bool IsCircuitBreakerOpen() const { return m_circuitOpen; }
    void SetForceCircuitBreaker(bool force);
    bool IsForceCircuitBreaker() const { return m_forceCircuitTest; }
    bool SetCharacterAutonomousMode(std::string const& charName, uint8 mode, int32 energyOverrideSec, std::string& outMsg);
    std::string FormatStatusReport() const;
    bool HandleConsoleCommand(ChatHandler* handler, char const* args);

protected:
    void OnBotLoginInternal(Player* const bot) override;

private:
    WarbandAutonomousMgr();
    ~WarbandAutonomousMgr() override = default;

    void EnsureSchema();
    double ReadSystemLoadAvg1m() const;
    uint32 CountHeadlessInstanceBots() const;
    uint32 GetEffectivePoolCap(uint32& outInstanceUsed) const;
    uint32 CountAccountActiveOrPending(uint32 accountId) const;
    bool IsAccountHumanOnline(uint32 accountId) const;
    void RefreshAccountMaxLevel(uint32 accountId, uint8 candidateLevel = 0);

    void EvaluateCircuitBreaker(uint64 now);
    uint32 ShedBotsForCircuitBreaker(uint32 maxToShed);
    void TickOnlineAutonomousBots(uint64 now, uint32 elapsedSec);
    void TickSpawnEligibleOfflineAlts(uint64 now);
    void FlushBotSummaryToDB(Player* bot, uint32 offlineDrainSec, bool forceSavePlayer);
    void RestAndLogoutExhaustedBot(Player* bot);
    void RefreshOnlineBotModeStrategies(Player* bot);
    void ProcessPendingAutoGatherShifts();

    bool TryBoardRealFlightTowards(Player* bot, Player* master, uint64 now);

    bool m_initialized = false;
    bool m_enabled = true;
    uint32 m_maxConcurrent = 100;
    uint32 m_maxPerAccount = 4;
    uint32 m_graceSeconds = 120;
    uint32 m_flushSeconds = 60;
    uint32 m_maxEnergySec = 14400; // Route B: default 4h offline energy cap
    double m_loadCircuitBreaker = 8.5;
    double m_loadRecover = 6.8;
    uint32 m_maxDiffMs = 180;
    uint32 m_spikeHardDiffMs = 750;

    bool m_circuitOpen = false;
    bool m_forceCircuitTest = false;
    uint64 m_circuitLastTripAt = 0;
    uint32 m_circuitTripCount = 0;
    uint32 m_totalShedCount = 0;
    double m_lastLoad1m = 0.0;
    uint32 m_lastMeanDiffMs = 0;
    uint32 m_lastMaxDiffMs = 0;

    uint32 m_accumMs = 0;
    uint64 m_lastSyncAt = 0;
    uint64 m_lastFlushAt = 0;

    std::unordered_map<uint32, WarbandAutonomousRecord> m_records; // guidLow -> record
    std::unordered_set<ObjectGuid> m_pendingLogins;
    std::unordered_map<uint32, uint64> m_takeoverHoldUntil;        // guidLow -> unix ts
    std::unordered_map<uint32, uint64> m_lastFlightAttemptAt;      // guidLow -> unix ts
    std::unordered_map<uint32, uint64> m_lastRendezvousHearthAt;   // guidLow -> unix ts
    std::unordered_map<uint32, uint64> m_lastRendezvousNoticeAt;   // guidLow -> unix ts
    std::mutex m_pendingModeRefreshMutex;
    std::unordered_set<uint32> m_pendingAutoGatherShiftGuids;
};

#define sWarbandAutonomousMgr WarbandAutonomousMgr::instance()

#endif
