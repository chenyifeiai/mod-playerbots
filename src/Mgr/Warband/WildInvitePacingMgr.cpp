/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "WildInvitePacingMgr.h"
#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Log.h"
#include "Map.h"
#include "Player.h"
#include "PlayerbotAIConfig.h"
#include "RandomPlayerbotMgr.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include <algorithm>
#include <random>
#include <sstream>
#include <vector>

namespace
{
    constexpr uint32 TICKET_SYNC_INTERVAL_MS   = 3000;
    constexpr uint32 FAMILIAR_SYNC_INTERVAL_MS = 30000;
    constexpr uint32 PRUNE_INTERVAL_MS         = 30000;
    constexpr uint64 RECENT_WHISPER_TTL_SEC    = 120;
    constexpr uint64 INQUIRY_WINDOW_TTL_SEC    = 120;
    constexpr uint64 PENDING_STALE_MS          = 15000;
    constexpr uint64 DECLINE_WARN_THROTTLE_SEC = 60;
    constexpr uint32 DECLINE_CD_MIN_SEC        = 60;
    constexpr uint32 DECLINE_CD_MAX_SEC        = 3600;
    constexpr uint32 MAX_TICKET_SYNC_ROWS      = 500;
    constexpr uint32 MAX_FAMILIAR_SYNC_ROWS    = 2000;

    uint32 ThreadSafeRandRange(uint32 lo, uint32 hi)
    {
        if (lo >= hi)
            return lo;
        thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_int_distribution<uint32> dist(lo, hi);
        return dist(rng);
    }

    std::string PickLine(std::initializer_list<char const*> lines)
    {
        if (lines.size() == 0)
            return {};
        uint32 const idx = ThreadSafeRandRange(0, static_cast<uint32>(lines.size() - 1));
        return *(lines.begin() + idx);
    }
}

void WildInvitePacingMgr::EnsureSchema()
{
    CharacterDatabase.DirectExecute(
        "CREATE TABLE IF NOT EXISTS `soulcore_lfg_invite_tickets` ("
        "`bot_guid` INT UNSIGNED NOT NULL,"
        "`player_guid` INT UNSIGNED NOT NULL,"
        "`max_lv_above` TINYINT UNSIGNED NOT NULL DEFAULT 8,"
        "`source` VARCHAR(24) NOT NULL DEFAULT 'world_lfg',"
        "`created_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "`expires_at` TIMESTAMP NOT NULL DEFAULT CURRENT_TIMESTAMP,"
        "PRIMARY KEY (`bot_guid`, `player_guid`),"
        "KEY `idx_exp` (`expires_at`)"
        ") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci");

    // Ensure bot_social_bond has an index leading with other_guid so familiar sync uses index range
    // instead of scanning all 300k+ rows. Checked idempotently once at startup only.
    QueryResult idxCheck = CharacterDatabase.Query(
        "SELECT 1 FROM information_schema.STATISTICS "
        "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'bot_social_bond' AND INDEX_NAME = 'idx_other_guid' LIMIT 1");
    if (!idxCheck)
    {
        QueryResult tblCheck = CharacterDatabase.Query(
            "SELECT 1 FROM information_schema.TABLES "
            "WHERE TABLE_SCHEMA = DATABASE() AND TABLE_NAME = 'bot_social_bond' LIMIT 1");
        if (tblCheck)
        {
            CharacterDatabase.DirectExecute(
                "ALTER TABLE `bot_social_bond` ADD INDEX `idx_other_guid` (`other_guid`, `ignored`)");
            LOG_INFO("server.loading", "[WildInvitePacing] Added index bot_social_bond.idx_other_guid (other_guid, ignored)");
        }
    }
}

void WildInvitePacingMgr::Initialize()
{
    EnsureSchema();
    m_initialized = true;
    RequestTicketsSyncAsync();
    RequestFamiliarsSyncAsync();
    uint32 const clampedDeclineCd =
        std::clamp<uint32>(sPlayerbotAIConfig.WildInviteDeclineCooldownSec, DECLINE_CD_MIN_SEC, DECLINE_CD_MAX_SEC);
    LOG_INFO("server.loading",
             "[WildInvitePacing] Initialized: enable={} declineCd={}s (async DB sync + tombstone enabled)",
             sPlayerbotAIConfig.WildInvitePacingEnable ? 1 : 0,
             clampedDeclineCd);
}

void WildInvitePacingMgr::UpdateWorld(uint32 diff)
{
    if (!m_initialized)
        return;

    // Drain completed non-blocking async DB callbacks on World thread
    m_queryProcessor.ProcessReadyCallbacks();

    m_ticketSyncAccumMs += diff;
    m_familiarSyncAccumMs += diff;
    m_pruneAccumMs += diff;

    uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
    uint64 const nowMs  = static_cast<uint64>(GameTime::GetGameTimeMS().count());

    if (m_ticketSyncAccumMs >= TICKET_SYNC_INTERVAL_MS)
    {
        m_ticketSyncAccumMs = 0;
        RequestTicketsSyncAsync();
    }

    if (m_familiarSyncAccumMs >= FAMILIAR_SYNC_INTERVAL_MS)
    {
        m_familiarSyncAccumMs = 0;
        RequestFamiliarsSyncAsync();
    }

    if (m_pruneAccumMs >= PRUNE_INTERVAL_MS)
    {
        m_pruneAccumMs = 0;
        PruneExpiredCaches(nowSec, nowMs);
    }
}

void WildInvitePacingMgr::RequestTicketsSyncAsync()
{
    if (m_ticketSyncInFlight)
        return;
    m_ticketSyncInFlight = true;

    std::string const sql =
        "SELECT bot_guid, player_guid, max_lv_above, UNIX_TIMESTAMP(expires_at) "
        "FROM soulcore_lfg_invite_tickets WHERE expires_at > NOW() "
        "ORDER BY expires_at DESC LIMIT " + std::to_string(MAX_TICKET_SYNC_ROWS);

    m_queryProcessor.AddCallback(
        CharacterDatabase.AsyncQuery(sql).WithCallback(
            [this](QueryResult res)
            {
                m_ticketSyncInFlight = false;
                uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
                std::unordered_map<uint64, TicketEntry> fresh;

                std::lock_guard<std::mutex> lock(m_mutex);
                if (res)
                {
                    do
                    {
                        Field* f = res->Fetch();
                        uint32 const botGuid = f[0].Get<uint32>();
                        uint32 const playerGuid = f[1].Get<uint32>();
                        uint8 const maxLvAbove = std::min<uint8>(8, f[2].Get<uint8>());
                        uint64 const expSec = f[3].Get<uint64>();
                        if (!botGuid || !playerGuid || maxLvAbove == 0 || expSec <= nowSec)
                            continue;

                        uint64 const key = MakePairKey(botGuid, playerGuid);
                        // Prevent resurrection of a recently consumed ticket whose async DELETE hasn't flushed yet.
                        // A brand-new ticket from a subsequent LFG campaign carries a strictly later expiresAtSec.
                        auto cit = m_consumedTickets.find(key);
                        if (cit != m_consumedTickets.end())
                        {
                            if (expSec <= cit->second)
                                continue;
                            m_consumedTickets.erase(cit);
                        }
                        fresh[key] = TicketEntry{maxLvAbove, expSec};
                    } while (res->NextRow());
                }
                m_tickets.swap(fresh);
            }));
}

void WildInvitePacingMgr::RequestFamiliarsSyncAsync()
{
    if (m_familiarSyncInFlight)
        return;

    // Collect currently online real human player GUIDs in memory on World thread (typically 0..50).
    // Zero DB query is fired when no real humans are online!
    std::vector<uint32> onlineHumanGuids;
    WorldSessionMgr::SessionMap const& sessions = sWorldSessionMgr->GetAllSessions();
    onlineHumanGuids.reserve(32);
    for (auto const& [accId, sess] : sessions)
    {
        if (!sess || sess->IsHeadless() || sPlayerbotAIConfig.IsInRandomAccountList(accId))
            continue;
        Player* p = sess->GetPlayer();
        if (!p || !p->IsInWorld())
            continue;
        onlineHumanGuids.push_back(p->GetGUID().GetCounter());
        if (onlineHumanGuids.size() >= 200)
            break;
    }

    if (onlineHumanGuids.empty())
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_familiarPairs.clear();
        return;
    }

    std::ostringstream oss;
    oss << "SELECT b.bot_guid, b.other_guid, b.affinity "
           "FROM bot_social_bond b "
           "WHERE b.other_guid IN (";
    for (size_t i = 0; i < onlineHumanGuids.size(); ++i)
    {
        if (i > 0)
            oss << ',';
        oss << onlineHumanGuids[i];
    }
    oss << ") AND b.ignored = 0 "
           "  AND (b.befriended >= 1 OR (b.affinity >= 50 AND b.times_grouped >= 2)) "
           "ORDER BY b.affinity DESC LIMIT "
        << MAX_FAMILIAR_SYNC_ROWS;

    m_familiarSyncInFlight = true;
    m_queryProcessor.AddCallback(
        CharacterDatabase.AsyncQuery(oss.str()).WithCallback(
            [this](QueryResult res)
            {
                m_familiarSyncInFlight = false;
                std::unordered_map<uint64, int32> fresh;
                if (res)
                {
                    do
                    {
                        Field* f = res->Fetch();
                        uint32 const botGuid = f[0].Get<uint32>();
                        uint32 const humanGuid = f[1].Get<uint32>();
                        int32 const affinity = f[2].Get<int32>();
                        if (botGuid && humanGuid)
                            fresh[MakePairKey(botGuid, humanGuid)] = affinity;
                    } while (res->NextRow());
                }

                std::lock_guard<std::mutex> lock(m_mutex);
                m_familiarPairs.swap(fresh);
            }));
}

void WildInvitePacingMgr::PruneExpiredCaches(uint64 nowSec, uint64 nowMs)
{
    std::lock_guard<std::mutex> lock(m_mutex);

    for (auto it = m_consumedTickets.begin(); it != m_consumedTickets.end();)
        it = (it->second <= nowSec) ? m_consumedTickets.erase(it) : std::next(it);

    for (auto it = m_recentWhispers.begin(); it != m_recentWhispers.end();)
        it = (it->second <= nowSec) ? m_recentWhispers.erase(it) : std::next(it);

    for (auto it = m_inquiryWindows.begin(); it != m_inquiryWindows.end();)
        it = (it->second <= nowSec) ? m_inquiryWindows.erase(it) : std::next(it);

    for (auto it = m_declineCooldowns.begin(); it != m_declineCooldowns.end();)
        it = (it->second.expiresAtSec <= nowSec) ? m_declineCooldowns.erase(it) : std::next(it);

    for (auto it = m_pending.begin(); it != m_pending.end();)
    {
        if (nowMs >= it->second.createdAtMs && (nowMs - it->second.createdAtMs) > PENDING_STALE_MS)
            it = m_pending.erase(it);
        else
            ++it;
    }
}

uint8 WildInvitePacingMgr::GetVoluntaryTicketMaxLvAbove(uint32 botGuidLow, uint32 playerGuidLow) const
{
    if (!botGuidLow || !playerGuidLow)
        return 0;

    uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
    uint64 const key = MakePairKey(botGuidLow, playerGuidLow);

    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_tickets.find(key);
    if (it == m_tickets.end() || it->second.maxLvAbove == 0 || it->second.expiresAtSec <= nowSec)
        return 0;
    return it->second.maxLvAbove;
}

bool WildInvitePacingMgr::HasVoluntaryTicket(uint32 botGuidLow, uint32 playerGuidLow) const
{
    return GetVoluntaryTicketMaxLvAbove(botGuidLow, playerGuidLow) > 0;
}

void WildInvitePacingMgr::ConsumeVoluntaryTicket(uint32 botGuidLow, uint32 playerGuidLow)
{
    if (!botGuidLow || !playerGuidLow)
        return;

    uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
    uint64 const key = MakePairKey(botGuidLow, playerGuidLow);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        uint64 consumedExp = nowSec + 300;
        auto it = m_tickets.find(key);
        if (it != m_tickets.end())
        {
            consumedExp = std::max(it->second.expiresAtSec, nowSec + 15);
            m_tickets.erase(it);
        }
        auto& slot = m_consumedTickets[key];
        if (consumedExp > slot)
            slot = consumedExp;
    }

    CharacterDatabase.Execute(
        "DELETE FROM soulcore_lfg_invite_tickets WHERE bot_guid = {} AND player_guid = {}",
        botGuidLow, playerGuidLow);
}

void WildInvitePacingMgr::RecordRecentWhisper(uint32 botGuidLow, uint32 playerGuidLow)
{
    if (!botGuidLow || !playerGuidLow)
        return;

    uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
    uint64 const key = MakePairKey(botGuidLow, playerGuidLow);

    std::lock_guard<std::mutex> lock(m_mutex);
    m_recentWhispers[key] = nowSec + RECENT_WHISPER_TTL_SEC;
    if (m_recentWhispers.size() > 4096 && nowSec >= m_lastWhisperPruneSec + 30)
    {
        m_lastWhisperPruneSec = nowSec;
        for (auto it = m_recentWhispers.begin(); it != m_recentWhispers.end();)
            it = (it->second <= nowSec) ? m_recentWhispers.erase(it) : std::next(it);
    }
}

bool WildInvitePacingMgr::IsFamiliarOrFriend(Player const* bot, Player* human) const
{
    if (!bot || !human || bot == human)
        return false;

    // Trust ONLY bot-side earned social bond (bot_social_bond) or shared guild membership.
    // Unidirectional client /friend (human->GetSocial()->HasFriend) is intentionally excluded
    // so strangers cannot self-grant fast-accept or dungeon NEED->GREED courtesy.
    if (bot->GetGuildId() != 0 && bot->GetGuildId() == human->GetGuildId())
        return true;

    uint64 const key = MakePairKey(bot->GetGUID().GetCounter(), human->GetGUID().GetCounter());
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_familiarPairs.find(key) != m_familiarPairs.end();
}

WildInviteOutcome WildInvitePacingMgr::EvaluateInviteAction(Player* bot, Player* inviter, std::string& outWhisper,
                                                            uint32& outWaitDelayMs, bool& outShouldSchedule)
{
    outWhisper.clear();
    outWaitDelayMs = 0;
    outShouldSchedule = false;
    if (!bot || !inviter || !bot->GetSession() || !inviter->GetSession())
        return WildInviteOutcome::ACCEPT;

    // Only pace cold/social invites from real humans to living-world RandomBots.
    // GMs, bot-to-bot trickles, same-account warband alts, and disabled config bypass immediately.
    if (!sPlayerbotAIConfig.WildInvitePacingEnable ||
        !sRandomPlayerbotMgr.IsRandomBot(bot) ||
        inviter->CanBeGameMaster() ||
        inviter->GetSession()->IsHeadless() ||
        bot->GetSession()->GetAccountId() == inviter->GetSession()->GetAccountId())
    {
        return WildInviteOutcome::ACCEPT;
    }

    uint32 const botGuidLow = bot->GetGUID().GetCounter();
    uint32 const invGuidLow = inviter->GetGUID().GetCounter();
    uint64 const key = MakePairKey(botGuidLow, invGuidLow);
    uint64 const nowSec = static_cast<uint64>(GameTime::GetGameTime().count());
    uint64 const nowMs  = static_cast<uint64>(GameTime::GetGameTimeMS().count());
    uint64 const declineCdSec =
        std::clamp<uint32>(sPlayerbotAIConfig.WildInviteDeclineCooldownSec, DECLINE_CD_MIN_SEC, DECLINE_CD_MAX_SEC);

    // Same guild only (unidirectional /friend excluded to prevent forging familiar fast-accept)
    bool const isSameGuild = (bot->GetGuildId() != 0 && bot->GetGuildId() == inviter->GetGuildId());

    bool consumeTicketAfterLock = false;
    bool decidedReady = false;
    WildInviteOutcome result = WildInviteOutcome::WAIT;

    {
        std::lock_guard<std::mutex> lock(m_mutex);

        // 1. Check if we already scheduled a pending reaction for this exact invite
        auto pit = m_pending.find(key);
        if (pit != m_pending.end())
        {
            if (nowMs >= pit->second.createdAtMs && (nowMs - pit->second.createdAtMs) > PENDING_STALE_MS)
            {
                m_pending.erase(pit);
            }
            else if (nowMs < pit->second.decideAtMs)
            {
                outWaitDelayMs = static_cast<uint32>(pit->second.decideAtMs - nowMs);
                return WildInviteOutcome::WAIT;
            }
            else
            {
                PendingDecision done = std::move(pit->second);
                m_pending.erase(pit);
                outWhisper = std::move(done.whisperText);
                if (done.setsDeclineCooldown)
                    m_declineCooldowns[key] = DeclineEntry{nowSec + declineCdSec, nowSec};
                if (done.opensInquiryWindow)
                    m_inquiryWindows[key] = nowSec + INQUIRY_WINDOW_TTL_SEC;
                consumeTicketAfterLock = done.consumesTicket;
                result = done.finalOutcome;
                decidedReady = true;
            }
        }

        if (!decidedReady)
        {
            // 2. Gather social / ticket / cooldown signals under single lock
            auto tit = m_tickets.find(key);
            bool const hasTicket = (tit != m_tickets.end() && tit->second.maxLvAbove > 0 && tit->second.expiresAtSec > nowSec);
            bool const isFamiliar = isSameGuild || (m_familiarPairs.find(key) != m_familiarPairs.end());
            auto wit = m_recentWhispers.find(key);
            bool const hasRecentWhisper = (wit != m_recentWhispers.end() && wit->second > nowSec);
            auto iit = m_inquiryWindows.find(key);
            bool const hasInquiryWindow = (iit != m_inquiryWindows.end() && iit->second > nowSec);

            // Active 10-minute decline cooldown blocks repeated cold-invite spam (overridden ONLY by voluntary LFG ticket)
            auto dit = m_declineCooldowns.find(key);
            if (dit != m_declineCooldowns.end())
            {
                if (dit->second.expiresAtSec <= nowSec)
                {
                    m_declineCooldowns.erase(dit);
                }
                else if (!hasTicket)
                {
                    if (nowSec >= dit->second.lastWarnAtSec + DECLINE_WARN_THROTTLE_SEC)
                    {
                        dit->second.lastWarnAtSec = nowSec;
                        outWhisper = "刚说过这会儿不太方便啦，待会儿再说~";
                        return WildInviteOutcome::DECLINE_WHISPER;
                    }
                    return WildInviteOutcome::DECLINE_SILENT;
                }
            }

            PendingDecision dec;
            dec.createdAtMs = nowMs;
            uint32 delayMs = 2000;

            // 3. Fast-track (Bot-side Familiar / Guild / Voluntary LFG Ticket / Recent Whisper): 1-3s quick natural accept
            if (hasTicket || isFamiliar || hasRecentWhisper)
            {
                dec.finalOutcome = WildInviteOutcome::ACCEPT;
                delayMs = ThreadSafeRandRange(1000, 3000);
                dec.consumesTicket = hasTicket;
                if (isFamiliar && !hasTicket)
                {
                    dec.whisperText = PickLine({
                        "老熟人拉我必须来！走着",
                        "嘿，刚看到你邀请就点啦，今天去哪？",
                        "有空有空，拉我就走！",
                    });
                }
                m_inquiryWindows.erase(key);
            }
            // 4. Re-invite within 120s inquiry window (after bot asked "去哪？打啥本呀？"): 80% smooth accept / 20% decline
            else if (hasInquiryWindow)
            {
                m_inquiryWindows.erase(key);
                delayMs = ThreadSafeRandRange(1500, 3000);
                if (ThreadSafeRandRange(1, 100) <= 80)
                {
                    dec.finalOutcome = WildInviteOutcome::ACCEPT;
                    dec.whisperText = PickLine({"行吧，先进组看看去哪", "好嘞，先进队再说"});
                }
                else
                {
                    dec.finalOutcome = WildInviteOutcome::DECLINE_WHISPER;
                    dec.setsDeclineCooldown = true;
                    dec.whisperText = "不好意思这会儿有点忙，先不去啦";
                }
            }
            // 5. Cold stranger blind invite: "顺手体验" pacing (non-blocking 2-5s reaction delay)
            else
            {
                bool const inInstanceOrBg =
                    bot->InBattleground() || bot->InBattlegroundQueue() ||
                    (bot->GetMap() && bot->GetMap()->Instanceable());
                bool const inCombat = bot->IsInCombat();

                if (inInstanceOrBg)
                {
                    dec.finalOutcome = WildInviteOutcome::DECLINE_WHISPER;
                    delayMs = ThreadSafeRandRange(2000, 4000);
                    dec.setsDeclineCooldown = true;
                    dec.whisperText = PickLine({
                        "我在副本/战场里呢，抽不开身，下次哈",
                        "刚进本打着呢，这趟去不了啦",
                    });
                }
                else if (inCombat)
                {
                    delayMs = ThreadSafeRandRange(2000, 5000);
                    if (ThreadSafeRandRange(1, 100) <= 85)
                    {
                        dec.finalOutcome = WildInviteOutcome::DECLINE_WHISPER;
                        dec.setsDeclineCooldown = true;
                        dec.whisperText = PickLine({
                            "正打怪清任务呢，抽不开身，下次哈",
                            "手上怪还没清完，先不组啦",
                        });
                    }
                    else
                    {
                        dec.finalOutcome = WildInviteOutcome::ACCEPT;
                    }
                }
                else
                {
                    // Idle / free in overworld or city: 55% delayed accept / 25% whisper question / 20% polite decline
                    uint32 const roll = ThreadSafeRandRange(1, 100);
                    if (roll <= 55)
                    {
                        dec.finalOutcome = WildInviteOutcome::ACCEPT;
                        delayMs = ThreadSafeRandRange(2000, 5000);
                    }
                    else if (roll <= 80)
                    {
                        dec.finalOutcome = WildInviteOutcome::INQUIRE_DECLINE;
                        delayMs = ThreadSafeRandRange(2000, 4000);
                        dec.opensInquiryWindow = true;
                        dec.whisperText = PickLine({
                            "去哪？打啥本呀？回我一句或直接再拉",
                            "打什么本呀？告诉我一声或者再点下组",
                            "去哪边呀？清任务还是下本？",
                        });
                    }
                    else
                    {
                        dec.finalOutcome = WildInviteOutcome::DECLINE_WHISPER;
                        delayMs = ThreadSafeRandRange(2000, 5000);
                        dec.setsDeclineCooldown = true;
                        dec.whisperText = PickLine({
                            "刚准备清完包歇会儿呢，下次哈",
                            "待会儿有点事要下了，这趟就不去了",
                            "刚回城整装备呢，先不组啦",
                        });
                    }
                }
            }

            dec.decideAtMs = nowMs + delayMs;
            outWaitDelayMs = delayMs;
            outShouldSchedule = true;
            m_pending[key] = std::move(dec);
            return WildInviteOutcome::WAIT;
        }
    }

    if (consumeTicketAfterLock)
        ConsumeVoluntaryTicket(botGuidLow, invGuidLow);
    return result;
}
