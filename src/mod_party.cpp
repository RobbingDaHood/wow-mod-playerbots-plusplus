#include "Chat.h"
#include "Config.h"
#include "Log.h"
#include "Player.h"
#include "PlayerbotMgr.h"
#include "Playerbots.h"
#include "ScriptMgr.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
constexpr uint32 DEFAULT_PARTY_SIZE = 5;

struct PartyBotDefinition
{
    std::string className;
    std::vector<std::string> commands;
};

using PartyTemplate = std::vector<PartyBotDefinition>;

std::string Trim(std::string value)
{
    auto const first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};

    auto const last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string Lowercase(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
        [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return value;
}

std::vector<std::string> SplitCommands(std::string const& value, std::string const& separator)
{
    std::vector<std::string> commands;
    size_t start = 0;

    while (start <= value.size())
    {
        size_t end = value.find(separator, start);
        if (end == std::string::npos)
            end = value.size();

        std::string command = Trim(value.substr(start, end - start));
        if (!command.empty())
            commands.push_back(std::move(command));

        if (end == value.size())
            break;

        start = end + separator.size();
    }

    return commands;
}

bool IsSupportedClass(std::string const& className)
{
    static std::set<std::string> const supportedClasses =
    {
        "warrior",
        "paladin",
        "hunter",
        "rogue",
        "priest",
        "shaman",
        "mage",
        "warlock",
        "druid",
        "dk"
    };

    return supportedClasses.contains(className);
}

bool ParseBotDefinitionKey(std::string const& key, std::string const& prefix, uint32& index)
{
    if (key.compare(0, prefix.size(), prefix) != 0)
        return false;

    size_t position = prefix.size();
    if (position == key.size() || !std::isdigit(static_cast<unsigned char>(key[position])))
        return false;

    uint64 value = 0;
    while (position < key.size() && std::isdigit(static_cast<unsigned char>(key[position])))
    {
        uint64 const digit = key[position] - '0';
        if (value > (std::numeric_limits<uint32>::max() - digit) / 10)
            return false;
        value = value * 10 + digit;
        ++position;
    }

    if (value == 0 || (key.compare(position, 6, ".Class") != 0 &&
                       key.compare(position, 8, ".Commands") != 0))
        return false;

    index = static_cast<uint32>(value);
    return true;
}

struct PartyConfiguration
{
    bool enabled = true;
    uint32 actionDelayMs = 250;
    uint32 botLoginTimeoutMs = 30000;
    std::string whisperSeparator = "||";
    std::map<std::string, PartyTemplate> parties;
    bool valid = false;

    void Load()
    {
        parties.clear();
        enabled = sConfigMgr->GetOption<bool>("Party.Enabled", true);
        actionDelayMs = sConfigMgr->GetOption<uint32>("Party.ActionDelayMs", 250);
        botLoginTimeoutMs = sConfigMgr->GetOption<uint32>("Party.BotLoginTimeoutMs", 30000);
        whisperSeparator = sConfigMgr->GetOption<std::string>("Party.WhisperSeparator", "||");
        valid = true;

        if (whisperSeparator.empty())
        {
            LOG_ERROR("mod-party", "Party.WhisperSeparator cannot be empty.");
            valid = false;
            whisperSeparator = "||";
        }

        for (std::string const& role : { "tank", "healer", "dps" })
        {
            PartyTemplate party;
            std::string const prefix = "Party." + role + ".Bot";
            std::set<uint32> botIndices;
            for (std::string const& key : sConfigMgr->GetKeysByString(prefix))
            {
                uint32 index = 0;
                if (ParseBotDefinitionKey(key, prefix, index))
                    botIndices.insert(index);
            }

            if (botIndices.empty())
            {
                LOG_ERROR("mod-party", "No bot definitions found for {}.", role);
                valid = false;
            }

            uint32 expectedIndex = 1;
            for (uint32 index : botIndices)
            {
                if (index != expectedIndex)
                {
                    LOG_ERROR("mod-party", "Bot definitions for {} must be numbered consecutively from Bot1.", role);
                    valid = false;
                    break;
                }
                ++expectedIndex;
            }

            for (uint32 index : botIndices)
            {
                std::string const botPrefix = prefix + std::to_string(index);
                std::string className = Lowercase(Trim(
                    sConfigMgr->GetOption<std::string>(botPrefix + ".Class", "")));

                if (!IsSupportedClass(className))
                {
                    LOG_ERROR("mod-party", "Invalid or missing class for {}.Class: '{}'.",
                        botPrefix, className);
                    valid = false;
                }

                PartyBotDefinition definition;
                definition.className = std::move(className);
                definition.commands = SplitCommands(
                    sConfigMgr->GetOption<std::string>(botPrefix + ".Commands", ""),
                    whisperSeparator);
                party.push_back(std::move(definition));
            }

            parties.emplace(role, std::move(party));
        }
    }
};

struct PartyBuild
{
    enum class Stage
    {
        AddBot,
        WaitForBot,
        WhisperCommands
    };

    ObjectGuid masterGuid;
    PartyTemplate party;
    uint32 requestedBotCount = 0;
    std::set<ObjectGuid> existingBotGuids;
    ObjectGuid currentBotGuid;
    size_t botIndex = 0;
    size_t commandIndex = 0;
    uint32 actionDelayRemainingMs = 0;
    uint32 botLoginElapsedMs = 0;
    Stage stage = Stage::AddBot;
};

class PartyManager
{
public:
    static PartyManager& Instance()
    {
        static PartyManager instance;
        return instance;
    }

    void LoadConfiguration()
    {
        configuration.Load();
        builds.clear();
    }

    bool Start(Player* master, std::string const& role, uint32 requestedPartySize)
    {
        if (!configuration.enabled)
        {
            ChatHandler(master->GetSession()).SendSysMessage("Party command is disabled.");
            return true;
        }

        if (!configuration.valid)
        {
            ChatHandler(master->GetSession()).SendSysMessage("Party configuration is invalid. Check the server log.");
            return true;
        }

        if (builds.contains(master->GetGUID()))
        {
            ChatHandler(master->GetSession()).SendSysMessage("A party is already being created for you.");
            return true;
        }

        auto const party = configuration.parties.find(role);
        if (party == configuration.parties.end())
        {
            ChatHandler(master->GetSession()).SendSysMessage("Unknown role. Use tank, healer or dps.");
            return true;
        }

        uint32 const maximumPartySize = static_cast<uint32>(party->second.size()) + 1;
        if (requestedPartySize < 1)
        {
            ChatHandler(master->GetSession()).SendSysMessage(
                "Party size must be at least 1.");
            return true;
        }

        if (requestedPartySize > maximumPartySize)
        {
            ChatHandler(master->GetSession()).PSendSysMessage(
                "Maximum party size for {} is {}.", role, maximumPartySize);
            return true;
        }

        if (requestedPartySize == 1)
            return true;

        PartyBuild build;
        build.masterGuid = master->GetGUID();
        build.party = party->second;
        build.requestedBotCount = requestedPartySize - 1;
        builds.emplace(build.masterGuid, std::move(build));

        ChatHandler(master->GetSession()).PSendSysMessage(
            "Creating a {}-character {} party. Bots will be added and configured one at a time.",
            requestedPartySize, role);
        return true;
    }

    void Update(uint32 diff)
    {
        for (auto iterator = builds.begin(); iterator != builds.end();)
        {
            if (AdvanceBuild(iterator->second, diff))
                iterator = builds.erase(iterator);
            else
                ++iterator;
        }
    }

private:
    bool AdvanceBuild(PartyBuild& build, uint32 diff)
    {
        Player* master = ObjectAccessor::FindPlayer(build.masterGuid);
        if (!master || !master->IsInWorld())
            return true;

        if (build.actionDelayRemainingMs > diff)
        {
            build.actionDelayRemainingMs -= diff;
            return false;
        }

        build.actionDelayRemainingMs = 0;

        PlayerbotMgr* playerbotMgr = GET_PLAYERBOT_MGR(master);
        if (!playerbotMgr)
        {
            FailBuild(master, "the playerbot manager is unavailable");
            return true;
        }

        switch (build.stage)
        {
            case PartyBuild::Stage::AddBot:
                return AddBot(master, playerbotMgr, build);
            case PartyBuild::Stage::WaitForBot:
                return WaitForBot(master, playerbotMgr, build, diff);
            case PartyBuild::Stage::WhisperCommands:
                return WhisperCommand(master, playerbotMgr, build);
        }

        FailBuild(master, "the party builder entered an invalid state");
        return true;
    }

    bool AddBot(Player* master, PlayerbotMgr* playerbotMgr, PartyBuild& build)
    {
        build.existingBotGuids.clear();
        for (auto iterator = playerbotMgr->GetPlayerBotsBegin();
             iterator != playerbotMgr->GetPlayerBotsEnd(); ++iterator)
        {
            build.existingBotGuids.insert(iterator->first);
        }

        std::string command = ".playerbots bot addclass " + build.party[build.botIndex].className;
        if (!ChatHandler(master->GetSession()).ParseCommands(command))
        {
            FailBuild(master, "the addclass command was rejected");
            return true;
        }

        build.botLoginElapsedMs = 0;
        build.stage = PartyBuild::Stage::WaitForBot;
        return false;
    }

    bool WaitForBot(Player* master, PlayerbotMgr* playerbotMgr, PartyBuild& build, uint32 diff)
    {
        build.botLoginElapsedMs += diff;

        for (auto iterator = playerbotMgr->GetPlayerBotsBegin();
             iterator != playerbotMgr->GetPlayerBotsEnd(); ++iterator)
        {
            if (build.existingBotGuids.contains(iterator->first) || !iterator->second ||
                !iterator->second->IsInWorld())
                continue;

            build.currentBotGuid = iterator->first;
            build.commandIndex = 0;
            build.stage = PartyBuild::Stage::WhisperCommands;
            build.actionDelayRemainingMs = configuration.actionDelayMs;
            return false;
        }

        if (build.botLoginElapsedMs >= configuration.botLoginTimeoutMs)
        {
            FailBuild(master, "a bot did not finish logging in before the timeout");
            return true;
        }

        return false;
    }

    bool WhisperCommand(Player* master, PlayerbotMgr* playerbotMgr, PartyBuild& build)
    {
        Player* bot = playerbotMgr->GetPlayerBot(build.currentBotGuid);
        if (!bot || !bot->IsInWorld())
        {
            FailBuild(master, "the newly added bot left the world before configuration completed");
            return true;
        }

        PartyBotDefinition const& definition = build.party[build.botIndex];
        if (build.commandIndex < definition.commands.size())
        {
            Language language = master->GetTeamId() == TEAM_ALLIANCE ? LANG_COMMON : LANG_ORCISH;
            master->Whisper(definition.commands[build.commandIndex], language, bot);
            ++build.commandIndex;
            build.actionDelayRemainingMs = configuration.actionDelayMs;
            return false;
        }

        ++build.botIndex;
        if (build.botIndex >= build.requestedBotCount)
        {
            ChatHandler(master->GetSession()).SendSysMessage("Party creation completed.");
            return true;
        }

        build.stage = PartyBuild::Stage::AddBot;
        build.actionDelayRemainingMs = configuration.actionDelayMs;
        return false;
    }

    void FailBuild(Player* master, std::string_view reason)
    {
        ChatHandler(master->GetSession()).PSendSysMessage("Party creation stopped: {}", reason);
    }

    PartyConfiguration configuration;
    std::map<ObjectGuid, PartyBuild> builds;
};

class party_commands : public CommandScript
{
public:
    party_commands() : CommandScript("party_commands") {}

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
            {
                "party",
                HandlePartyCommand,
                SEC_PLAYER,
                Console::No
            }
        };

        return commandTable;
    }

    static bool HandlePartyCommand(ChatHandler* handler, char const* args)
    {
        Player* player = handler->GetSession()->GetPlayer();
        std::istringstream arguments(args ? args : "");
        std::string role;
        std::string sizeText;
        std::string extraArgument;

        if (!(arguments >> role) || (arguments >> sizeText && arguments >> extraArgument))
        {
            handler->SendSysMessage("Usage: .party tank|healer|dps [party size]");
            return true;
        }

        uint32 partySize = DEFAULT_PARTY_SIZE;
        if (!sizeText.empty())
        {
            if (!std::all_of(sizeText.begin(), sizeText.end(),
                [](unsigned char character) { return std::isdigit(character); }))
            {
                handler->SendSysMessage("Party size must be a positive whole number.");
                return true;
            }

            uint64 parsedSize = 0;
            for (char character : sizeText)
            {
                uint64 const digit = character - '0';
                if (parsedSize > (std::numeric_limits<uint32>::max() - digit) / 10)
                {
                    handler->SendSysMessage("Party size is too large.");
                    return true;
                }
                parsedSize = parsedSize * 10 + digit;
            }
            partySize = static_cast<uint32>(parsedSize);
        }

        return PartyManager::Instance().Start(player, Lowercase(Trim(role)), partySize);
    }
};

class party_world_script : public WorldScript
{
public:
    party_world_script() : WorldScript("party_world_script",
        { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_UPDATE }) {}

    void OnAfterConfigLoad(bool /*reload*/) override
    {
        PartyManager::Instance().LoadConfiguration();
    }

    void OnUpdate(uint32 diff) override
    {
        PartyManager::Instance().Update(diff);
    }
};
}

void Addmod_partyScripts()
{
    new party_commands();
    new party_world_script();
}
