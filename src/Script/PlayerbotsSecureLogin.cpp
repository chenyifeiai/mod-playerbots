/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "DatabaseEnv.h"
#include "GameTime.h"
#include "Log.h"
#include "ObjectAccessor.h"
#include "Opcodes.h"
#include "Pet.h"
#include "Player.h"
#include "Playerbots.h"
#include "ScriptMgr.h"
#include "ServerScript.h"
#include "Transaction.h"
#include "WarbandAutonomousMgr.h"
#include "WorldPacket.h"
#include "WorldScript.h"
#include "WorldSession.h"
#include "WorldSessionMgr.h"
#include <unordered_map>

namespace
{
    constexpr uint64 SECURE_LOGIN_TIMEOUT_SEC = 10;

    struct PendingTakeoverState
    {
        ObjectGuid loginGuid;
        uint32 accountId = 0;
        uint64 startedAt = 0;
        bool commitDone = false;
        bool timedOut = false;
    };

    // Accessed solely on the world thread (WorldSession::Update -> CanPacketReceive & ProcessQueryCallbacks & WorldScript::OnUpdate)
    std::unordered_map<uint32, PendingTakeoverState> sPendingTakeovers; // guidLow -> state
    uint32 sPendingTakeoverCheckAccumMs = 0;

    Player* FindOnlineAltbotByGuid(ObjectGuid guid)
    {
        if (!guid)
            return nullptr;

        Player* p = ObjectAccessor::FindPlayer(guid);
        if (!p)
            return nullptr;

        PlayerbotAI* botAI = GET_PLAYERBOT_AI(p);
        if (!botAI || IsSelfBot(p))
            return nullptr;

        return p;
    }

    void ForceLogoutViaPlayerbotHolder(Player* target, bool saveToDB)
    {
        if (!target)
            return;

        ObjectGuid const guid = target->GetGUID();
        PlayerbotAI* botAI = GET_PLAYERBOT_AI(target);
        if (!botAI)
            return;

        if (sWarbandAutonomousMgr.GetPlayerBot(guid))
        {
            sWarbandAutonomousMgr.LogoutPlayerBot(guid, saveToDB);
            return;
        }

        if (Player* master = botAI->GetMaster())
        {
            if (PlayerbotMgr* mgr = GET_PLAYERBOT_MGR(master))
            {
                if (mgr->GetPlayerBot(guid))
                {
                    mgr->LogoutPlayerBot(guid, saveToDB);
                    return;
                }
            }
        }

        if (sRandomPlayerbotMgr.GetPlayerBot(guid))
        {
            sRandomPlayerbotMgr.LogoutPlayerBot(guid, saveToDB);
            return;
        }

        // Fallback safety if detached from all holders
        if (WorldSession* botSession = target->GetSession())
        {
            if (botSession->IsHeadless() && !botSession->IsLoggingOut())
            {
                botSession->LogoutPlayer(saveToDB);
                delete botSession;
            }
        }
    }
}

class PlayerbotsSecureLoginServerScript : public ServerScript
{
public:
    PlayerbotsSecureLoginServerScript()
        : ServerScript("PlayerbotsSecureLoginServerScript", { SERVERHOOK_CAN_PACKET_RECEIVE }) {}

    bool CanPacketReceive(WorldSession* session, WorldPacket const& packet) override
    {
        if (!session || session->IsHeadless())
            return true;

        uint16 const opcode = packet.GetOpcode();
        if (opcode == CMSG_CHAR_ENUM)
        {
            sWarbandAutonomousMgr.FlushAccountBotsToDB(session->GetAccountId());
            return true;
        }

        if (opcode != CMSG_PLAYER_LOGIN)
            return true;

        WorldPacket pkt(packet);
        ObjectGuid loginGuid;
        pkt >> loginGuid;

        if (!loginGuid || !loginGuid.IsPlayer())
            return true;

        uint32 const guidLow = loginGuid.GetCounter();
        uint32 const accId   = session->GetAccountId();
        uint64 const now     = static_cast<uint64>(GameTime::GetGameTime().count());

        // Check if this CMSG_PLAYER_LOGIN is the post-commit replay or a duplicate while DB commit is in flight
        if (auto it = sPendingTakeovers.find(guidLow); it != sPendingTakeovers.end())
        {
            if (it->second.commitDone && it->second.accountId == accId)
            {
                sPendingTakeovers.erase(it);
                return true; // Async SaveToDB transaction has committed in MySQL; release to LoginQueryHolder!
            }

            if (now < it->second.startedAt + 15)
            {
                return false; // Hold duplicate packet while SaveToDB transaction is committing
            }

            sPendingTakeovers.erase(it);
        }

        Player* existingAltbot = FindOnlineAltbotByGuid(loginGuid);
        if (!existingAltbot)
            return true;

        // Verify ownership before tearing down any online bot session
        if (!existingAltbot->GetSession() || existingAltbot->GetSession()->GetAccountId() != accId)
            return true;

        // 1. Stamp takeover hold so WarbandAutonomousMgr will not respawn during grace window
        sWarbandAutonomousMgr.NotifyHumanTakeover(loginGuid);

        // 2. Settle any pending far teleport while still in world so coordinates save accurately
        WorldSession* botSession = existingAltbot->GetSession();
        uint8 guard = 10;
        while (existingAltbot->IsBeingTeleportedFar() && guard-- > 0)
            botSession->HandleMoveWorldportAck();

        // 3. Persist active pet & clear vendor buyback slots while character is still attached to map
        //    NOTE: Deliberately preserve real HP, mana, combat position, and surrounding mob threat (zero fake shield/aggro wipe!)
        existingAltbot->RemovePet(nullptr, PET_SAVE_AS_CURRENT);
        for (int j = BUYBACK_SLOT_START; j < BUYBACK_SLOT_END; ++j)
        {
            uint32 const eslot = j - BUYBACK_SLOT_START;
            existingAltbot->SetGuidValue(PLAYER_FIELD_VENDORBUYBACK_SLOT_1 + (eslot * 2), ObjectGuid::Empty);
            existingAltbot->SetUInt32Value(PLAYER_FIELD_BUYBACK_PRICE_1 + eslot, 0);
            existingAltbot->SetUInt32Value(PLAYER_FIELD_BUYBACK_TIMESTAMP_1 + eslot, 0);
        }

        if (!sRandomPlayerbotMgr.IsRandomBot(existingAltbot) && existingAltbot->isTaxiCheater())
            existingAltbot->SetTaxiCheater(false);

        // 4. Serialize full character state into an explicit transaction BEFORE tearing down the headless session
        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        existingAltbot->SaveToDB(trans, false, true);

        // 5. Tear down headless bot session WITHOUT queuing a second competing save
        ForceLogoutViaPlayerbotHolder(existingAltbot, false);

        // 6. Commit SaveToDB transaction on CharacterDatabase async pool and replay CMSG_PLAYER_LOGIN strictly AFTER commit
        sPendingTakeovers[guidLow] = PendingTakeoverState{loginGuid, accId, now, false, false};

        LOG_INFO("playerbots",
                 "[WarbandAutonomous] SecureLogin barrier engaged for GUID {} (acc {}): awaiting SaveToDB commit before LoginQueryHolder",
                 guidLow, accId);

        session->AddTransactionCallback(CharacterDatabase.AsyncCommitTransaction(trans))
            .AfterComplete([accId, loginGuid, guidLow](bool success)
            {
                auto pIt = sPendingTakeovers.find(guidLow);
                if (pIt == sPendingTakeovers.end() || pIt->second.timedOut)
                {
                    LOG_WARN("playerbots",
                             "[WarbandAutonomous] SecureLogin late SaveToDB callback arrived for GUID {} (acc {}, success={}) after timeout fallback already released login",
                             guidLow, accId, success);
                    if (pIt != sPendingTakeovers.end())
                        sPendingTakeovers.erase(pIt);
                    return;
                }

                pIt->second.commitDone = true;

                WorldSession* realSess = sWorldSessionMgr->FindSession(accId);
                if (!realSess || realSess->PlayerLoading() || realSess->GetPlayer() != nullptr)
                {
                    sPendingTakeovers.erase(pIt);
                    return;
                }

                if (success)
                {
                    LOG_INFO("playerbots",
                             "[WarbandAutonomous] SecureLogin barrier committed for GUID {} (acc {}): releasing CMSG_PLAYER_LOGIN (0 rollback)",
                             guidLow, accId);
                }
                else
                {
                    LOG_ERROR("playerbots",
                              "[WarbandAutonomous] SecureLogin SaveToDB transaction FAILED for GUID {} (acc {}): releasing CMSG_PLAYER_LOGIN via fail-open fallback so client does not hang",
                              guidLow, accId);
                }

                WorldPacket* replayPkt = new WorldPacket(CMSG_PLAYER_LOGIN, 8);
                *replayPkt << loginGuid;
                realSess->QueuePacket(replayPkt);
            });

        return false;
    }
};

class PlayerbotsSecureLoginWorldScript : public WorldScript
{
public:
    PlayerbotsSecureLoginWorldScript()
        : WorldScript("PlayerbotsSecureLoginWorldScript", { WORLDHOOK_ON_UPDATE }) {}

    void OnUpdate(uint32 diff) override
    {
        if (sPendingTakeovers.empty())
            return;

        sPendingTakeoverCheckAccumMs += diff;
        if (sPendingTakeoverCheckAccumMs < 1000)
            return;
        sPendingTakeoverCheckAccumMs = 0;

        uint64 const now = static_cast<uint64>(GameTime::GetGameTime().count());
        for (auto it = sPendingTakeovers.begin(); it != sPendingTakeovers.end(); )
        {
            uint32 const guidLow = it->first;
            PendingTakeoverState& st = it->second;

            WorldSession* realSess = sWorldSessionMgr->FindSession(st.accountId);
            if (!realSess || realSess->PlayerLoading() || realSess->GetPlayer() != nullptr)
            {
                it = sPendingTakeovers.erase(it);
                continue;
            }

            if (!st.commitDone && now >= st.startedAt + SECURE_LOGIN_TIMEOUT_SEC)
            {
                st.commitDone = true;
                st.timedOut = true;
                LOG_ERROR("playerbots",
                          "[WarbandAutonomous] SecureLogin SaveToDB barrier TIMED OUT after {}s for GUID {} (acc {}): releasing CMSG_PLAYER_LOGIN via timeout fallback so client does not hang",
                          now - st.startedAt, guidLow, st.accountId);

                WorldPacket* replayPkt = new WorldPacket(CMSG_PLAYER_LOGIN, 8);
                *replayPkt << st.loginGuid;
                realSess->QueuePacket(replayPkt);
            }

            if (st.commitDone && now >= st.startedAt + SECURE_LOGIN_TIMEOUT_SEC * 3)
            {
                it = sPendingTakeovers.erase(it);
                continue;
            }

            ++it;
        }
    }
};

void AddPlayerbotsSecureLoginScripts()
{
    new PlayerbotsSecureLoginServerScript();
    new PlayerbotsSecureLoginWorldScript();
}
