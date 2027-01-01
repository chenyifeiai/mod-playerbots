/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "WarbandAutonomousMgr.h"
#include "BroadcastHelper.h"
#include "CharacterCache.h"
#include "Chat.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Group.h"
#include "LFGMgr.h"
#include "Log.h"
#include "Map.h"
#include "MotionMaster.h"
#include "ObjectAccessor.h"
#include "ObjectMgr.h"
#include "Player.h"
#include "PlayerbotAI.h"
#include "PlayerbotAIConfig.h"
#include "Playerbots.h"
#include "RandomPlayerbotMgr.h"
#include "SpellHistory.h"
#include "UpdateTime.h"
#include "World.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <queue>
#include <sstream>

namespace
{
    constexpr uint32 HOMESTEAD_MAP_ID = 920;
    constexpr uint32 SPELL_HEARTHSTONE = 8690;
    constexpr uint32 DEFAULT_STARTER_ENERGY_SEC = 7200; // 2h default floor when enabled without prior feast
    constexpr uint32 DEFAULT_MAX_ENERGY_CAP_SEC = 14400; // Route B default 4h offline cap
    constexpr uint32 MAX_FLIGHT_REIMBURSE_COPPER = 500000; // 50g hard safety cap per master-reimbursed flight

    std::string FormatCopperZh(uint32 copper)
    {
        uint32 const g = copper / 10000;
        uint32 const s = (copper % 10000) / 100;
        uint32 const c = copper % 100;
        std::ostringstream ss;
        if (g > 0)
            ss << g << "金";
        if (s > 0)
            ss << s << "银";
        if (c > 0 || (g == 0 && s == 0))
            ss << c << "铜";
        return ss.str();
    }

    // Compute exact real DBC taxi fare for a validated route without Dijkstra tie-breaker inflation.
    bool ComputeExactRouteTaxiCost(std::vector<uint32> const& route, uint32& outExactCost)
    {
        outExactCost = 0;
        if (route.size() < 2)
            return false;
        for (size_t i = 1; i < route.size(); ++i)
        {
            uint32 edgePath = 0;
            uint32 edgeCost = 0;
            sObjectMgr->GetTaxiPath(route[i - 1], route[i], edgePath, edgeCost);
            if (!edgePath)
                return false;
            if (edgeCost > static_cast<uint32>(MAX_MONEY_AMOUNT) - outExactCost)
                return false;
            outExactCost += edgeCost;
        }
        return true;
    }

    std::string GetLocalizedZoneName(uint32 zoneId)
    {
        if (AreaTableEntry const* area = sAreaTableStore.LookupEntry(zoneId))
        {
            std::string name = PlayerbotAI::GetLocalizedAreaName(area);
            if (!name.empty())
                return name;
        }
        return "野外营地";
    }

    std::string GetLocalizedTaxiNodeName(TaxiNodesEntry const* node)
    {
        if (!node)
            return "驿站";

        uint8 const loc = BroadcastHelper::GetLocale();
        if (loc < 16 && node->name[loc] && node->name[loc][0] != '\0')
            return node->name[loc];
        if (node->name[0] && node->name[0][0] != '\0')
            return node->name[0];
        return "飞行点";
    }

    // Shortest multi-hop taxi route on the same map for the bot's faction using DBC sTaxiPathSetBySource
    std::vector<uint32> BuildFactionTaxiRoute(Player const* bot, uint32 srcNode, uint32 dstNode, uint32& outTotalCost)
    {
        outTotalCost = 0;
        if (!bot || !srcNode || !dstNode || srcNode == dstNode)
            return {};

        TaxiNodesEntry const* srcEntry = sTaxiNodesStore.LookupEntry(srcNode);
        TaxiNodesEntry const* dstEntry = sTaxiNodesStore.LookupEntry(dstNode);
        if (!srcEntry || !dstEntry || srcEntry->map_id != dstEntry->map_id)
            return {};

        TeamId const team = bot->GetTeamId(true);
        uint32 const mapId = srcEntry->map_id;

        if (!sObjectMgr->GetTaxiMountDisplayId(srcNode, team, false) &&
            !(srcNode == 315 && bot->getClass() == CLASS_DEATH_KNIGHT))
            return {};

        using QueueElem = std::pair<uint32, uint32>; // (costSoFar, nodeId)
        std::priority_queue<QueueElem, std::vector<QueueElem>, std::greater<QueueElem>> pq;
        std::unordered_map<uint32, uint32> bestCost;
        std::unordered_map<uint32, uint32> parent;

        bestCost[srcNode] = 0;
        pq.emplace(0, srcNode);

        while (!pq.empty())
        {
            auto [costNow, u] = pq.top();
            pq.pop();

            if (u == dstNode)
                break;

            auto bestIt = bestCost.find(u);
            if (bestIt != bestCost.end() && costNow > bestIt->second)
                continue;

            auto srcIt = sTaxiPathSetBySource.find(u);
            if (srcIt == sTaxiPathSetBySource.end())
                continue;

            for (auto const& [v, pathEntry] : srcIt->second)
            {
                if (!pathEntry)
                    continue;

                TaxiNodesEntry const* vEntry = sTaxiNodesStore.LookupEntry(v);
                if (!vEntry || vEntry->map_id != mapId)
                    continue;

                if (!sObjectMgr->GetTaxiMountDisplayId(v, team, false) &&
                    !(v == 315 && bot->getClass() == CLASS_DEATH_KNIGHT))
                    continue;

                uint32 edgePath = 0;
                uint32 edgeCost = 0;
                sObjectMgr->GetTaxiPath(u, v, edgePath, edgeCost);
                if (!edgePath)
                    continue;

                uint32 const nextCost = costNow + (edgeCost > 0 ? edgeCost : 100);
                auto vBest = bestCost.find(v);
                if (vBest == bestCost.end() || nextCost < vBest->second)
                {
                    bestCost[v] = nextCost;
                    parent[v] = u;
                    pq.emplace(nextCost, v);
                }
            }
        }

        if (parent.find(dstNode) == parent.end())
            return {};

        std::vector<uint32> route;
        uint32 cur = dstNode;
        while (cur != srcNode)
        {
            route.push_back(cur);
            auto pIt = parent.find(cur);
            if (pIt == parent.end())
                return {};
            cur = pIt->second;
            if (route.size() > 32)
                return {};
        }
        route.push_back(srcNode);
        std::reverse(route.begin(), route.end());

        outTotalCost = bestCost[dstNode];
        return route;
    }
}

WarbandAutonomousMgr::WarbandAutonomousMgr() : PlayerbotHolder() {}

void WarbandAutonomousMgr::EnsureSchema()
{
    CharacterDatabase.DirectExecute(
        "CREATE TABLE IF NOT EXISTS `soulcore_warband_autonomous` ("
        "`guid` INT UNSIGNED NOT NULL PRIMARY KEY,"
        "`account_id` INT UNSIGNED NOT NULL,"
        "`mode` TINYINT UNSIGNED NOT NULL DEFAULT 0,"
        "`energy_sec` INT UNSIGNED NOT NULL DEFAULT 0,"
        "`max_owner_level` TINYINT UNSIGNED NOT NULL DEFAULT 80,"
        "`last_human_logout_at` BIGINT UNSIGNED NOT NULL DEFAULT 0,"
        "`last_map` INT UNSIGNED NOT NULL DEFAULT 0,"
        "`last_zone` INT UNSIGNED NOT NULL DEFAULT 0,"
        "`last_level` TINYINT UNSIGNED NOT NULL DEFAULT 1,"
        "`return_home_pending` TINYINT UNSIGNED NOT NULL DEFAULT 0,"
        "`loot_summary` VARCHAR(255) NOT NULL DEFAULT '',"
        "`updated_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP,"
        "KEY `idx_acc` (`account_id`),"
        "KEY `idx_mode_energy` (`mode`, `energy_sec`)"
        ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4");
}

void WarbandAutonomousMgr::ReloadConfig()
{
    m_enabled            = sConfigMgr->GetOption<bool>("Playerbots.WarbandAutonomous.Enable", true);
    m_maxConcurrent      = sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.MaxConcurrent", 100);
    m_maxPerAccount      = sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.MaxPerAccount", 4);
    m_graceSeconds       = sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.GraceSeconds", 120);
    m_flushSeconds       = std::max<uint32>(15, sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.FlushSeconds", 60));
    m_maxEnergySec       = std::clamp<uint32>(
        sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.MaxEnergySec", DEFAULT_MAX_ENERGY_CAP_SEC),
        1800, 28800);
    m_loadCircuitBreaker = static_cast<double>(sConfigMgr->GetOption<float>("Playerbots.WarbandAutonomous.LoadCircuitBreaker", 8.5f));
    m_loadRecover        = static_cast<double>(sConfigMgr->GetOption<float>("Playerbots.WarbandAutonomous.LoadRecover", 6.8f));
    m_maxDiffMs          = sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.MaxDiffMs", 180);
    m_spikeHardDiffMs    = sConfigMgr->GetOption<uint32>("Playerbots.WarbandAutonomous.SpikeHardDiffMs", 750);
}

void WarbandAutonomousMgr::Initialize()
{
    ReloadConfig();
    EnsureSchema();
    SyncFromDB();
    m_initialized = true;
    uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
    m_lastSyncAt = now;
    m_lastFlushAt = now;

    LOG_INFO("server.loading",
             "[WarbandAutonomous] Initialized: enabled={} maxConcurrent={} maxPerAccount={} grace={}s flush={}s loadBreaker={:.2f} maxMeanDiff={}ms spikeHardDiff={}ms records={}",
             m_enabled, m_maxConcurrent, m_maxPerAccount, m_graceSeconds, m_flushSeconds,
             m_loadCircuitBreaker, m_maxDiffMs, m_spikeHardDiffMs, m_records.size());
}

void WarbandAutonomousMgr::SyncFromDB()
{
    QueryResult res = CharacterDatabase.Query(
        "SELECT guid, account_id, mode, energy_sec, max_owner_level, last_human_logout_at, "
        "last_map, last_zone, last_level, return_home_pending "
        "FROM soulcore_warband_autonomous");

    std::unordered_set<uint32> seenGuids;
    std::vector<ObjectGuid> botsToRefreshMode;
    if (res)
    {
        do
        {
            Field* f = res->Fetch();
            WarbandAutonomousRecord rec;
            rec.guidLow           = f[0].Get<uint32>();
            rec.accountId         = f[1].Get<uint32>();
            rec.mode              = f[2].Get<uint8>();
            rec.energySec         = std::min<uint32>(m_maxEnergySec, f[3].Get<uint32>());
            rec.maxOwnerLevel     = std::max<uint8>(1, f[4].Get<uint8>());
            rec.lastHumanLogoutAt = f[5].Get<uint64>();
            rec.lastMap           = f[6].Get<uint32>();
            rec.lastZone          = f[7].Get<uint32>();
            rec.lastLevel         = std::max<uint8>(1, f[8].Get<uint8>());
            rec.returnHomePending = f[9].Get<uint8>();

            if (rec.guidLow == 0 || rec.accountId == 0 || sPlayerbotAIConfig.IsInRandomAccountList(rec.accountId))
                continue;

            seenGuids.insert(rec.guidLow);
            auto it = m_records.find(rec.guidLow);
            if (it == m_records.end())
            {
                m_records.emplace(rec.guidLow, rec);
            }
            else
            {
                // Preserve live in-memory map/zone/level when bot is currently online; accept external mode/energy/cap updates
                ObjectGuid const botGuid = ObjectGuid::Create<HighGuid::Player>(rec.guidLow);
                bool const isOnlineHere = (GetPlayerBot(botGuid) != nullptr);
                uint8 const prevMode = it->second.mode;
                it->second.accountId     = rec.accountId;
                it->second.mode          = rec.mode;
                it->second.energySec     = rec.energySec;
                it->second.maxOwnerLevel = rec.maxOwnerLevel;
                if (rec.lastHumanLogoutAt > it->second.lastHumanLogoutAt)
                    it->second.lastHumanLogoutAt = rec.lastHumanLogoutAt;
                if (!isOnlineHere)
                {
                    it->second.lastMap   = rec.lastMap;
                    it->second.lastZone  = rec.lastZone;
                    it->second.lastLevel = rec.lastLevel;
                }
                it->second.returnHomePending = rec.returnHomePending;

                if (isOnlineHere && prevMode != rec.mode &&
                    (rec.mode == WARBAND_AUTO_MODE_ADVENTURE || rec.mode == WARBAND_AUTO_MODE_GATHER))
                {
                    botsToRefreshMode.push_back(botGuid);
                }
            }
        } while (res->NextRow());
    }

    for (auto it = m_records.begin(); it != m_records.end();)
    {
        if (seenGuids.find(it->first) == seenGuids.end())
        {
            if (GetPlayerBot(ObjectGuid::Create<HighGuid::Player>(it->first)) != nullptr)
            {
                it->second.mode = WARBAND_AUTO_MODE_PINNED;
                ++it;
            }
            else
            {
                it = m_records.erase(it);
            }
        }
        else
        {
            ++it;
        }
    }

    for (ObjectGuid const& botGuid : botsToRefreshMode)
    {
        if (Player* bot = GetPlayerBot(botGuid))
            RefreshOnlineBotModeStrategies(bot);
    }
}

double WarbandAutonomousMgr::ReadSystemLoadAvg1m() const
{
#ifndef WIN32
    std::ifstream ifs("/proc/loadavg");
    if (ifs.is_open())
    {
        double load1 = 0.0;
        if (ifs >> load1)
            return load1;
    }
#endif
    return 0.0;
}

uint32 WarbandAutonomousMgr::CountHeadlessInstanceBots() const
{
    uint32 count = 0;
    for (PlayerBotMap::const_iterator it = sRandomPlayerbotMgr.GetPlayerBotsBegin();
         it != sRandomPlayerbotMgr.GetPlayerBotsEnd(); ++it)
    {
        Player* bot = it->second;
        if (!bot || !bot->IsInWorld() || bot->InBattleground())
            continue;
        Map* map = bot->GetMap();
        if (!map || !map->Instanceable() || bot->GetMapId() == HOMESTEAD_MAP_ID)
            continue;
        // Only count solo/bot-only dungeon instances (#1059 shared instance budget), not human parties
        bool hasRealHuman = false;
        if (Group* grp = bot->GetGroup())
        {
            for (GroupReference* gref = grp->GetFirstMember(); gref; gref = gref->next())
            {
                if (Player* m = gref->GetSource())
                {
                    if (m->GetSession() && !m->GetSession()->IsHeadless())
                    {
                        hasRealHuman = true;
                        break;
                    }
                }
            }
        }
        if (!hasRealHuman)
            ++count;
    }
    return count;
}

uint32 WarbandAutonomousMgr::GetEffectivePoolCap(uint32& outInstanceUsed) const
{
    // Retain headless dungeon randombot count as telemetry only; player autonomous warband alts use their
    // own dedicated m_maxConcurrent pool guarded by EvaluateCircuitBreaker + m_maxPerAccount so dungeon
    // randombots never starve player alts when server load and tick diff are healthy.
    outInstanceUsed = CountHeadlessInstanceBots();
    return m_maxConcurrent;
}

uint32 WarbandAutonomousMgr::CountAccountActiveOrPending(uint32 accountId) const
{
    uint32 count = 0;
    for (PlayerBotMap::const_iterator it = GetPlayerBotsBegin(); it != GetPlayerBotsEnd(); ++it)
    {
        Player* bot = it->second;
        if (bot && bot->GetSession() && bot->GetSession()->GetAccountId() == accountId)
            ++count;
    }
    for (ObjectGuid const& guid : m_pendingLogins)
    {
        if (sCharacterCache->GetCharacterAccountIdByGuid(guid) == accountId)
            ++count;
    }
    return count;
}

bool WarbandAutonomousMgr::IsAccountHumanOnline(uint32 accountId) const
{
    if (!accountId)
        return false;
    WorldSession* sess = sWorldSessionMgr->FindSession(accountId);
    return sess && !sess->IsHeadless() && sess->GetPlayer() != nullptr;
}

void WarbandAutonomousMgr::RefreshAccountMaxLevel(uint32 accountId, uint8 candidateLevel)
{
    if (!accountId || sPlayerbotAIConfig.IsInRandomAccountList(accountId))
        return;

    uint8 maxLv = std::max<uint8>(1, candidateLevel);
    if (QueryResult q = CharacterDatabase.Query(
            "SELECT COALESCE(MAX(level), 1) FROM characters WHERE account = {} AND deleteInfos_Account IS NULL", accountId))
    {
        maxLv = std::max<uint8>(maxLv, q->Fetch()[0].Get<uint8>());
    }

    for (auto& [guidLow, rec] : m_records)
    {
        if (rec.accountId == accountId)
            rec.maxOwnerLevel = maxLv;
    }

    CharacterDatabase.Execute(
        "UPDATE soulcore_warband_autonomous SET max_owner_level = {} WHERE account_id = {}",
        uint32(maxLv), accountId);
}

void WarbandAutonomousMgr::EvaluateCircuitBreaker(uint64 now)
{
    m_lastLoad1m = ReadSystemLoadAvg1m();
    m_lastMeanDiffMs = sWorldUpdateTime.GetAverageUpdateTime();
    m_lastMaxDiffMs = sWorldUpdateTime.GetMaxUpdateTimeOfCurrentTable();

    // Scale circuit breaker by rolling mean diff (consistent with PlayerbotAI::AutoScaleActivity #1133/#1136)
    // while retaining a separate emergency max-spike hard ceiling so routine 240-300ms single-tick spikes
    // never lock out autonomous alts when mean diff is healthy (~85-95ms).
    bool const shouldTrip = m_forceCircuitTest ||
                            (m_loadCircuitBreaker > 0.0 && m_lastLoad1m >= m_loadCircuitBreaker) ||
                            (m_maxDiffMs > 0 && m_lastMeanDiffMs >= m_maxDiffMs) ||
                            (m_spikeHardDiffMs > 0 && m_lastMaxDiffMs >= m_spikeHardDiffMs);

    if (shouldTrip)
    {
        bool const wasOpen = m_circuitOpen;
        m_circuitOpen = true;
        m_circuitLastTripAt = now;
        if (!wasOpen)
        {
            ++m_circuitTripCount;
            LOG_WARN("playerbots",
                     "[WarbandAutonomous] Load circuit breaker TRIPPED (#{}, load1m={:.2f}/{:.2f}, meanDiff={}ms/{}ms, maxDiff={}ms/{}ms, forced={})",
                     m_circuitTripCount, m_lastLoad1m, m_loadCircuitBreaker,
                     m_lastMeanDiffMs, m_maxDiffMs, m_lastMaxDiffMs, m_spikeHardDiffMs, m_forceCircuitTest);
        }
        ShedBotsForCircuitBreaker(8);
        return;
    }

    if (m_circuitOpen)
    {
        bool const loadRecovered = (m_loadRecover <= 0.0) || (m_lastLoad1m <= m_loadRecover);
        bool const meanRecovered = (m_maxDiffMs == 0) || (m_lastMeanDiffMs <= (m_maxDiffMs * 3 / 4));
        bool const spikeRecovered = (m_spikeHardDiffMs == 0) || (m_lastMaxDiffMs < m_spikeHardDiffMs);
        if (loadRecovered && meanRecovered && spikeRecovered && (now >= m_circuitLastTripAt + 30))
        {
            m_circuitOpen = false;
            LOG_INFO("playerbots",
                     "[WarbandAutonomous] Load circuit breaker RECOVERED (load1m={:.2f}, meanDiff={}ms, maxDiff={}ms)",
                     m_lastLoad1m, m_lastMeanDiffMs, m_lastMaxDiffMs);
        }
    }
}

uint32 WarbandAutonomousMgr::ShedBotsForCircuitBreaker(uint32 maxToShed)
{
    if (playerBots.empty() || maxToShed == 0)
        return 0;

    struct Candidate
    {
        ObjectGuid guid;
        bool ownerOffline = true;
        uint32 energySec = 0;
    };
    std::vector<Candidate> cands;
    cands.reserve(playerBots.size());

    for (auto const& [guid, bot] : playerBots)
    {
        if (!bot || IsSelfBot(bot))
            continue;
        uint32 const guidLow = guid.GetCounter();
        uint32 const accId = bot->GetSession() ? bot->GetSession()->GetAccountId() : 0;
        uint32 energy = 0;
        auto it = m_records.find(guidLow);
        if (it != m_records.end())
            energy = it->second.energySec;
        cands.push_back(Candidate{guid, !IsAccountHumanOnline(accId), energy});
    }

    std::sort(cands.begin(), cands.end(), [](Candidate const& a, Candidate const& b)
    {
        if (a.ownerOffline != b.ownerOffline)
            return a.ownerOffline > b.ownerOffline; // Shed offline-owner alts first
        return a.energySec < b.energySec;
    });

    uint32 shed = 0;
    for (Candidate const& c : cands)
    {
        if (shed >= maxToShed)
            break;
        if (Player* bot = GetPlayerBot(c.guid))
        {
            FlushBotSummaryToDB(bot, 0, false);
            LogoutPlayerBot(c.guid, true);
            ++shed;
            ++m_totalShedCount;
        }
    }

    if (shed > 0)
    {
        LOG_WARN("playerbots",
                 "[WarbandAutonomous] Circuit breaker shed {} autonomous alts (remaining={}, totalShed={}, load1m={:.2f}, maxDiff={}ms, forced={})",
                 shed, uint32(playerBots.size()), m_totalShedCount, m_lastLoad1m, m_lastMaxDiffMs, m_forceCircuitTest);
    }
    return shed;
}

void WarbandAutonomousMgr::SetForceCircuitBreaker(bool force)
{
    m_forceCircuitTest = force;
    uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
    if (force)
    {
        EvaluateCircuitBreaker(now);
    }
    else if (m_circuitOpen)
    {
        m_circuitLastTripAt = (now > 30) ? (now - 30) : 0;
        EvaluateCircuitBreaker(now);
    }
}

void WarbandAutonomousMgr::FlushBotSummaryToDB(Player* bot, uint32 offlineDrainSec, bool forceSavePlayer)
{
    if (!bot || !bot->GetSession())
        return;

    uint32 const guidLow = bot->GetGUID().GetCounter();
    uint32 const accId   = bot->GetSession()->GetAccountId();
    uint32 const mapId   = bot->GetMapId();
    uint32 const zoneId  = bot->GetZoneId();
    uint8 const level    = bot->GetLevel();

    auto it = m_records.find(guidLow);
    if (it != m_records.end())
    {
        if (offlineDrainSec > 0)
        {
            it->second.energySec = (it->second.energySec > offlineDrainSec) ? (it->second.energySec - offlineDrainSec) : 0;
        }
        it->second.lastMap   = mapId;
        it->second.lastZone  = zoneId;
        it->second.lastLevel = level;
    }

    if (forceSavePlayer)
        bot->SaveToDB(false, false);

    if (offlineDrainSec > 0)
    {
        CharacterDatabase.Execute(
            "UPDATE soulcore_warband_autonomous "
            "SET energy_sec = IF(energy_sec > {}, energy_sec - {}, 0), last_map = {}, last_zone = {}, last_level = {} "
            "WHERE guid = {}",
            offlineDrainSec, offlineDrainSec, mapId, zoneId, uint32(level), guidLow);
    }
    else
    {
        CharacterDatabase.Execute(
            "UPDATE soulcore_warband_autonomous "
            "SET last_map = {}, last_zone = {}, last_level = {} "
            "WHERE guid = {} AND account_id = {}",
            mapId, zoneId, uint32(level), guidLow, accId);
    }
}

void WarbandAutonomousMgr::FlushAccountBotsToDB(uint32 accountId)
{
    if (!accountId)
        return;

    for (auto const& [guid, bot] : playerBots)
    {
        if (bot && bot->IsInWorld() && bot->GetSession() && bot->GetSession()->GetAccountId() == accountId)
        {
            FlushBotSummaryToDB(bot, 0, true);
        }
    }
}

void WarbandAutonomousMgr::RestAndLogoutExhaustedBot(Player* bot)
{
    if (!bot || bot->IsInCombat())
        return;

    ObjectGuid const guid = bot->GetGUID();
    uint32 const guidLow = guid.GetCounter();

    if (auto it = m_records.find(guidLow); it != m_records.end())
    {
        it->second.energySec = 0;
        it->second.returnHomePending = 1;
    }

    CharacterDatabase.Execute(
        "UPDATE soulcore_warband_autonomous SET energy_sec = 0, return_home_pending = 1, "
        "last_map = {}, last_zone = {}, last_level = {} WHERE guid = {}",
        bot->GetMapId(), bot->GetZoneId(), uint32(bot->GetLevel()), guidLow);

    LOG_INFO("playerbots",
             "[WarbandAutonomous] Alt {} (GUID {}) finished offline energy cycle, returning home to rest & logging out cleanly",
             bot->GetName(), guidLow);

    LogoutPlayerBot(guid, true);
}

void WarbandAutonomousMgr::RefreshOnlineBotModeStrategies(Player* bot)
{
    if (!bot || !bot->IsInWorld() || !IsAutonomousAlt(bot) || HasSameAccountHumanInGroup(bot))
        return;

    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        botAI->ResetStrategies();
        if (bot->IsAlive() && !bot->IsInCombat() && !bot->HasUnitState(UNIT_STATE_IN_FLIGHT))
            botAI->rpgInfo.ChangeToIdle();

        LOG_INFO("playerbots",
                 "[WarbandAutonomous] Refreshed live strategies for autonomous alt {} (GUID {}) -> mode={}",
                 bot->GetName(), bot->GetGUID().GetCounter(), uint32(GetAutonomousMode(bot)));
    }
}

void WarbandAutonomousMgr::ProcessPendingAutoGatherShifts()
{
    std::vector<uint32> pendingGuids;
    {
        std::lock_guard<std::mutex> lock(m_pendingModeRefreshMutex);
        if (m_pendingAutoGatherShiftGuids.empty())
            return;
        pendingGuids.assign(m_pendingAutoGatherShiftGuids.begin(), m_pendingAutoGatherShiftGuids.end());
        m_pendingAutoGatherShiftGuids.clear();
    }

    for (uint32 guidLow : pendingGuids)
    {
        auto it = m_records.find(guidLow);
        if (it == m_records.end() || it->second.mode != WARBAND_AUTO_MODE_ADVENTURE)
            continue;

        it->second.mode = WARBAND_AUTO_MODE_GATHER;
        // Use DirectExecute on the same sync DB connection before SyncFromDB() so a subsequent query
        // never observes a stale mode=1 row from an uncommitted async SQL update.
        CharacterDatabase.DirectExecute(
            "UPDATE soulcore_warband_autonomous SET mode = {} WHERE guid = {}",
            uint32(WARBAND_AUTO_MODE_GATHER), guidLow);

        if (Player* bot = GetPlayerBot(ObjectGuid::Create<HighGuid::Player>(guidLow)))
        {
            LOG_INFO("playerbots",
                     "[WarbandAutonomous] Alt {} (GUID {}) caught up to account max level {}, auto-shifting mode 1->2 (gather/daily)",
                     bot->GetName(), guidLow, uint32(it->second.maxOwnerLevel));
            RefreshOnlineBotModeStrategies(bot);
        }
        else
        {
            LOG_INFO("playerbots",
                     "[WarbandAutonomous] Alt GUID {} caught up to account max level {}, auto-shifting mode 1->2 (gather/daily)",
                     guidLow, uint32(it->second.maxOwnerLevel));
        }
    }
}

void WarbandAutonomousMgr::TickOnlineAutonomousBots(uint64 now, uint32 elapsedSec)
{
    if (playerBots.empty())
        return;

    bool const doPeriodicFlush = (now >= m_lastFlushAt + m_flushSeconds);
    uint32 const flushDelta = doPeriodicFlush ? static_cast<uint32>(std::min<uint64>(300, now - m_lastFlushAt)) : 0;
    if (doPeriodicFlush)
        m_lastFlushAt = now;
    (void)elapsedSec;

    std::vector<ObjectGuid> snapshot;
    snapshot.reserve(playerBots.size());
    for (auto const& [guid, _] : playerBots)
        snapshot.push_back(guid);

    for (ObjectGuid const& guid : snapshot)
    {
        Player* bot = GetPlayerBot(guid);
        if (!bot || !bot->IsInWorld())
            continue;

        // 1. Hard guardrail: if grouped without a same-account human, enforce open-world same-zone rules
        EnforceStrangerGroupGuardrails(bot, nullptr);

        uint32 const guidLow = guid.GetCounter();
        uint32 const accId   = bot->GetSession() ? bot->GetSession()->GetAccountId() : 0;
        auto recIt = m_records.find(guidLow);
        uint8 const mode = (recIt != m_records.end()) ? recIt->second.mode : WARBAND_AUTO_MODE_PINNED;

        // 2. If owner toggled mode back to PINNED (0), log out once out of combat
        if (mode == WARBAND_AUTO_MODE_PINNED && !HasSameAccountHumanInGroup(bot))
        {
            if (!bot->IsInCombat())
            {
                FlushBotSummaryToDB(bot, 0, false);
                LogoutPlayerBot(guid, true);
            }
            continue;
        }

        // 3. If spawned inside personal Homestead Map 920 with no human owner inside Homestead, head out to open world
        if (bot->GetMapId() == HOMESTEAD_MAP_ID && !bot->IsInCombat() && !bot->IsBeingTeleported())
        {
            bool ownerInHomestead = false;
            if (WorldSession* ownerSess = sWorldSessionMgr->FindSession(accId))
            {
                if (Player* ownerP = ownerSess->GetPlayer())
                {
                    if (ownerP->IsInWorld() && ownerP->GetMapId() == HOMESTEAD_MAP_ID)
                        ownerInHomestead = true;
                }
            }
            if (!ownerInHomestead && bot->m_homebindMapId != HOMESTEAD_MAP_ID)
            {
                bot->TeleportTo(bot->m_homebindMapId, bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ, bot->GetOrientation());
                continue;
            }
        }

        // 4. Periodic 60s DB checkpoint + offline energy drain
        if (doPeriodicFlush)
        {
            bool const ownerOnline = IsAccountHumanOnline(accId);
            uint32 const drain = ownerOnline ? 0 : flushDelta;
            FlushBotSummaryToDB(bot, drain, true);

            if (!ownerOnline && recIt != m_records.end() && recIt->second.energySec == 0 && !bot->IsInCombat())
            {
                RestAndLogoutExhaustedBot(bot);
                continue;
            }
        }
    }
}

void WarbandAutonomousMgr::TickSpawnEligibleOfflineAlts(uint64 now)
{
    if (!m_enabled || m_circuitOpen || m_records.empty())
        return;

    uint32 instUsed = 0;
    uint32 const effCap = GetEffectivePoolCap(instUsed);
    uint32 curActive = GetPlayerbotsCount() + static_cast<uint32>(m_pendingLogins.size());
    if (curActive >= effCap)
        return;

    // Spawn at most 2 autonomous alts per 5s tick so login bursts never spike DB/map threads
    uint32 spawnedThisTick = 0;

    for (auto const& [guidLow, rec] : m_records)
    {
        if (spawnedThisTick >= 2 || curActive >= effCap)
            break;

        if (rec.mode != WARBAND_AUTO_MODE_ADVENTURE && rec.mode != WARBAND_AUTO_MODE_GATHER)
            continue;

        bool const ownerOnline = IsAccountHumanOnline(rec.accountId);
        // Offline owner requires remaining Homestead energy; online owner playing another character can always have their warband alts alive in world
        if (!ownerOnline && rec.energySec == 0)
            continue;

        // Respect 120s human-logout grace window so character switching never races AI startup
        if (rec.lastHumanLogoutAt > 0 && now < rec.lastHumanLogoutAt + m_graceSeconds)
            continue;

        if (auto holdIt = m_takeoverHoldUntil.find(guidLow); holdIt != m_takeoverHoldUntil.end())
        {
            if (now < holdIt->second)
                continue;
        }

        ObjectGuid const guid = ObjectGuid::Create<HighGuid::Player>(guidLow);
        if (m_pendingLogins.find(guid) != m_pendingLogins.end())
            continue;

        if (botLoading.find(guid) != botLoading.end())
            continue;

        if (ObjectAccessor::FindConnectedPlayer(guid) != nullptr)
            continue;

        if (CountAccountActiveOrPending(rec.accountId) >= m_maxPerAccount)
            continue;

        m_pendingLogins.insert(guid);
        AddPlayerBot(guid, 0);
        if (botLoading.find(guid) == botLoading.end())
        {
            m_pendingLogins.erase(guid);
            continue;
        }

        ++spawnedThisTick;
        ++curActive;
        LOG_INFO("playerbots",
                 "[WarbandAutonomous] Spawning autonomous warband alt GUID {} (acc {}, mode={}, energy={}s, pool={}/{}, instShared={})",
                 guidLow, rec.accountId, uint32(rec.mode), rec.energySec, curActive, effCap, instUsed);
    }
}

void WarbandAutonomousMgr::UpdateAIInternal(uint32 elapsed, bool /*minimal*/)
{
    SetNextCheckDelay(5000);
    if (!m_initialized)
        return;

    m_accumMs += elapsed;
    uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());

    // Prune stale pending logins if abandoned
    for (auto it = m_pendingLogins.begin(); it != m_pendingLogins.end();)
    {
        if (botLoading.find(*it) == botLoading.end() && GetPlayerBot(*it) == nullptr)
            it = m_pendingLogins.erase(it);
        else
            ++it;
    }

    ProcessPendingAutoGatherShifts();

    if (now >= m_lastSyncAt + 10)
    {
        m_lastSyncAt = now;
        SyncFromDB();
    }

    EvaluateCircuitBreaker(now);
    TickOnlineAutonomousBots(now, elapsed / 1000);
    TickSpawnEligibleOfflineAlts(now);
    UpdateMasterRendezvous();
}

void WarbandAutonomousMgr::OnBotLoginInternal(Player* const bot)
{
    if (!bot)
        return;

    ObjectGuid const guid = bot->GetGUID();
    m_pendingLogins.erase(guid);
    bot->RemovePlayerFlag(PLAYER_FLAGS_NO_XP_GAIN);

    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        botAI->SetMaster(nullptr);
        botAI->ResetStrategies();
        botAI->SetNextCheckDelay(urand(2500, 6000));
    }

    uint32 const accId = bot->GetSession() ? bot->GetSession()->GetAccountId() : 0;
    if (bot->GetMapId() == HOMESTEAD_MAP_ID && !IsAccountHumanOnline(accId) && bot->m_homebindMapId != HOMESTEAD_MAP_ID)
    {
        bot->TeleportTo(bot->m_homebindMapId, bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ, bot->GetOrientation());
    }

    FlushBotSummaryToDB(bot, 0, false);
    LOG_INFO("playerbots", "[WarbandAutonomous] Autonomous alt {} (GUID {}) entered world at Map {} Zone {}",
             bot->GetName(), guid.GetCounter(), bot->GetMapId(), bot->GetZoneId());
}

void WarbandAutonomousMgr::OnHumanPlayerLogin(Player* player)
{
    if (!player || !player->GetSession() || player->GetSession()->IsHeadless())
        return;

    uint32 const accId   = player->GetSession()->GetAccountId();
    uint32 const guidLow = player->GetGUID().GetCounter();
    m_takeoverHoldUntil.erase(guidLow);

    RefreshAccountMaxLevel(accId, player->GetLevel());

    // If this human character logged in while already in a group with one of their online autonomous alts, hand off seamlessly
    if (Group* grp = player->GetGroup())
    {
        std::vector<Player*> toHandOff;
        for (GroupReference* gref = grp->GetFirstMember(); gref; gref = gref->next())
        {
            Player* member = gref->GetSource();
            if (member && member != player && GetPlayerBot(member->GetGUID()) != nullptr &&
                member->GetSession() && member->GetSession()->GetAccountId() == accId)
            {
                toHandOff.push_back(member);
            }
        }
        for (Player* alt : toHandOff)
            HandOffToMaster(alt, player);
    }
}

void WarbandAutonomousMgr::OnHumanPlayerLogout(Player* player)
{
    if (!player || !player->GetSession() || player->GetSession()->IsHeadless())
        return;

    uint32 const accId   = player->GetSession()->GetAccountId();
    uint32 const guidLow = player->GetGUID().GetCounter();
    uint64 const now     = static_cast<uint64>(GameTime::GetGameTime().count());

    RefreshAccountMaxLevel(accId, player->GetLevel());

    auto it = m_records.find(guidLow);
    if (it != m_records.end())
    {
        it->second.lastHumanLogoutAt = now;
        it->second.lastMap           = player->GetMapId();
        it->second.lastZone          = player->GetZoneId();
        it->second.lastLevel         = player->GetLevel();

        CharacterDatabase.Execute(
            "UPDATE soulcore_warband_autonomous "
            "SET last_human_logout_at = {}, last_map = {}, last_zone = {}, last_level = {} "
            "WHERE guid = {}",
            now, player->GetMapId(), player->GetZoneId(), uint32(player->GetLevel()), guidLow);
    }
}

void WarbandAutonomousMgr::NotifyHumanTakeover(ObjectGuid guid)
{
    if (!guid)
        return;

    uint32 const guidLow = guid.GetCounter();
    uint64 const now     = static_cast<uint64>(GameTime::GetGameTime().count());
    m_pendingLogins.erase(guid);
    m_takeoverHoldUntil[guidLow] = now + m_graceSeconds;

    if (auto it = m_records.find(guidLow); it != m_records.end())
        it->second.lastHumanLogoutAt = now;
}

bool WarbandAutonomousMgr::TryAdoptFromMaster(Player* master, Player* bot)
{
    if (!m_initialized || !m_enabled || m_circuitOpen || !bot || !bot->IsInWorld() || IsSelfBot(bot))
        return false;

    if (!bot->GetSession() || !bot->GetSession()->IsHeadless())
        return false;

    uint32 const accId = bot->GetSession()->GetAccountId();
    if (!accId || sPlayerbotAIConfig.IsInRandomAccountList(accId))
        return false;

    if (bot->InBattleground() || bot->InBattlegroundQueue())
        return false;

    Map* map = bot->GetMap();
    if (map && map->Instanceable() && bot->GetMapId() != HOMESTEAD_MAP_ID)
        return false;

    uint32 const guidLow = bot->GetGUID().GetCounter();
    auto recIt = m_records.find(guidLow);
    if (recIt == m_records.end())
        return false;

    if (recIt->second.mode != WARBAND_AUTO_MODE_ADVENTURE && recIt->second.mode != WARBAND_AUTO_MODE_GATHER)
        return false;

    if (recIt->second.energySec == 0)
        return false;

    uint32 instUsed = 0;
    uint32 const effCap = GetEffectivePoolCap(instUsed);
    if ((GetPlayerbotsCount() + static_cast<uint32>(m_pendingLogins.size())) >= effCap)
        return false;

    if (CountAccountActiveOrPending(accId) >= m_maxPerAccount)
        return false;

    ObjectGuid const guid = bot->GetGUID();
    if (master)
    {
        if (PlayerbotMgr* masterMgr = GET_PLAYERBOT_MGR(master))
            masterMgr->DetachPlayerBot(guid);
    }

    AdoptPlayerBot(bot);

    if (bot->GetGroupInvite())
        bot->UninviteFromGroup();
    if (bot->GetGroup())
        bot->RemoveFromGroup();

    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        botAI->SetMaster(nullptr);
        botAI->ResetStrategies();
    }

    if (bot->GetMapId() == HOMESTEAD_MAP_ID && bot->m_homebindMapId != HOMESTEAD_MAP_ID)
    {
        bot->TeleportTo(bot->m_homebindMapId, bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ, bot->GetOrientation());
    }

    FlushBotSummaryToDB(bot, 0, true);
    LOG_INFO("playerbots",
             "[WarbandAutonomous] Seamlessly adopted alt {} (GUID {}) from logging-out master into autonomous living",
             bot->GetName(), guidLow);
    return true;
}

bool WarbandAutonomousMgr::HandOffToMaster(Player* bot, Player* master)
{
    if (!bot || !master || !bot->GetSession() || !master->GetSession() || master->GetSession()->IsHeadless())
        return false;

    if (bot->GetSession()->GetAccountId() != master->GetSession()->GetAccountId())
        return false;

    PlayerbotMgr* masterMgr = GET_PLAYERBOT_MGR(master);
    if (!masterMgr)
        return false;

    ObjectGuid const guid = bot->GetGUID();
    m_pendingLogins.erase(guid);
    DetachPlayerBot(guid);
    masterMgr->AdoptPlayerBot(bot);

    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        botAI->SetMaster(master);
        botAI->ResetStrategies();
    }

    FlushBotSummaryToDB(bot, 0, false);

    if (bot->GetMapId() != master->GetMapId() || bot->GetDistance2d(master) > 120.0f)
    {
        std::string const zoneName = GetLocalizedZoneName(bot->GetZoneId());
        std::string const msg = "收到！我现在在【" + zoneName + "】，大地图上已经标出我的位置，马上动身赶过来跟你会合！";
        bot->Whisper(msg, LANG_UNIVERSAL, master);
        m_lastFlightAttemptAt.erase(guid.GetCounter());
    }

    LOG_INFO("playerbots",
             "[WarbandAutonomous] Handed off autonomous alt {} (GUID {}) to same-account human master {}",
             bot->GetName(), guid.GetCounter(), master->GetName());
    return true;
}

bool WarbandAutonomousMgr::IsPendingOrManaged(ObjectGuid guid) const
{
    if (!guid)
        return false;
    return m_pendingLogins.find(guid) != m_pendingLogins.end() || GetPlayerBot(guid) != nullptr;
}

bool WarbandAutonomousMgr::IsAutonomousAlt(Player const* player) const
{
    if (!player || !player->GetSession() || !player->GetSession()->IsHeadless())
        return false;

    if (GetPlayerBot(player->GetGUID()) != nullptr)
        return true;

    if (m_pendingLogins.find(player->GetGUID()) != m_pendingLogins.end())
        return true;

    return false;
}

uint8 WarbandAutonomousMgr::GetAutonomousMode(Player const* player) const
{
    if (!player || !IsAutonomousAlt(player))
        return WARBAND_AUTO_MODE_PINNED;

    auto it = m_records.find(player->GetGUID().GetCounter());
    if (it == m_records.end())
        return WARBAND_AUTO_MODE_PINNED;

    return it->second.mode;
}

bool WarbandAutonomousMgr::HasSameAccountHumanInGroup(Player const* bot) const
{
    if (!bot || !bot->GetSession())
        return false;

    Group const* grp = bot->GetGroup();
    if (!grp)
        return false;

    uint32 const accId = bot->GetSession()->GetAccountId();
    for (GroupReference const* gref = grp->GetFirstMember(); gref; gref = gref->next())
    {
        Player const* m = gref->GetSource();
        if (!m || m == bot || !m->GetSession())
            continue;
        if (!m->GetSession()->IsHeadless() && m->GetSession()->GetAccountId() == accId)
            return true;
    }
    return false;
}

bool WarbandAutonomousMgr::CanAcceptGroupInviteFrom(Player* bot, Player* inviter) const
{
    if (!bot || !inviter || !bot->GetSession() || !inviter->GetSession())
        return false;

    uint32 const botAcc = bot->GetSession()->GetAccountId();
    uint32 const invAcc = inviter->GetSession()->GetAccountId();

    // Same-account real human owner always has unconditional priority
    if (!inviter->GetSession()->IsHeadless() && botAcc == invAcc)
        return true;

    // Non-autonomous altbots controlled by a master reject strangers
    if (!IsAutonomousAlt(bot))
        return false;

    // HARD REDLINE (#1063 / #1067): Autonomous alts NEVER join strangers' dungeons, raids, LFG queues, or BGs!
    if (inviter->InBattleground() || inviter->InBattlegroundQueue() ||
        bot->InBattleground() || bot->InBattlegroundQueue())
        return false;

    Map* invMap = inviter->GetMap();
    Map* botMap = bot->GetMap();
    if (!invMap || !botMap || invMap->Instanceable() || botMap->Instanceable())
        return false;

    if (inviter->GetMapId() == HOMESTEAD_MAP_ID || bot->GetMapId() == HOMESTEAD_MAP_ID)
        return false;

    if (sLFGMgr->GetState(inviter->GetGUID()) != lfg::LFG_STATE_NONE)
        return false;

    if (Group* invGrp = inviter->GetGroup())
    {
        if (invGrp->isRaidGroup() || invGrp->isLFGGroup() || invGrp->isBGGroup() || invGrp->isBFGroup())
            return false;
        if (sLFGMgr->GetState(invGrp->GetGUID()) != lfg::LFG_STATE_NONE)
            return false;
    }

    // Only allow temporary same-zone open-world questing within reasonable level range
    if (inviter->GetMapId() != bot->GetMapId() || inviter->GetZoneId() != bot->GetZoneId())
        return false;

    int32 const lvDiff = std::abs(static_cast<int32>(inviter->GetLevel()) - static_cast<int32>(bot->GetLevel()));
    if (lvDiff > 6)
        return false;

    if (bot->GetGroup() != nullptr)
        return false;

    return true;
}

void WarbandAutonomousMgr::EnforceStrangerGroupGuardrails(Player* bot, char const* reasonMsg)
{
    if (!bot || !IsAutonomousAlt(bot))
        return;

    Group* grp = bot->GetGroup();
    if (!grp || HasSameAccountHumanInGroup(bot))
        return;

    bool mustLeave = false;
    if (grp->isRaidGroup() || grp->isLFGGroup() || grp->isBGGroup() || grp->isBFGroup())
        mustLeave = true;
    else if (sLFGMgr->GetState(grp->GetGUID()) != lfg::LFG_STATE_NONE ||
             sLFGMgr->GetState(bot->GetGUID()) != lfg::LFG_STATE_NONE)
        mustLeave = true;
    else if (bot->InBattlegroundQueue() || (bot->GetMap() && bot->GetMap()->Instanceable()))
        mustLeave = true;
    else
    {
        // Also leave if every other member left the zone or went into an instance
        bool hasSameZonePartner = false;
        for (GroupReference* gref = grp->GetFirstMember(); gref; gref = gref->next())
        {
            Player* m = gref->GetSource();
            if (!m || m == bot || !m->IsInWorld())
                continue;
            if (m->GetMap() && m->GetMap()->Instanceable())
            {
                mustLeave = true;
                break;
            }
            if (m->GetMapId() == bot->GetMapId() && m->GetZoneId() == bot->GetZoneId())
                hasSameZonePartner = true;
        }
        if (!hasSameZonePartner)
            mustLeave = true;
    }

    if (!mustLeave && reasonMsg == nullptr)
        return;

    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        char const* text = reasonMsg ? reasonMsg : "我只在这片区域做会儿任务，就不进副本和战场啦，先撤一步，祝你们顺利！";
        botAI->SayToParty(text);
    }

    bot->RemoveFromGroup();
    if (PlayerbotAI* botAI = GET_PLAYERBOT_AI(bot))
    {
        botAI->SetMaster(nullptr);
        botAI->ResetStrategies();
    }
}

bool WarbandAutonomousMgr::ShouldClampAutonomousXP(Player* bot)
{
    if (!bot || !bot->GetSession() || !bot->GetSession()->IsHeadless())
        return false;

    uint32 const accId = bot->GetSession()->GetAccountId();
    if (!accId || sPlayerbotAIConfig.IsInRandomAccountList(accId))
        return false;

    if (HasSameAccountHumanInGroup(bot))
        return false;

    uint32 const guidLow = bot->GetGUID().GetCounter();
    auto it = m_records.find(guidLow);
    if (it == m_records.end())
        return false;

    if (bot->GetLevel() < it->second.maxOwnerLevel)
        return false;

    if (it->second.mode == WARBAND_AUTO_MODE_ADVENTURE)
    {
        // ShouldClampAutonomousXP runs on MapUpdate worker threads (OnPlayerGiveXP).
        // Never mutate m_records or reset strategies here: queue for single-threaded world-tick handling
        // before SyncFromDB() so m_records stays strictly read-only during parallel MapUpdate.
        std::lock_guard<std::mutex> lock(m_pendingModeRefreshMutex);
        m_pendingAutoGatherShiftGuids.insert(guidLow);
    }

    return true;
}

bool WarbandAutonomousMgr::TryBoardRealFlightTowards(Player* bot, Player* master, uint64 now)
{
    if (!bot || !master || !bot->IsInWorld() || !master->IsInWorld())
        return false;

    if (bot->IsInCombat() || bot->isDead() || bot->HasUnitState(UNIT_STATE_IN_FLIGHT) ||
        bot->IsBeingTeleported() || bot->IsNonMeleeSpellCast(false))
        return false;

    uint32 const guidLow = bot->GetGUID().GetCounter();
    if (auto it = m_lastFlightAttemptAt.find(guidLow); it != m_lastFlightAttemptAt.end() && now < it->second + 10)
        return false;
    m_lastFlightAttemptAt[guidLow] = now;

    // Cross-continent: only cast real 10s Hearthstone if homebind is on master's continent
    if (bot->GetMapId() != master->GetMapId())
    {
        if (bot->m_homebindMapId == master->GetMapId() &&
            !bot->GetSpellHistory()->HasCooldown(SPELL_HEARTHSTONE) &&
            now >= m_lastRendezvousHearthAt[guidLow] + 180)
        {
            m_lastRendezvousHearthAt[guidLow] = now;
            bot->StopMoving();
            bot->CastSpell(bot, SPELL_HEARTHSTONE, false);
            bot->Whisper("我正在读炉石回旅店，落脚后就转乘航班赶过来！", LANG_UNIVERSAL, master);
            return true;
        }

        if (now >= m_lastRendezvousNoticeAt[guidLow] + 120)
        {
            m_lastRendezvousNoticeAt[guidLow] = now;
            bot->Whisper("我现在在另一片大陆，你可以排随机本、用副本集合石/术士拉我，或回暗月家园营火召集我读炉石汇合！",
                         LANG_UNIVERSAL, master);
        }
        return false;
    }

    float const distToMaster = bot->GetDistance2d(master);
    if (distToMaster <= 360.0f)
        return false; // Close enough for normal mounted ground pathing via FollowAction

    TeamId const team = bot->GetTeamId(true);
    uint32 const srcNode = sObjectMgr->GetNearestTaxiNode(
        bot->GetPositionX(), bot->GetPositionY(), bot->GetPositionZ(), bot->GetMapId(), team);
    uint32 const dstNode = sObjectMgr->GetNearestTaxiNode(
        master->GetPositionX(), master->GetPositionY(), master->GetPositionZ(), master->GetMapId(), team);

    if (!srcNode || !dstNode || srcNode == dstNode)
        return false;

    TaxiNodesEntry const* srcEntry = sTaxiNodesStore.LookupEntry(srcNode);
    TaxiNodesEntry const* dstEntry = sTaxiNodesStore.LookupEntry(dstNode);
    if (!srcEntry || !dstEntry)
        return false;

    // Only fly if destination flight master actually brings the alt closer to master
    float const dstToMaster = master->GetDistance2d(dstEntry->x, dstEntry->y);
    if (dstToMaster + 180.0f >= distToMaster)
        return false;

    uint32 routeSortCost = 0;
    std::vector<uint32> route = BuildFactionTaxiRoute(bot, srcNode, dstNode, routeSortCost);
    if (route.size() < 2)
        return false;

    uint32 exactDbcCost = 0;
    if (!ComputeExactRouteTaxiCost(route, exactDbcCost))
        return false;

    float const distToSrc = bot->GetDistance2d(srcEntry->x, srcEntry->y);
    if (distToSrc > 95.0f)
    {
        // Check if real 10s Hearthstone gets us right next to a closer town/flight master on this continent
        if (bot->m_homebindMapId == master->GetMapId() &&
            !bot->GetSpellHistory()->HasCooldown(SPELL_HEARTHSTONE) &&
            now >= m_lastRendezvousHearthAt[guidLow] + 180)
        {
            uint32 const hbNode = sObjectMgr->GetNearestTaxiNode(
                bot->m_homebindX, bot->m_homebindY, bot->m_homebindZ, bot->m_homebindMapId, team);
            TaxiNodesEntry const* hbEntry = hbNode ? sTaxiNodesStore.LookupEntry(hbNode) : nullptr;
            float const hbToTaxi = hbEntry ? std::hypot(bot->m_homebindX - hbEntry->x, bot->m_homebindY - hbEntry->y) : 9999.0f;
            float const hbToMaster = master->GetDistance2d(bot->m_homebindX, bot->m_homebindY);
            if (hbToTaxi < 140.0f || hbToMaster + 250.0f < distToMaster)
            {
                m_lastRendezvousHearthAt[guidLow] = now;
                bot->StopMoving();
                bot->CastSpell(bot, SPELL_HEARTHSTONE, false);
                bot->Whisper("我正在搓炉石先回镇上驿站，到了马上坐狮鹫/双足飞龙飞过来找你！", LANG_UNIVERSAL, master);
                return true;
            }
        }

        // Otherwise physically run/ride step-by-step towards the nearest flight master
        float const step = std::min(55.0f, distToSrc);
        float const dx = (srcEntry->x - bot->GetPositionX()) / distToSrc;
        float const dy = (srcEntry->y - bot->GetPositionY()) / distToSrc;
        float const wx = bot->GetPositionX() + dx * step;
        float const wy = bot->GetPositionY() + dy * step;
        float wz = bot->GetMap()->GetHeight(bot->GetPhaseMask(), wx, wy, bot->GetPositionZ() + 8.0f, true);
        if (wz <= INVALID_HEIGHT)
            wz = bot->GetPositionZ();
        if (bot->IsSitState())
            bot->SetStandState(UNIT_STAND_STATE_STAND);
        bot->GetMotionMaster()->MovePoint(0, wx, wy, wz, FORCED_MOVEMENT_NONE, 0.0f, 0.0f, true, true);
        return true;
    }

    uint32 reimbursedCopper = 0;
    if (bot->GetMoney() < exactDbcCost)
    {
        if (!master->GetSession() || master->GetSession()->IsHeadless() || master->GetSession()->IsLoggingOut() ||
            !bot->GetSession() || bot->GetSession()->IsLoggingOut())
            return false;

        uint32 const deficit = exactDbcCost - bot->GetMoney();
        bool const masterCanCover =
            deficit <= MAX_FLIGHT_REIMBURSE_COPPER &&
            master->IsInWorld() && bot->IsInWorld() &&
            master->GetSession()->GetAccountId() == bot->GetSession()->GetAccountId() &&
            !master->GetTradeData() && !bot->GetTradeData() &&
            master->GetMoney() >= deficit &&
            bot->GetMoney() <= static_cast<uint32>(MAX_MONEY_AMOUNT) - deficit;

        if (!masterCanCover)
        {
            if (now >= m_lastRendezvousNoticeAt[guidLow] + 120)
            {
                m_lastRendezvousNoticeAt[guidLow] = now;
                std::string reason = "你手头铜币也暂不够代垫";
                if (master->GetTradeData() || bot->GetTradeData())
                    reason = "当前正在交易不便代扣路费";
                else if (deficit > MAX_FLIGHT_REIMBURSE_COPPER)
                    reason = "本次票价超过自动代垫上限";
                bot->Whisper("我兜里铜币不够买机票（差" + FormatCopperZh(deficit) + "），" + reason +
                                 "，我先骑马一路跑过来找你！",
                             LANG_UNIVERSAL, master);
            }
            return false;
        }

        master->ModifyMoney(-static_cast<int32>(deficit));
        bot->ModifyMoney(static_cast<int32>(deficit));
        reimbursedCopper = deficit;
    }

    for (uint32 nodeId : route)
        bot->m_taxi.SetTaximaskNode(nodeId);

    if (bot->ActivateTaxiPathTo(route, nullptr, 1))
    {
        std::string msg;
        if (reimbursedCopper > 0)
        {
            msg = "我身上路费差" + FormatCopperZh(reimbursedCopper) + "，已由你代垫机票钱，搭上从【" +
                  GetLocalizedTaxiNodeName(srcEntry) + "】飞往【" + GetLocalizedTaxiNodeName(dstEntry) +
                  "】的航班啦，地图上能看到我，落地就骑马赶到！";
            LOG_INFO("playerbots",
                     "[WarbandAutonomous] Master {} reimbursed {} copper for alt {} real taxi {} -> {}",
                     master->GetName(), reimbursedCopper, bot->GetName(), srcNode, dstNode);
        }
        else
        {
            msg = "我已经搭上从【" + GetLocalizedTaxiNodeName(srcEntry) + "】飞往【" +
                  GetLocalizedTaxiNodeName(dstEntry) + "】的航班啦，地图上能看到我，落地就骑马赶到！";
        }
        bot->Whisper(msg, LANG_UNIVERSAL, master);
        return true;
    }

    if (reimbursedCopper > 0)
    {
        bot->ModifyMoney(-static_cast<int32>(reimbursedCopper));
        master->ModifyMoney(static_cast<int32>(reimbursedCopper));
        LOG_WARN("playerbots",
                 "[WarbandAutonomous] ActivateTaxiPathTo failed for alt {} ({} -> {}), atomically refunded {} copper to master {}",
                 bot->GetName(), srcNode, dstNode, reimbursedCopper, master->GetName());
    }

    return false;
}

void WarbandAutonomousMgr::UpdateMasterRendezvous()
{
    uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
    for (Player* master : sRandomPlayerbotMgr.GetPlayers())
    {
        if (!master || !master->IsInWorld() || !master->GetSession() || master->GetSession()->IsHeadless())
            continue;

        if (master->GetMapId() == HOMESTEAD_MAP_ID || (master->GetMap() && master->GetMap()->Instanceable()))
            continue;

        Group* grp = master->GetGroup();
        if (!grp)
            continue;

        PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(master);
        if (!mgr)
            continue;

        uint32 const accId = master->GetSession()->GetAccountId();
        for (PlayerBotMap::const_iterator it = mgr->GetPlayerBotsBegin(); it != mgr->GetPlayerBotsEnd(); ++it)
        {
            Player* bot = it->second;
            if (!bot || !bot->IsInWorld() || IsSelfBot(bot) || !bot->GetSession())
                continue;
            if (bot->GetSession()->GetAccountId() != accId)
                continue;
            if (bot->GetGroup() != grp)
                continue;

            TryBoardRealFlightTowards(bot, master, now);
        }
    }
}

bool WarbandAutonomousMgr::SetCharacterAutonomousMode(std::string const& charName, uint8 mode, int32 energyOverrideSec, std::string& outMsg)
{
    if (mode > WARBAND_AUTO_MODE_GATHER)
    {
        outMsg = "mode must be 0 (pinned), 1 (adventure), or 2 (gather)";
        return false;
    }

    std::string normName = charName;
    if (!normalizePlayerName(normName))
    {
        outMsg = "invalid character name";
        return false;
    }

    ObjectGuid const guid = sCharacterCache->GetCharacterGuidByName(normName);
    if (!guid)
    {
        outMsg = "character not found: " + normName;
        return false;
    }

    uint32 const guidLow = guid.GetCounter();
    uint32 const accId = sCharacterCache->GetCharacterAccountIdByGuid(guid);
    if (!accId || sPlayerbotAIConfig.IsInRandomAccountList(accId))
    {
        outMsg = "character belongs to a RandomBot account, not a player warband";
        return false;
    }

    uint8 charLevel = 1;
    uint32 mapId = 0;
    uint32 zoneId = 0;
    if (Player* online = ObjectAccessor::FindConnectedPlayer(guid))
    {
        charLevel = online->GetLevel();
        mapId     = online->GetMapId();
        zoneId    = online->GetZoneId();
    }
    else if (QueryResult cq = CharacterDatabase.Query(
                 "SELECT level, map, zone FROM characters WHERE guid = {} LIMIT 1", guidLow))
    {
        Field* cf = cq->Fetch();
        charLevel = cf[0].Get<uint8>();
        mapId     = cf[1].Get<uint32>();
        zoneId    = cf[2].Get<uint32>();
    }

    uint8 maxLv = charLevel;
    if (QueryResult mq = CharacterDatabase.Query(
            "SELECT COALESCE(MAX(level), 1) FROM characters WHERE account = {} AND deleteInfos_Account IS NULL", accId))
    {
        maxLv = std::max<uint8>(maxLv, mq->Fetch()[0].Get<uint8>());
    }

    uint32 newEnergy = DEFAULT_STARTER_ENERGY_SEC;
    if (auto it = m_records.find(guidLow); it != m_records.end() && it->second.energySec > 0)
        newEnergy = it->second.energySec;
    if (energyOverrideSec >= 0)
        newEnergy = std::min<uint32>(m_maxEnergySec, static_cast<uint32>(energyOverrideSec));

    CharacterDatabase.DirectExecute(
        "INSERT INTO soulcore_warband_autonomous "
        "(guid, account_id, mode, energy_sec, max_owner_level, last_map, last_zone, last_level) "
        "VALUES ({}, {}, {}, {}, {}, {}, {}, {}) "
        "ON DUPLICATE KEY UPDATE mode = VALUES(mode), energy_sec = VALUES(energy_sec), max_owner_level = VALUES(max_owner_level)",
        guidLow, accId, uint32(mode), newEnergy, uint32(maxLv), mapId, zoneId, uint32(charLevel));

    SyncFromDB();

    std::ostringstream ss;
    ss << "[WarbandAutonomous] " << normName << " (GUID " << guidLow << ", acc " << accId
       << ") -> mode=" << uint32(mode) << ", energy=" << newEnergy << "s, maxOwnerLv=" << uint32(maxLv);
    outMsg = ss.str();
    return true;
}

std::string WarbandAutonomousMgr::FormatStatusReport() const
{
    uint32 instUsed = 0;
    uint32 const effCap = GetEffectivePoolCap(instUsed);
    std::ostringstream ss;
    ss << "[WarbandAutonomous] enabled=" << (m_enabled ? 1 : 0)
       << " online=" << playerBots.size()
       << " pending=" << m_pendingLogins.size()
       << " records=" << m_records.size()
       << " effCap=" << effCap << "/" << m_maxConcurrent
       << " (instShared=" << instUsed << ")"
       << " perAccCap=" << m_maxPerAccount
       << " grace=" << m_graceSeconds << "s"
       << " circuitOpen=" << (m_circuitOpen ? 1 : 0)
       << " forced=" << (m_forceCircuitTest ? 1 : 0)
       << " trips=" << m_circuitTripCount
       << " totalShed=" << m_totalShedCount
       << " load1m=" << m_lastLoad1m << "/" << m_loadCircuitBreaker
       << " meanDiff=" << m_lastMeanDiffMs << "ms/" << m_maxDiffMs << "ms"
       << " maxDiff=" << m_lastMaxDiffMs << "ms/" << m_spikeHardDiffMs << "ms";
    return ss.str();
}

bool WarbandAutonomousMgr::HandleConsoleCommand(ChatHandler* handler, char const* args)
{
    std::string input = args ? args : "";
    std::istringstream iss(input);
    std::string sub;
    iss >> sub;

    if (sub.empty() || sub == "status")
    {
        handler->SendSysMessage(FormatStatusReport());
        return true;
    }

    if (sub == "reload" || sub == "sync")
    {
        ReloadConfig();
        SyncFromDB();
        handler->SendSysMessage("[WarbandAutonomous] Reloaded config & synced DB: " + FormatStatusReport());
        return true;
    }

    if (sub == "testcircuit")
    {
        int flag = -1;
        if (!(iss >> flag) || (flag != 0 && flag != 1))
        {
            handler->SendErrorMessage("Usage: .playerbots warband testcircuit <0|1>");
            return false;
        }
        SetForceCircuitBreaker(flag == 1);
        handler->SendSysMessage("[WarbandAutonomous] testcircuit set to " + std::to_string(flag) + " -> " + FormatStatusReport());
        return true;
    }

    if (sub == "setmode")
    {
        std::string charName;
        int modeInt = -1;
        int energySec = -1;
        if (!(iss >> charName >> modeInt))
        {
            handler->SendErrorMessage("Usage: .playerbots warband setmode <charName> <0|1|2> [energySec]");
            return false;
        }
        if (!(iss >> energySec))
            energySec = -1;

        std::string msg;
        if (!SetCharacterAutonomousMode(charName, static_cast<uint8>(modeInt), energySec, msg))
        {
            handler->SendErrorMessage("{}", msg);
            return false;
        }
        handler->SendSysMessage(msg);
        return true;
    }

    handler->SendSysMessage("Usage: .playerbots warband <status | reload | setmode <name> <0|1|2> [energySec] | testcircuit <0|1>>");
    return true;
}
