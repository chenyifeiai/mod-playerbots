/*
 * This file is part of the mod-playerbots module for AzerothCore. See AUTHORS file for Copyright
 * information; released under GNU GPL v2 license, redistribute/modify under version 2 of the License,
 * or (at your option) any later version.
 */

#include "BattleGroundTactics.h"
#include "Chat.h"
#include "DungeonLeadActions.h"
#include "DungeonLeadCanary.h"
#include "DungeonTestBotPool.h"
#include "GuildTaskMgr.h"
#include "LFGMgr.h"
#include "ObjectAccessor.h"
#include "PerfMonitor.h"
#include "PlayerbotMgr.h"
#include "RandomPlayerbotMgr.h"
#include "ScriptMgr.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <unordered_map>

using namespace Acore::ChatCommands;

class playerbots_commandscript : public CommandScript
{
public:
    playerbots_commandscript() : CommandScript("playerbots_commandscript") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable playerbotsDebugCommandTable = {
            {"bg", HandleDebugBGCommand, SEC_GAMEMASTER, Console::Yes},
        };

        static ChatCommandTable playerbotsAccountCommandTable = {
            {"setKey", HandleSetSecurityKeyCommand, SEC_PLAYER, Console::No},
            {"link", HandleLinkAccountCommand, SEC_PLAYER, Console::No},
            {"linkedAccounts", HandleViewLinkedAccountsCommand, SEC_PLAYER, Console::No},
            {"unlink", HandleUnlinkAccountCommand, SEC_PLAYER, Console::No},
        };

        static ChatCommandTable playerbotsTestBotPoolCommandTable = {
            {"acquire", HandleTestBotPoolAcquireCommand, SEC_GAMEMASTER, Console::Yes},
            {"status", HandleTestBotPoolStatusCommand, SEC_GAMEMASTER, Console::Yes},
            {"release", HandleTestBotPoolReleaseCommand, SEC_GAMEMASTER, Console::Yes},
            {"run", HandleTestBotPoolRunCommand, SEC_GAMEMASTER, Console::Yes},
        };

        static ChatCommandTable playerbotsCommandTable = {
            {"bot", HandlePlayerbotCommand, SEC_PLAYER, Console::No},
            {"gtask", HandleGuildTaskCommand, SEC_GAMEMASTER, Console::Yes},
            {"pmon", HandlePerfMonCommand, SEC_GAMEMASTER, Console::Yes},
            {"rndbot", HandleRandomPlayerbotCommand, SEC_GAMEMASTER, Console::Yes},
            {"canarytest", HandleCanaryTestCommand, SEC_GAMEMASTER, Console::Yes},
            {"lfgstate", HandleLfgStateCommand, SEC_GAMEMASTER, Console::Yes},
            {"pathcheck", HandlePathCheckCommand, SEC_GAMEMASTER, Console::Yes},
            {"testbotpool", playerbotsTestBotPoolCommandTable},
            {"debug", playerbotsDebugCommandTable},
            {"account", playerbotsAccountCommandTable},
        };

        static ChatCommandTable commandTable = {
            {"playerbots", playerbotsCommandTable},
        };

        return commandTable;
    }

    static bool HandlePlayerbotCommand(ChatHandler* handler, char const* args)
    {
        return PlayerbotMgr::HandlePlayerbotMgrCommand(handler, args);
    }

    static bool HandleRandomPlayerbotCommand(ChatHandler* handler, char const* args)
    {
        return RandomPlayerbotMgr::HandlePlayerbotConsoleCommand(handler, args);
    }

    // ".playerbots canarytest <lfgId> [groups]" - Console::Yes, so reachable via SOAP (unlike the
    // whisper-based "canarytest" chat shortcut in DungeonLeadActions.cpp, which needs a live game
    // session): the operator-facing way to trigger DungeonLead::TriggerTargetedTest() without
    // logging in - including running several in parallel via [groups] to gather data faster.
    // Same underlying function, same CanaryEnabled/CanaryAllowedLfgIds/CanaryMaxConcurrent gating
    // either way.
    static bool HandleCanaryTestCommand(ChatHandler* handler, char const* args)
    {
        uint32 lfgId = 0, groups = 1;
        try
        {
            if (args && *args)
            {
                std::istringstream iss(args);
                std::string lfgTok, groupsTok;
                iss >> lfgTok;
                lfgId = static_cast<uint32>(std::stoul(lfgTok));
                if (iss >> groupsTok)
                    groups = std::max(1u, static_cast<uint32>(std::stoul(groupsTok)));
            }
        }
        catch (std::exception const&)
        {
            lfgId = 0;
        }
        if (!lfgId)
        {
            handler->PSendSysMessage("Usage: .playerbots canarytest <lfgId> [groups]");
            return true;
        }

        std::string const result = DungeonLead::TriggerTargetedTest(nullptr, lfgId, groups);
        handler->PSendSysMessage(result);  // no {} placeholders needed - the string is complete already
        return true;
    }

    // ".playerbots lfgstate <botName>" - one-off diagnostic (added while live-debugging why a
    // canarytest-queued bot wasn't progressing): the "lfg"/"network" loggers this server's real
    // LFG queue/proposal code logs through fall back to Logger.root's level (Error-only on this
    // server), so their own activity is invisible in every log file regardless of whether a join
    // actually succeeds - this reads sLFGMgr's in-memory state directly instead of guessing from
    // an absent log line.
    static bool HandleLfgStateCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
        {
            handler->PSendSysMessage("Usage: .playerbots lfgstate <botName>");
            return true;
        }
        Player* bot = ObjectAccessor::FindPlayerByName(args);
        if (!bot)
        {
            handler->PSendSysMessage("No online player/bot named '{}'", args);
            return true;
        }
        lfg::LfgState state = sLFGMgr->GetState(bot->GetGUID());
        char const* names[] = {"NONE", "ROLECHECK", "QUEUED", "PROPOSAL", "BOOT",
                                "DUNGEON", "FINISHED_DUNGEON", "RAIDBROWSER"};
        char const* name = (size_t(state) < sizeof(names) / sizeof(names[0])) ? names[state] : "?";
        Group* group = bot->GetGroup();
        std::string const groupInfo = group ? std::to_string(group->GetMembersCount()) + " members" : "none";
        handler->PSendSysMessage("{}: lfg state = {} ({}), group = {}, map = {}", args, name, int(state),
                                  groupInfo, bot->GetMapId());
        return true;
    }

    // ".playerbots pathcheck <botName> <x> <y> <z>" - one-off diagnostic (2026-09-12 night's
    // 49-party scale test surfaced a cluster of Verdan the Everliving/Lord Serpentis skip_stuck
    // events, all with the bot's real Z far below the route's target Z - those two bosses sit on
    // a platform ~50-90 units higher than the rest of the dungeon). Runs the exact same
    // PathGenerator call MoveRouteTo() uses in production and dumps what it actually returns,
    // instead of guessing at a route/waypoint fix from telemetry distance numbers alone.
    static bool HandlePathCheckCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
        {
            handler->PSendSysMessage("Usage: .playerbots pathcheck <botName> <x> <y> <z>");
            return true;
        }
        std::istringstream iss(args);
        std::string botName;
        float x = 0.f, y = 0.f, z = 0.f;
        if (!(iss >> botName >> x >> y >> z))
        {
            handler->PSendSysMessage("Usage: .playerbots pathcheck <botName> <x> <y> <z>");
            return true;
        }
        Player* bot = ObjectAccessor::FindPlayerByName(botName);
        if (!bot)
        {
            handler->PSendSysMessage("No online player/bot named '{}'", botName);
            return true;
        }
        std::string const result = DungeonLead::DiagnosePath(bot, x, y, z);
        handler->PSendSysMessage(result);
        return true;
    }

    // ".playerbots testbotpool acquire tank|healer [level]" (default level 18, mid Wailing
    // Caverns range) - Phase 1 of DungeonTestBotPool, see DungeonTestBotPool.h. Reserves and logs
    // in one AddClass character, asynchronously - check "testbotpool status" for progress.
    // Same class-name set the upstream ".playerbots bot addclass" command accepts, so an operator
    // only needs to remember one vocabulary.
    static bool ClassIdForName(std::string const& name, uint8& outClassId)
    {
        static std::unordered_map<std::string, uint8> const classes = {
            {"warrior", CLASS_WARRIOR}, {"paladin", CLASS_PALADIN}, {"hunter", CLASS_HUNTER},
            {"rogue", CLASS_ROGUE}, {"priest", CLASS_PRIEST}, {"shaman", CLASS_SHAMAN},
            {"mage", CLASS_MAGE}, {"warlock", CLASS_WARLOCK}, {"druid", CLASS_DRUID},
            {"dk", CLASS_DEATH_KNIGHT},
        };
        auto it = classes.find(name);
        if (it == classes.end())
            return false;
        outClassId = it->second;
        return true;
    }

    static bool HandleTestBotPoolAcquireCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
        {
            handler->PSendSysMessage("Usage: .playerbots testbotpool acquire tank|healer|dps [class] [level]");
            return true;
        }
        std::istringstream iss(args);
        std::string roleTok;
        iss >> roleTok;
        std::transform(roleTok.begin(), roleTok.end(), roleTok.begin(), ::tolower);

        std::string message;
        if (roleTok == "tank" || roleTok == "healer" || roleTok == "heal")
        {
            DungeonLead::TestBotRole const role =
                roleTok == "tank" ? DungeonLead::TestBotRole::Tank : DungeonLead::TestBotRole::Healer;
            uint32 level = 18;
            std::string lvlTok;
            if (iss >> lvlTok)
            {
                try { level = std::stoul(lvlTok); }
                catch (std::exception const&) { /* keep default */ }
            }
            DungeonLead::AcquireTestBot(role, level, message);
        }
        else if (roleTok == "dps")
        {
            std::string classTok;
            iss >> classTok;
            std::transform(classTok.begin(), classTok.end(), classTok.begin(), ::tolower);
            uint8 classId = 0;
            if (!ClassIdForName(classTok, classId))
            {
                handler->PSendSysMessage("Usage: .playerbots testbotpool acquire dps "
                                          "warrior|paladin|hunter|rogue|priest|shaman|mage|warlock|druid|dk [level]");
                return true;
            }
            uint32 level = 18;
            std::string lvlTok;
            if (iss >> lvlTok)
            {
                try { level = std::stoul(lvlTok); }
                catch (std::exception const&) { /* keep default */ }
            }
            DungeonLead::AcquireDpsTestBot(classId, level, message);
        }
        else
        {
            handler->PSendSysMessage("Unknown role '{}' - use tank, healer, or dps", roleTok);
            return true;
        }

        handler->PSendSysMessage(message);
        return true;
    }

    static bool HandleTestBotPoolStatusCommand(ChatHandler* handler, char const* /*args*/)
    {
        handler->PSendSysMessage(DungeonLead::TestBotPoolStatus());
        return true;
    }

    static bool HandleTestBotPoolReleaseCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
        {
            handler->PSendSysMessage("Usage: .playerbots testbotpool release <botName>");
            return true;
        }
        handler->PSendSysMessage(DungeonLead::ReleaseTestBot(args));
        return true;
    }

    // ".playerbots testbotpool run <lfgId>" - queues every currently-Ready lease into LFG for
    // that dungeon; AutoBot Canary (must be enabled, with lfgId allowlisted) picks up the resulting
    // group once matchmaking teleports it in. See DungeonTestBotPool.h.
    static bool HandleTestBotPoolRunCommand(ChatHandler* handler, char const* args)
    {
        uint32 lfgId = 0;
        try
        {
            if (args && *args)
                lfgId = static_cast<uint32>(std::stoul(args));
        }
        catch (std::exception const&)
        {
            lfgId = 0;
        }
        if (!lfgId)
        {
            handler->PSendSysMessage("Usage: .playerbots testbotpool run <lfgId>");
            return true;
        }
        handler->PSendSysMessage(DungeonLead::RunTestParty(lfgId));
        return true;
    }

    static bool HandleGuildTaskCommand(ChatHandler* handler, char const* args)
    {
        return GuildTaskMgr::HandleConsoleCommand(handler, args);
    }

    static bool HandlePerfMonCommand(ChatHandler* /*handler*/, char const* args)
    {
        if (!strcmp(args, "reset"))
        {
            sPerfMonitor.Reset();
            return true;
        }

        if (!strcmp(args, "tick"))
        {
            sPerfMonitor.PrintStats(true, false);
            return true;
        }

        if (!strcmp(args, "stack"))
        {
            sPerfMonitor.PrintStats(false, true);
            return true;
        }

        if (!strcmp(args, "toggle"))
        {
            sPlayerbotAIConfig.perfMonEnabled = !sPlayerbotAIConfig.perfMonEnabled;
            if (sPlayerbotAIConfig.perfMonEnabled)
                LOG_INFO("playerbots", "Performance monitor enabled");
            else
                LOG_INFO("playerbots", "Performance monitor disabled");
            return true;
        }

        sPerfMonitor.PrintStats();
        return true;
    }

    static bool HandleDebugBGCommand(ChatHandler* handler, char const* args)
    {
        return BGTactics::HandleConsoleCommand(handler, args);
    }

    static bool HandleSetSecurityKeyCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
        {
            handler->PSendSysMessage("Usage: .playerbots account setKey <securityKey>");
            return false;
        }

        Player* player = handler->GetSession()->GetPlayer();
        std::string key = args;

        PlayerbotMgr* mgr = PlayerbotsMgr::instance().GetPlayerbotMgr(player);
        if (mgr)
        {
            mgr->HandleSetSecurityKeyCommand(player, key);
            return true;
        }
        else
        {
            handler->PSendSysMessage("PlayerbotMgr instance not found.");
            return false;
        }
    }

    static bool HandleLinkAccountCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
            return false;

        char* accountName = strtok((char*)args, " ");
        char* key = strtok(nullptr, " ");

        if (!accountName || !key)
        {
            handler->PSendSysMessage("Usage: .playerbots account link <accountName> <securityKey>");
            return false;
        }

        Player* player = handler->GetSession()->GetPlayer();

        PlayerbotMgr* mgr = PlayerbotsMgr::instance().GetPlayerbotMgr(player);
        if (mgr)
        {
            mgr->HandleLinkAccountCommand(player, accountName, key);
            return true;
        }
        else
        {
            handler->PSendSysMessage("PlayerbotMgr instance not found.");
            return false;
        }
    }

    static bool HandleViewLinkedAccountsCommand(ChatHandler* handler, char const* /*args*/)
    {
        Player* player = handler->GetSession()->GetPlayer();

        PlayerbotMgr* mgr = PlayerbotsMgr::instance().GetPlayerbotMgr(player);
        if (mgr)
        {
            mgr->HandleViewLinkedAccountsCommand(player);
            return true;
        }
        else
        {
            handler->PSendSysMessage("PlayerbotMgr instance not found.");
            return false;
        }
    }

    static bool HandleUnlinkAccountCommand(ChatHandler* handler, char const* args)
    {
        if (!args || !*args)
            return false;

        char* accountName = strtok((char*)args, " ");
        if (!accountName)
        {
            handler->PSendSysMessage("Usage: .playerbots account unlink <accountName>");
            return false;
        }

        Player* player = handler->GetSession()->GetPlayer();

        PlayerbotMgr* mgr = PlayerbotsMgr::instance().GetPlayerbotMgr(player);
        if (mgr)
        {
            mgr->HandleUnlinkAccountCommand(player, accountName);
            return true;
        }
        else
        {
            handler->PSendSysMessage("PlayerbotMgr instance not found.");
            return false;
        }
    }
};

void AddPlayerbotsCommandscripts() { new playerbots_commandscript(); }
