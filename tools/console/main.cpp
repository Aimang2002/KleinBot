// kleinbot_console --config <配置文件> --db <自己的数据库>
// 在命令行里和她一对一说话：只装模型、会话、记忆、工具表和对话核心，不接 QQ，见 README.md。
#include "Bootstrap/LiveSettings.h"
#include "Bootstrap/RuntimeSettings.h"
#include "ChatService/ChatService.h"
#include "Configuration/ConfigLoader.h"
#include "Console/ConsolePlatform.h"
#include "Log/Log.h"
#include "Memory/MemoryService.h"
#include "ModelApiCaller/Dock.hpp"
#include "Persistence/ConversationStore.h"
#include "Platform/DirectConversation.h"
#include "Port/ParticipantNumber.h"
#include "Tool/GetTimeTool.h"
#include "Tool/RecallConversationTool.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"

#include <curl/curl.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>

namespace
{
namespace fs = std::filesystem;

std::atomic<bool> running{true};
int emptyInput = -1;

// 正在等输入的那次读取不会因为 running 变假就返回，所以把标准输入换成空设备，让它读到结尾。
// 第二次收到信号就不等了
void stopTalking(int signal)
{
    if (!running.exchange(false))
        std::_Exit(128 + signal);
    dup2(emptyInput, STDIN_FILENO);
}

struct Arguments
{
    std::string config;
    std::string database;
};

std::optional<Arguments> parseArguments(int argc, char **argv)
{
    Arguments arguments;
    for (int index = 1; index + 1 < argc; index += 2)
    {
        const std::string name = argv[index];
        if (name == "--config")
            arguments.config = argv[index + 1];
        else if (name == "--db")
            arguments.database = argv[index + 1];
        else
            return std::nullopt;
    }
    if (argc != 5 || arguments.config.empty() || arguments.database.empty())
        return std::nullopt;
    return arguments;
}

// 两个路径是不是同一个文件；还不存在的文件按写法比
bool sameFile(const fs::path &left, const fs::path &right)
{
    std::error_code ignored;
    return fs::equivalent(left, right, ignored) ||
           fs::weakly_canonical(left, ignored) == fs::weakly_canonical(right, ignored);
}

// 从这里起，日志都进文件，标准输出只留对话。日志散在 cout 与 cerr 两处，核心里也有直接写 cout 的，
// 所以在流这一层改道；经 stderr 走是因为它能被几个线程同时写
bool sendLogsTo(const fs::path &file)
{
    if (std::freopen(file.c_str(), "a", stderr) == nullptr)
        return false;
    std::cout.rdbuf(std::cerr.rdbuf());
    return true;
}
} // namespace

int main(int argc, char **argv)
{
    const std::optional<Arguments> arguments = parseArguments(argc, argv);
    if (!arguments)
    {
        std::cerr << "用法：kleinbot_console --config <配置文件> --db <自己的数据库>\n"
                     "两样都要给。数据库不要用机器人正在用的那个，换一个新文件。" << std::endl;
        return 2;
    }

    const ConfigLoadResult loaded = ConfigLoader().loadFile(arguments->config);
    if (!loaded.canStart())
    {
        for (const ConfigDiagnostic &diagnostic : loaded.diagnostics)
            if (diagnostic.severity == ConfigSeverity::Fatal)
                std::cerr << "配置有问题：" << diagnostic.path << " - " << diagnostic.message << std::endl;
        return 1;
    }
    const RuntimeSettings settings = buildRuntimeSettings(*loaded.config);

    // 配置里的相对路径按机器人的工作目录算，通常就是配置文件所在的目录；万一是从别处启动的，
    // 当前目录也比一遍
    const fs::path deployment = fs::absolute(arguments->config).parent_path();
    const fs::path database = fs::absolute(arguments->database);
    const fs::path botDatabase = settings.storage.conversationDatabase;
    if (sameFile(database, deployment / botDatabase) || sameFile(database, fs::absolute(botDatabase)))
    {
        std::cerr << "这是配置里机器人自己的数据库，不能用。请换一个新文件。" << std::endl;
        return 1;
    }

    // Log 固定往当前目录的 logs/ 写。换到自己的数据库旁边，免得写进机器人的日志
    std::error_code failed;
    fs::create_directories(database.parent_path() / "logs", failed);
    if (!failed)
        fs::current_path(database.parent_path(), failed);
    if (failed)
    {
        std::cerr << "用不了数据库所在的目录：" << failed.message() << std::endl;
        return 1;
    }
    const fs::path logFile = database.parent_path() / "logs" / "console.log";
    std::cerr << "输入一行就是说一句，Ctrl+D 或 Ctrl+C 结束。日志在 " << logFile.string() << std::endl;

    std::ostream conversation(std::cout.rdbuf());
    if (!sendLogsTo(logFile))
    {
        conversation << "打不开日志文件：" << logFile.string() << std::endl;
        return 1;
    }

    // libcurl 的全局初始化要在只有一个线程时做，所以放在第一条日志（会起日志线程）之前
    emptyInput = open("/dev/null", O_RDONLY);
    if (emptyInput < 0 || curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK)
    {
        conversation << "启动失败：系统资源不可用" << std::endl;
        return 1;
    }
    std::signal(SIGINT, stopTalking);
    std::signal(SIGTERM, stopTalking);

    const LiveSettings live(settings);
    const ModelRegistry models((deployment / kModelRegistryPath).string());
    Dock dock(live.dock, &running);
    ConversationStore conversations(database.string());
    const DefaultPersona defaultPersona((deployment / "source/soul.md").string(), live.bot);
    UserSessionService sessions(models, conversations, live.bot, live.chat, defaultPersona);
    MemoryService memory(database.string(), conversations, dock, models, live.memory);
    sessions.setMemoryService(&memory);

    ConsolePlatform console(std::cin, conversation, running);
    ToolRegistry tools;
    tools.registerTool(std::make_unique<GetTimeTool>());
    tools.registerTool(std::make_unique<RecallConversationTool>(memory));
    tools.registerTools(console.tools());

    // 配置里的管理员是 QQ 上的人，和命令行这个人是不是同一个没有确认过，所以这里当作没有管理员
    constexpr std::uint64_t noManager = 0;
    ChatService chat(dock, sessions, models, tools, memory, live.chat, noManager);
    DirectConversation direct(console, chat, [](const Participant &) { return kFirstIssuedNumber; });

    console.run(direct);

    running.store(false);
    memory.shutdown();
    Log::getInstance().shutdown();
    return 0;
}
