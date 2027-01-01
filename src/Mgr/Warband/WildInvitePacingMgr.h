/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#ifndef PLAYERBOTS_WILD_INVITE_PACING_MGR_H
#define PLAYERBOTS_WILD_INVITE_PACING_MGR_H

#include "AsyncCallbackProcessor.h"
#include "ObjectGuid.h"
#include "QueryCallback.h"
#include <algorithm>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

class Player;

enum class WildInviteOutcome : uint8
{
    WAIT            = 0, // Keep invite pending until scheduled reaction timestamp (non-blocking)
    ACCEPT          = 1, // Accept group invite now
    DECLINE_SILENT  = 2, // Decline without extra whisper (e.g. repeat invite during cooldown)
    DECLINE_WHISPER = 3, // Decline and send polite realistic reason whisper
    INQUIRE_DECLINE = 4  // Decline blind invite, open 120s inquiry window, whisper "去哪？打啥本呀？"
};

class WildInvitePacingMgr
{
public:
    static WildInvitePacingMgr& instance()
    {
        static WildInvitePacingMgr inst;
        return inst;
    }

    // World thread lifecycle hooks (NEVER call blocking DB queries from MapUpdate or World hot path)
    void Initialize();
    void UpdateWorld(uint32 diff);

    // Thread-safe in-memory queries callable from Security / MapUpdate / LootRoll / PlayerScript
    uint8 GetVoluntaryTicketMaxLvAbove(uint32 botGuidLow, uint32 playerGuidLow) const;
    bool HasVoluntaryTicket(uint32 botGuidLow, uint32 playerGuidLow) const;
    void ConsumeVoluntaryTicket(uint32 botGuidLow, uint32 playerGuidLow);

    void RecordRecentWhisper(uint32 botGuidLow, uint32 playerGuidLow);
    bool IsFamiliarOrFriend(Player const* bot, Player* human) const;

    WildInviteOutcome EvaluateInviteAction(Player* bot, Player* inviter, std::string& outWhisper,
                                           uint32& outWaitDelayMs, bool& outShouldSchedule);

private:
    WildInvitePacingMgr() = default;
    ~WildInvitePacingMgr() = default;

    struct TicketEntry
    {
        uint8 maxLvAbove = 8;
        uint64 expiresAtSec = 0;
    };

    struct DeclineEntry
    {
        uint64 expiresAtSec = 0;
        uint64 lastWarnAtSec = 0;
    };

    struct PendingDecision
    {
        WildInviteOutcome finalOutcome = WildInviteOutcome::ACCEPT;
        uint64 createdAtMs = 0;
        uint64 decideAtMs = 0;
        std::string whisperText;
        bool setsDeclineCooldown = false;
        bool opensInquiryWindow = false;
        bool consumesTicket = false;
    };

    static inline uint64 MakePairKey(uint32 botGuidLow, uint32 playerGuidLow)
    {
        return (static_cast<uint64>(botGuidLow) << 32) | static_cast<uint64>(playerGuidLow);
    }

    void EnsureSchema();
    void RequestTicketsSyncAsync();
    void RequestFamiliarsSyncAsync();
    void PruneExpiredCaches(uint64 nowSec, uint64 nowMs);

    mutable std::mutex m_mutex;
    bool m_initialized = false;
    bool m_ticketSyncInFlight = false;
    bool m_familiarSyncInFlight = false;
    uint32 m_ticketSyncAccumMs = 0;
    uint32 m_familiarSyncAccumMs = 0;
    uint32 m_pruneAccumMs = 0;
    uint64 m_lastWhisperPruneSec = 0;

    AsyncCallbackProcessor<QueryCallback> m_queryProcessor;

    std::unordered_map<uint64, TicketEntry> m_tickets;           // (bot, player) -> voluntary LFG ticket
    std::unordered_map<uint64, uint64> m_consumedTickets;        // (bot, player) -> consumed expiresAtSec tombstone
    std::unordered_map<uint64, int32> m_familiarPairs;           // (bot, human) -> earned bot_social_bond affinity
    std::unordered_map<uint64, uint64> m_recentWhispers;         // (bot, human) -> expiresAtSec (120s)
    std::unordered_map<uint64, uint64> m_inquiryWindows;         // (bot, human) -> expiresAtSec (120s)
    std::unordered_map<uint64, DeclineEntry> m_declineCooldowns; // (bot, human) -> 10m decline memory
    std::unordered_map<uint64, PendingDecision> m_pending;       // (bot, human) -> locked non-blocking decision
};

#define sWildInvitePacingMgr WildInvitePacingMgr::instance()

#endif
