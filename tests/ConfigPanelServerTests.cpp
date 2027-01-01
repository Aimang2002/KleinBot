#include <gtest/gtest.h>

#include "../Library/nlohmann/json.hpp"

using json = nlohmann::json;

#include "Action/ModelUsageAction.h"
#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/LearningReport.h"
#include "Bootstrap/ConfigReloader.h"
#include "Bootstrap/ConfigRules.h"
#include "Bootstrap/ConfigSnapshotStore.h"
#include "Bootstrap/LiveSettings.h"
#include "Configuration/ConfigLoader.h"
#include "Configuration/ConfigWriter.h"
#include "ModelRegistry/ModelRegistry.h"
#include "Network/OneBotApiChannel.h"
#include "Perception/GroupListService.h"
#include "Protocol/OneBot/OneBotJoinedGroups.h"
#include "Persistence/ConversationStore.h"
#include "Persistence/ModelUsageStore.h"
#include "Persistence/SqliteConnection.h"
#include "Persistence/SqliteStatement.h"
#include "UserSession/DefaultPersona.h"
#include "UserSession/UserSessionService.h"
#include "WebUI/ConfigPanelServer.h"
#include "Version/VersionInfo.h"
#include "utils/LocalDate.h"
#include "LegacyKnowledgeSeed.h"
#include "../Library/httplib/httplib.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <sstream>
#include <set>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <stdlib.h>
#endif

namespace
{
// 客户端模式（reverse_websocket）的 access_token 用 from_env 形态，配合夹具里设置的环境变量，
// 覆盖“掩码往返后 from_env 结构不被压扁”的关键路径；注册表路径已钉死为
// kModelRegistryPath（相对工作目录），夹具 chdir 进临时目录隔离
const char *panelConfig = R"({
    "schema_version": 1,
    "bot": {"id": 10001, "manager_id": 10002, "name": "Klein"},
    "chat": {"default_model": "test-model"},
    "models": {},
    "web_search": {
        "enabled": false,
        "api_key": {"literal": "sk-panel-plain-secret"}
    },
    "communication": {
        "protocol": {"type": "onebot"},
        "active_transport": "local",
        "transports": {
            "local": {
                "type": "reverse_websocket",
                "bind": "127.0.0.1",
                "port": 8600,
                "access_token": {"from_env": "KLEIN_PANEL_TEST_TOKEN"}
            }
        }
    }
})";

void setEnvironmentVariable(const char *name, const char *value)
{
#if defined(_WIN32)
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

class PanelServerFixture : public ::testing::Test
{
protected:
    void SetUp() override
    {
        setEnvironmentVariable("KLEIN_PANEL_TEST_TOKEN", "onebot-token");
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        originalCwd = std::filesystem::current_path();
        dir = std::filesystem::temp_directory_path() /
              ("kleinbot-panel-" + std::to_string(suffix));
        std::filesystem::create_directories(dir / "source" / "Model");
        configPath = dir / "config.json";
        registryPath = dir / "source" / "Model" / "ModelsName.json";

        writeFile(panelConfig);

        // GET / 从工作目录现读 panel.html：夹具 chdir 后要在临时目录里备一份
        std::error_code copyError;
        std::filesystem::copy_file(originalCwd / "panel.html", dir / "panel.html",
                                   std::filesystem::copy_options::overwrite_existing,
                                   copyError);
        ASSERT_FALSE(copyError) << "panel.html 未同步到测试工作目录";

        // 注册表路径钉死且相对工作目录：整个用例在临时目录里运行
        std::filesystem::current_path(dir);
        registry = std::make_unique<ModelRegistry>(std::string(kModelRegistryPath));

        ConfigLoader loader;
        const ConfigLoadResult initial = loader.loadText(panelConfig);
        ASSERT_TRUE(initial.canStart());
        store = std::make_unique<ConfigSnapshotStore>(configPath.string(), initial.config);
        live = std::make_unique<LiveSettings>(store->current()->runtime);
        reloader = std::make_unique<ConfigReloader>(*store, *live);
        persona = std::make_unique<DefaultPersona>("source/soul.md", live->bot);

        settings.accessToken = "panel-token";
        settings.bind = "127.0.0.1";
        settings.port = 0;

        server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader,
                                                *registry, *persona, groupsService);
        port = server->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port, 0);
        serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });
    }

    std::unique_ptr<ModelRegistry> registry;
    std::unique_ptr<ConfigSnapshotStore> store;
    std::unique_ptr<LiveSettings> live;
    std::unique_ptr<ConfigReloader> reloader;
    std::unique_ptr<DefaultPersona> persona;

    void TearDown() override
    {
        if (server != nullptr)
            server->stop();
        if (serverThread != nullptr)
            serverThread->join();
        std::filesystem::current_path(originalCwd);
        std::error_code error;
        std::filesystem::remove_all(dir, error);
    }

    httplib::Headers authHeaders(const std::string &token = "panel-token") const
    {
        return {{"Authorization", "Bearer " + token}};
    }

    void writeFile(const std::string &content) const
    {
        std::ofstream output(configPath);
        output << content;
    }

    std::string readFile() const
    {
        std::ifstream input(configPath);
        std::ostringstream buffer;
        buffer << input.rdbuf();
        return buffer.str();
    }

    std::string readRegistry() const
    {
        std::ifstream input(registryPath);
        std::ostringstream buffer;
        buffer << input.rdbuf();
        return buffer.str();
    }

    std::filesystem::path dir;
    std::filesystem::path originalCwd;
    std::filesystem::path configPath;
    std::filesystem::path registryPath;
    WebUiSettings settings;
    std::unique_ptr<httplib::Server> server;
    std::unique_ptr<std::thread> serverThread;
    int port = 0;
    GroupListService *groupsService = nullptr;  // 默认空：/api/groups 返回空列表
    std::unique_ptr<GroupListService> groupsOwner;
};
}

TEST_F(PanelServerFixture, GetConfigRejectsMissingOrWrongToken)
{
    {
        httplib::Client client("127.0.0.1", port);
        const auto result = client.Get("/api/config");
        ASSERT_TRUE(result != nullptr);
        EXPECT_EQ(result->status, 401);
    }
    {
        httplib::Client client("127.0.0.1", port);
        const auto result = client.Get("/api/config", authHeaders("wrong-token"));
        ASSERT_TRUE(result != nullptr);
        EXPECT_EQ(result->status, 401);
    }
}

TEST_F(PanelServerFixture, GetConfigMasksSecretValues)
{
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200);
    EXPECT_EQ(result->body.find("sk-panel-plain-secret"), std::string::npos);
    EXPECT_NE(result->body.find(kConfigMaskedSentinel), std::string::npos);

    const nlohmann::json body = nlohmann::json::parse(result->body);
    EXPECT_EQ(body["bot"]["name"], "Klein");
    EXPECT_EQ(body["communication"]["transports"]["local"]["access_token"],
              kConfigMaskedSentinel);
}

TEST_F(PanelServerFixture, PostSentinelRoundtripWritesFileAndReloadsStore)
{
    {
        httplib::Client client("127.0.0.1", port);
        const auto fetched = client.Get("/api/config", authHeaders());
        ASSERT_TRUE(fetched != nullptr);
        ASSERT_EQ(fetched->status, 200);

        nlohmann::json candidate = nlohmann::json::parse(fetched->body);
        candidate["bot"]["name"] = "Alice";
        const auto posted = client.Post("/api/config", authHeaders(),
                                        candidate.dump(), "application/json");
        ASSERT_TRUE(posted != nullptr);
        ASSERT_EQ(posted->status, 200);

        const nlohmann::json body = nlohmann::json::parse(posted->body);
        EXPECT_TRUE(body["reloadSuccess"].get<bool>());
        // bot.name 自配置实时生效 L2.d 起重载即生效
        EXPECT_EQ(body["counts"]["dynamic"], 1);
        EXPECT_EQ(body["counts"]["restart"], 0);
        bool foundBotName = false;
        for (const auto &change : body["diff"])
        {
            if (change["path"] == "bot.name")
                foundBotName = true;
        }
        EXPECT_TRUE(foundBotName);
    }

    const nlohmann::json written = nlohmann::json::parse(readFile());
    EXPECT_EQ(written["bot"]["name"], "Alice");
    EXPECT_EQ(written["web_search"]["api_key"],
              nlohmann::json::parse(R"({"literal": "sk-panel-plain-secret"})"));
    EXPECT_EQ(written["communication"]["transports"]["local"]["access_token"],
              nlohmann::json::parse(R"({"from_env": "KLEIN_PANEL_TEST_TOKEN"})"));
    EXPECT_EQ(store->current()->schema->bot.name, "Alice");
}

// bot.aliases 字符串经面板 GET→POST 往返原样落盘、进快照，分级为 Dynamic（配置实时生效 L2.d 起）
TEST_F(PanelServerFixture, PostBotAliasesRoundtripKeepsStringAndClassifiesDynamic)
{
    httplib::Client client("127.0.0.1", port);
    {
        const auto fetched = client.Get("/api/config", authHeaders());
        ASSERT_TRUE(fetched != nullptr);
        ASSERT_EQ(fetched->status, 200);

        nlohmann::json candidate = nlohmann::json::parse(fetched->body);
        candidate["bot"]["aliases"] = "克莱茵";
        const auto posted = client.Post("/api/config", authHeaders(),
                                        candidate.dump(), "application/json");
        ASSERT_TRUE(posted != nullptr);
        ASSERT_EQ(posted->status, 200);

        const nlohmann::json body = nlohmann::json::parse(posted->body);
        EXPECT_TRUE(body["reloadSuccess"].get<bool>());
        bool foundAliases = false;
        for (const auto &change : body["diff"])
        {
            if (change["path"] == "bot.aliases")
                foundAliases = true;
        }
        EXPECT_TRUE(foundAliases);
        EXPECT_EQ(body["counts"]["dynamic"], 1);
        EXPECT_EQ(body["counts"]["restart"], 0);
    }

    const nlohmann::json written = nlohmann::json::parse(readFile());
    EXPECT_EQ(written["bot"]["aliases"], "克莱茵");
    EXPECT_EQ(store->current()->schema->bot.aliases, "克莱茵");

    // 再取一次：字符串原样回给面板（不被掩码）
    const auto again = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(again != nullptr);
    ASSERT_EQ(again->status, 200);
    EXPECT_EQ(nlohmann::json::parse(again->body)["bot"]["aliases"], "克莱茵");
}

// 写回严格（2026-11-08 缺陷）：bot.aliases 被写成 null 或旧数组形态时加载器只告警（丢弃/取第一项），
// 面板写回必须 422 拒绝、诊断定位到 bot.aliases，磁盘与快照保持原字符串
namespace
{
void expectAliasesCandidateRejected(httplib::Client &client, const httplib::Headers &headers,
                                    const nlohmann::json &badAliases,
                                    const std::function<std::string()> &readFile,
                                    ConfigSnapshotStore &store)
{
    const auto fetched = client.Get("/api/config", headers);
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json valid = nlohmann::json::parse(fetched->body);
    valid["bot"]["aliases"] = "克莱茵";
    const auto seeded = client.Post("/api/config", headers, valid.dump(), "application/json");
    ASSERT_TRUE(seeded != nullptr);
    ASSERT_EQ(seeded->status, 200);
    const std::string before = readFile();

    nlohmann::json candidate = valid;
    candidate["bot"]["aliases"] = badAliases;
    const auto posted = client.Post("/api/config", headers, candidate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);
    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool foundAliases = false;
    for (const auto &diagnostic : body["diagnostics"])
    {
        if (diagnostic["path"] == "bot.aliases")
            foundAliases = true;
    }
    EXPECT_TRUE(foundAliases) << body.dump();

    EXPECT_EQ(readFile(), before);
    EXPECT_EQ(nlohmann::json::parse(readFile())["bot"]["aliases"], "克莱茵");
    EXPECT_EQ(store.current()->schema->bot.aliases, "克莱茵");
}
}

TEST_F(PanelServerFixture, PostNullAliasesIsRejectedAndKeepsString)
{
    httplib::Client client("127.0.0.1", port);
    expectAliasesCandidateRejected(client, authHeaders(), nlohmann::json(nullptr),
                                   [this]() { return readFile(); }, *store);
}

TEST_F(PanelServerFixture, PostArrayAliasesIsRejectedAndKeepsString)
{
    httplib::Client client("127.0.0.1", port);
    expectAliasesCandidateRejected(client, authHeaders(), nlohmann::json::array({"klein"}),
                                   [this]() { return readFile(); }, *store);
}

// R1 affect 三键经面板 GET→POST 往返落盘、进快照（四个键自配置实时生效 L1.f / L2.c 起都是
// dynamic，enforce 的应用见 PostLiveSwitchesReportsDynamicAndAppliesToLiveValues）
TEST_F(PanelServerFixture, PostAffectDecisionKeysRoundtripClassifiesRestart)
{
    httplib::Client client("127.0.0.1", port);
    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);

    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    candidate["affect"]["enabled"] = true;
    candidate["affect"]["policy"] = "judge";
    candidate["affect"]["enforce"] = false;
    candidate["affect"]["judge_model"] = "judge-model";
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);
    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["reloadSuccess"].get<bool>());
    std::set<std::string> paths;
    for (const auto &change : body["diff"])
        paths.insert(change["path"].get<std::string>());
    EXPECT_TRUE(paths.count("affect.policy"));
    EXPECT_TRUE(paths.count("affect.judge_model"));

    const nlohmann::json written = nlohmann::json::parse(readFile());
    EXPECT_EQ(written["affect"]["policy"], "judge");
    EXPECT_EQ(written["affect"]["enforce"], false);
    EXPECT_EQ(written["affect"]["judge_model"], "judge-model");
    EXPECT_EQ(store->current()->schema->affect.policy, "judge");
    EXPECT_EQ(store->current()->schema->affect.judgeModel, "judge-model");
}

// 配置实时生效 L1.f：面板保存群聊开关、affect.enforce、瞥视预算，三项都按 dynamic 返回，
// 并经注入的重载入口（产品规则表）换进活值。affect、glance 在页面上不展示，接口照常接收
TEST_F(PanelServerFixture, PostLiveSwitchesReportsDynamicAndAppliesToLiveValues)
{
    httplib::Client client("127.0.0.1", port);
    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    candidate["bot"]["group_chat_enabled"] = false;
    candidate["affect"]["enforce"] = true;
    candidate["glance"]["per_group_per_minute"] = 12;
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["reloadSuccess"].get<bool>());
    std::map<std::string, std::string> impacts;
    for (const auto &change : body["diff"])
        impacts[change["path"].get<std::string>()] = change["impact"].get<std::string>();
    EXPECT_EQ(impacts, (std::map<std::string, std::string>{{"affect.enforce", "dynamic"},
                                                           {"bot.group_chat_enabled", "dynamic"},
                                                           {"glance.per_group_per_minute", "dynamic"}}));
    EXPECT_EQ(body["counts"]["dynamic"], 3);
    EXPECT_EQ(body["counts"]["restart"], 0);
    EXPECT_FALSE(live->message.get()->groupChatEnabled);
    EXPECT_TRUE(live->affect.get()->enforce);
    EXPECT_EQ(live->glance.get()->perGroupPerMinute, 12);
}

// chat.top_p 已删除（2026-11-15）：文件里还留着它时，面板照常读、照常保存与重载，
// 写回结果里只有一条未知字段告警（不是 422）；别的键照常生效
TEST_F(PanelServerFixture, PostConfigWithLegacyTopPSavesAndWarns)
{
    nlohmann::json legacy = nlohmann::json::parse(panelConfig);
    legacy["chat"]["top_p"] = 0.9;
    writeFile(legacy.dump(4));

    httplib::Client client("127.0.0.1", port);
    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    ASSERT_TRUE(candidate["chat"].contains("top_p"));
    candidate["chat"]["temperature"] = 0.3;
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["reloadSuccess"].get<bool>());
    ASSERT_EQ(body["diff"].size(), 1U);
    EXPECT_EQ(body["diff"][0]["path"], "chat.temperature");
    EXPECT_EQ(body["diff"][0]["impact"], "dynamic");
    bool warned = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "chat.top_p" && warning["severity"] == "warning")
            warned = true;
    }
    EXPECT_TRUE(warned);
    for (const auto &diagnostic : body["diagnostics"])
    {
        EXPECT_NE(diagnostic["severity"], "error");
        EXPECT_NE(diagnostic["severity"], "fatal");
    }
    EXPECT_DOUBLE_EQ(live->chat.get()->temperature, 0.3);
}

TEST_F(PanelServerFixture, PostInvalidConfigReturns422AndKeepsFile)
{
    const std::string before = readFile();

    httplib::Client client("127.0.0.1", port);
    nlohmann::json candidate = nlohmann::json::parse(before);
    candidate["bot"].erase("id");
    const auto posted = client.Post("/api/config", authHeaders(),
                                    candidate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_FALSE(body["diagnostics"].empty());
    EXPECT_EQ(readFile(), before);
    EXPECT_EQ(store->current()->schema->bot.name, "Klein");
}

// 面板保存配置：新配置里的模型名引用对照当前注册表。注册表非空时，
// 硬引用 chat.default_model 指向不存在的模型 → 422，文件与当前快照都不变
TEST_F(PanelServerFixture, PostConfigRejectsUnregisteredDefaultModelWhenRegistryHasModels)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json registryDocument = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["test-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-test", "APIStandard": "OpenAI"}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(),
                                     registryDocument.dump(), "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);
    const std::string before = readFile();

    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    candidate["chat"]["default_model"] = "missing-default";
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool found = false;
    for (const auto &diagnostic : body["diagnostics"])
    {
        if (diagnostic["path"] == "chat.default_model" &&
            diagnostic["severity"] == "error" &&
            diagnostic["modelReference"].get<bool>() &&
            diagnostic["message"].get<std::string>().find("missing-default") != std::string::npos)
            found = true;
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(readFile(), before);
    EXPECT_EQ(store->current()->schema->chat.defaultModel, "test-model");
}

// 与保存注册表对称：只有本次改动了的硬引用才 Error。视觉模型原本就失效（配置没动它），
// 改温度这类无关保存照常通过，只带一条 warning——旧的失效引用不该挡住任何保存
TEST_F(PanelServerFixture, PostConfigUnrelatedSaveKeepsAlreadyBrokenVisionAsWarning)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json registryDocument = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["test-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-test", "APIStandard": "OpenAI"}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(),
                                     registryDocument.dump(), "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);

    // 磁盘配置里视觉是注册表形态，引用一个从未注册的模型
    nlohmann::json broken = nlohmann::json::parse(panelConfig);
    broken["models"] = nlohmann::json{{"vision", {{"model", "old-vision"}}}};
    writeFile(broken.dump(4));
    ASSERT_TRUE(store->reload().success);

    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    candidate["chat"]["temperature"] = 0.4;
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["reloadSuccess"].get<bool>());
    bool warned = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "models.vision.model")
        {
            EXPECT_EQ(warning["severity"], "warning");
            EXPECT_EQ(warning["category"], "dependency");
            EXPECT_TRUE(warning["modelReference"].get<bool>());
            EXPECT_NE(warning["message"].get<std::string>().find("本次保存前就已失效"),
                      std::string::npos);
            warned = true;
        }
    }
    EXPECT_TRUE(warned);
    EXPECT_DOUBLE_EQ(store->current()->schema->chat.temperature, 0.4);
}

// 掩码密钥候选：先 restoreMaskedSecrets 再检查引用，写盘仍保留原密钥。
// 配置里的默认模型故意指向未注册的名字：能让引用检查跑起来，说明检查看到的是恢复后的
// 配置而不是满是哨兵的候选；同时哨兵不应被误判成“残留”警告
TEST_F(PanelServerFixture, PostConfigWithMaskedSecretChecksRestoredConfiguration)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json registryDocument = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["test-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-test", "APIStandard": "OpenAI"}
        ]
    })");
    ASSERT_TRUE(client.Post("/api/models", authHeaders(), registryDocument.dump(),
                            "application/json") != nullptr);

    nlohmann::json broken = nlohmann::json::parse(panelConfig);
    broken["chat"]["default_model"] = "missing-default";
    writeFile(broken.dump(4));
    ASSERT_TRUE(store->reload().success);

    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    ASSERT_EQ(candidate["web_search"]["api_key"], kConfigMaskedSentinel);
    candidate["chat"]["temperature"] = 0.35;
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool sawReference = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "chat.default_model" &&
            warning["severity"] == "warning" &&
            warning["modelReference"].get<bool>())
            sawReference = true;
    }
    EXPECT_TRUE(sawReference) << "引用检查应跑在恢复后的配置上";

    const nlohmann::json written = nlohmann::json::parse(readFile());
    EXPECT_EQ(written["web_search"]["api_key"],
              nlohmann::json::parse(R"({"literal": "sk-panel-plain-secret"})"));
    EXPECT_DOUBLE_EQ(store->current()->schema->chat.temperature, 0.35);
}

// 候选本身校验不过（缺必填项）：跳过引用检查，交还 ConfigWriter 按原有路径返回诊断
TEST_F(PanelServerFixture, PostConfigInvalidCandidateKeepsWriterDiagnostics)
{
    httplib::Client client("127.0.0.1", port);
    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    // 同时埋一个“改坏了”的模型引用：候选本身不合格时不该抢在 writer 前面报
    candidate["chat"]["default_model"] = "missing-default";
    candidate["bot"].erase("id");
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool sawBotId = false;
    for (const auto &diagnostic : body["diagnostics"])
    {
        EXPECT_NE(diagnostic["path"], "chat.default_model")
            << "候选不合格时应交还 writer 的诊断";
        if (diagnostic["path"] == "bot.id")
            sawBotId = true;
    }
    EXPECT_TRUE(sawBotId);

    // Type 类诊断（加载器会丢弃/替换的值）同样由 writer 拒绝，面板按 path 标红
    nlohmann::json typeBroken = nlohmann::json::parse(fetched->body);
    typeBroken["chat"]["default_model"] = "missing-default";
    typeBroken["bot"]["aliases"] = nlohmann::json::array({"旧数组形态"});
    const auto postedType = client.Post("/api/config", authHeaders(), typeBroken.dump(),
                                        "application/json");
    ASSERT_TRUE(postedType != nullptr);
    EXPECT_EQ(postedType->status, 422);

    bool sawAliases = false;
    // 先存进具名变量：range-for 不会延长 parse(...) 这个临时对象的生命周期，
    // 直接遍历它的 ["diagnostics"] 会读到已销毁的对象（C++17 下未定义行为）
    const nlohmann::json typeBody = nlohmann::json::parse(postedType->body);
    for (const auto &diagnostic : typeBody["diagnostics"])
    {
        EXPECT_NE(diagnostic["path"], "chat.default_model")
            << "Type 诊断同样应交还 writer";
        if (diagnostic["path"] == "bot.aliases")
            sawAliases = true;
    }
    EXPECT_TRUE(sawAliases);
}

// 首次部署注册表一个模型都没有：只给 Warning，不拒绝保存
TEST_F(PanelServerFixture, PostConfigWarnsUnregisteredDefaultModelWhenRegistryEmpty)
{
    httplib::Client client("127.0.0.1", port);
    const auto fetched = client.Get("/api/config", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body);
    candidate["chat"]["default_model"] = "missing-default";
    const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["reloadSuccess"].get<bool>());
    bool warned = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "chat.default_model" &&
            warning["severity"] == "warning")
            warned = true;
    }
    EXPECT_TRUE(warned);
    EXPECT_EQ(store->current()->schema->chat.defaultModel, "missing-default");
}

// 面板保存走注入的“重载并应用”入口（ADR-023）：换一张带 applies 行的小表注入，
// 保存后对应活值被替换；返回给前端的字段不变，diff 与 counts 来自产品规则表
// （chat.temperature 自 L1.a 起接通实时生效，档位为 dynamic）
namespace
{
void applyChatForPanelTest(LiveSettings &live, const RuntimeSettings &next)
{
    live.chat.set(next.chat);
}

const ConfigRule kPanelApplyingRules[] = {
    {"chat.temperature", applies(applyChatForPanelTest),
     field<&SchemaConfig::chat, &ChatSchema::temperature>},
};
}

TEST_F(PanelServerFixture, PostConfigReloadsThroughInjectedReloader)
{
    ConfigReloader applying(*store, *live, ruleTable(kPanelApplyingRules));
    server->stop();
    serverThread->join();
    server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, applying,
                                            *registry, *persona, groupsService);
    port = server->bind_to_any_port("127.0.0.1");
    serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });

    const Live<ChatOptions>::Snapshot before = live->chat.get();
    {
        httplib::Client client("127.0.0.1", port);
        const auto fetched = client.Get("/api/config", authHeaders());
        ASSERT_TRUE(fetched != nullptr);
        ASSERT_EQ(fetched->status, 200);
        nlohmann::json candidate = nlohmann::json::parse(fetched->body);
        candidate["chat"]["temperature"] = 0.25;
        const auto posted = client.Post("/api/config", authHeaders(), candidate.dump(),
                                        "application/json");
        ASSERT_TRUE(posted != nullptr);
        ASSERT_EQ(posted->status, 200);

        const nlohmann::json body = nlohmann::json::parse(posted->body);
        EXPECT_TRUE(body["reloadSuccess"].get<bool>());
        ASSERT_EQ(body["diff"].size(), 1U);
        EXPECT_EQ(body["diff"][0]["path"], "chat.temperature");
        EXPECT_EQ(body["diff"][0]["impact"], "dynamic");
        EXPECT_EQ(body["counts"]["dynamic"], 1);
        EXPECT_EQ(body["counts"]["rebuild"], 0);
    }
    const Live<ChatOptions>::Snapshot after = live->chat.get();
    EXPECT_NE(after, before);
    EXPECT_DOUBLE_EQ(after->temperature, 0.25);
    EXPECT_DOUBLE_EQ(before->temperature, 1.0);

    // applying 在本用例结束时析构：先停掉引用它的服务器
    server->stop();
    serverThread->join();
    serverThread.reset();
    server.reset();
}

TEST_F(PanelServerFixture, RootServesPageFileWithoutAuth)
{
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/");
    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200) << "panel.html 未同步到测试工作目录";
    EXPECT_NE(result->body.find("<!DOCTYPE html>"), std::string::npos);
    EXPECT_NE(result->body.find("Klein"), std::string::npos);
    EXPECT_NE(result->get_header_value("Cache-Control").find("no-store"), std::string::npos);
    // 策略类配置节不进前端（用户定规 2026-11-08：后台不做精细化，affect/glance 只在
    // .config.json 手改）：登记为原样带回的 PASSTHROUGH_SECTIONS，不再有分区标签与字段元数据
    EXPECT_NE(result->body.find("PASSTHROUGH_SECTIONS = new Set([\"affect\", \"glance\"])"),
              std::string::npos);
    EXPECT_EQ(result->body.find("affect: \"心境与决策\""), std::string::npos);
    EXPECT_EQ(result->body.find("glance: \"群聊瞥视\""), std::string::npos);
    EXPECT_EQ(result->body.find("\"affect.judge_model\""), std::string::npos);
    // bot.aliases 同样不进前端（用户定规 2026-11-08）：字段级 PASSTHROUGH_PATHS 原样带回，
    // 不再有字段提示
    EXPECT_NE(result->body.find("PASSTHROUGH_PATHS = new Set([\"bot.aliases\"])"), std::string::npos);
    EXPECT_EQ(result->body.find("\"bot.aliases\":"), std::string::npos);
    // chat.top_p 已删除：旧配置里的残留不渲染，保存后随收集从文件里消失
    EXPECT_NE(result->body.find("chat: [\"top_p\"]"), std::string::npos);
    EXPECT_EQ(result->body.find("\"chat.top_p\":"), std::string::npos);
    // 保存成功时模型引用提示（modelReference 标记）要看得见：两个保存函数各弹一条通知，
    // 不再只读 counts/hotReloaded 把 warnings 丢掉
    EXPECT_NE(result->body.find("function modelReferenceNotices"), std::string::npos);
    EXPECT_NE(result->body.find("function showModelReferenceNotices"), std::string::npos);
    EXPECT_NE(result->body.find("showModelReferenceNotices(modelReferenceNotices(body))"),
              std::string::npos);
}

// 字段说明里的生效方式由规则表推出（L2.e）：/api/config/effects 逐键给出规则表的生效方式
TEST_F(PanelServerFixture, ConfigEffectsMirrorProductRules)
{
    httplib::Client client("127.0.0.1", port);
    const auto rejected = client.Get("/api/config/effects");
    ASSERT_TRUE(rejected != nullptr);
    EXPECT_EQ(rejected->status, 401);

    const auto result = client.Get("/api/config/effects", authHeaders());
    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200);
    const nlohmann::json effects = nlohmann::json::parse(result->body).at("effects");
    ASSERT_TRUE(effects.is_object());
    EXPECT_EQ(effects.size(), productConfigRules().size());
    for (const ConfigRule &rule : productConfigRules())
    {
        ASSERT_TRUE(effects.contains(rule.path)) << rule.path;
        const char *expected =
            rule.effect.kind() == ConfigEffect::Kind::Applies ? "applies" : "restart";
        EXPECT_EQ(effects[rule.path], expected) << rule.path;
    }
    EXPECT_EQ(effects["chat.default_model"], "applies");
    EXPECT_EQ(effects["bot.name"], "applies");
    EXPECT_EQ(effects["chat.worker_threads"], "restart");
    EXPECT_EQ(effects["communication.active_transport"], "restart");
    EXPECT_EQ(effects["web_search.provider"], "restart");
}

// 防漂移：面板页面里各张字段说明表与通信视图的说明不写生效方式（“重启”“生效”都不出现），
// 生效方式只由 /api/config/effects 推出；FIELD_HINTS 的每个路径都能对上规则表的一行
TEST_F(PanelServerFixture, PanelHintsLeaveEffectsToRuleTable)
{
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/");
    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200);
    const std::string &page = result->body;

    const auto region = [&page](const std::string &from, const std::string &to) {
        const std::size_t begin = page.find(from);
        const std::size_t end = begin == std::string::npos ? std::string::npos : page.find(to, begin);
        EXPECT_NE(begin, std::string::npos) << from;
        EXPECT_NE(end, std::string::npos) << to;
        if (begin == std::string::npos || end == std::string::npos)
            return std::string();
        return page.substr(begin, end - begin);
    };
    const std::string hints = region("const SECTION_HINTS = {", "// 模块与字段的固定展示顺序");
    const std::string transports = region("const TRANSPORT_FIELD_SETS = {", "let communicationDraft");
    const std::string communicationView =
        region("function renderCommunicationFields()", "function switchTransportType(");
    for (const std::string *text : {&hints, &transports, &communicationView})
    {
        EXPECT_FALSE(text->empty());
        EXPECT_EQ(text->find("重启"), std::string::npos) << text->substr(0, 40);
        EXPECT_EQ(text->find("生效"), std::string::npos) << text->substr(0, 40);
    }

    EXPECT_NE(page.find("\"/api/config/effects\""), std::string::npos);
    EXPECT_NE(page.find("applies: \"保存后立即生效。\""), std::string::npos);
    EXPECT_NE(page.find("restart: \"需重启生效。\""), std::string::npos);
    EXPECT_NE(page.find("\"voice.reference_audio\": \"voice.reference_audio_path\""),
              std::string::npos);

    std::set<std::string> rulePaths;
    for (const ConfigRule &rule : productConfigRules())
        rulePaths.insert(rule.path);
    const std::string fieldHints = region("const FIELD_HINTS = {", "};");
    const std::regex key("\"([a-z_]+(\\.[a-z_]+)+)\":");
    std::size_t checked = 0;
    for (auto match = std::sregex_iterator(fieldHints.begin(), fieldHints.end(), key);
         match != std::sregex_iterator(); ++match)
    {
        std::string path = (*match)[1].str();
        if (path == "voice.reference_audio")
            path = "voice.reference_audio_path";
        EXPECT_EQ(rulePaths.count(path), 1U) << "面板字段对不上规则表：" << path;
        ++checked;
    }
    EXPECT_GT(checked, 50U);
}

TEST_F(PanelServerFixture, RootReturns500WhenPageFileMissing)
{
    // ctest 把每个 TEST 注册为独立进程，chdir 只影响本用例；恢复目录以兼容整二进制直跑
    const std::filesystem::path original = std::filesystem::current_path();
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::filesystem::path empty = std::filesystem::temp_directory_path() /
                                        ("kleinbot-panel-empty-" + std::to_string(suffix));
    std::filesystem::create_directories(empty);
    std::filesystem::current_path(empty);

    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/");
    std::filesystem::current_path(original);
    std::error_code error;
    std::filesystem::remove_all(empty, error);

    ASSERT_TRUE(result != nullptr);
    EXPECT_EQ(result->status, 500);
    EXPECT_NE(result->body.find("panel.html"), std::string::npos);
}

TEST_F(PanelServerFixture, GetModelsReturnsSkeletonWhenFileMissing)
{
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/api/models", authHeaders());
    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200);

    const nlohmann::json body = nlohmann::json::parse(result->body);
    EXPECT_EQ(body["registry_path"], std::string(kModelRegistryPath));
    EXPECT_FALSE(body["exists"].get<bool>());
    EXPECT_TRUE(body["models"]["Models"].is_array());
    EXPECT_TRUE(body["models"]["Models"].empty());
}

TEST_F(PanelServerFixture, ModelsPostCreatesFileAndMaskedRoundtripKeepsKey)
{
    httplib::Client client("127.0.0.1", port);

    // 首次保存：文件不存在，明文密钥直接创建
    const nlohmann::json creation = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["gpt-test", "test-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-models-secret", "APIStandard": "OpenAI",
             "Capabilities": {"vision": true}}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(),
                                     creation.dump(), "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);
    const nlohmann::json createdBody = nlohmann::json::parse(created->body);
    EXPECT_TRUE(createdBody["hotReloaded"].get<bool>());
    ASSERT_TRUE(std::filesystem::exists(registryPath));

    // GET 掩码：明文不出网
    const auto fetched = client.Get("/api/models", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    EXPECT_EQ(fetched->body.find("sk-models-secret"), std::string::npos);
    const nlohmann::json fetchedBody = nlohmann::json::parse(fetched->body);
    EXPECT_TRUE(fetchedBody["exists"].get<bool>());
    EXPECT_EQ(fetchedBody["models"]["Models"][0]["api_key"], kConfigMaskedSentinel);

    // POST 掩码往返：改端点，密钥哨兵保持原值
    nlohmann::json candidate = fetchedBody["models"];
    candidate["Models"][0]["api_endpoint"] = "https://api2.example.com/v1";
    const auto posted = client.Post("/api/models", authHeaders(),
                                    candidate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json written = nlohmann::json::parse(readRegistry());
    EXPECT_EQ(written["Models"][0]["api_endpoint"], "https://api2.example.com/v1");
    EXPECT_EQ(written["Models"][0]["api_key"], "sk-models-secret");
    EXPECT_EQ(written["Models"][0]["Capabilities"]["vision"], true);
}

TEST_F(PanelServerFixture, PostModelsHotReloadsInProcessRegistry)
{
    httplib::Client client("127.0.0.1", port);
    EXPECT_FALSE(registry->find("gpt-hot").has_value());

    const nlohmann::json creation = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["gpt-hot", "test-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-hot", "APIStandard": "OpenAI"}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(),
                                     creation.dump(), "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);

    // 写盘成功后进程内副本即时可见，无需重启
    const std::optional<ChatModel> model = registry->find("gpt-hot");
    ASSERT_TRUE(model.has_value());
    EXPECT_EQ(model->api_key, "sk-hot");
    EXPECT_EQ(model->endpoint, "https://api.example.com/v1");
}

TEST_F(PanelServerFixture, PostModelsRejectsDuplicatesAndKeepsFile)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json initial = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["dup-model", "test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI"}
        ]
    })");
    ASSERT_TRUE(client.Post("/api/models", authHeaders(), initial.dump(), "application/json") != nullptr);
    const std::string before = readRegistry();

    const nlohmann::json duplicate = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["dup-model", "test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI"},
            {"ModelName": ["dup-model"], "api_endpoint": "https://b.example.com",
             "api_key": "sk-b", "APIStandard": "Anthropic"}
        ]
    })");
    const auto posted = client.Post("/api/models", authHeaders(),
                                    duplicate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_FALSE(body["diagnostics"].empty());
    EXPECT_EQ(readRegistry(), before);
}

// 面板保存注册表：删掉当前配置正在引用的硬引用模型 → 422，不写盘、不热重载
TEST_F(PanelServerFixture, PostModelsRejectsRemovingDefaultModelReference)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json initial = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI"}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(), initial.dump(),
                                     "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);
    const std::string before = readRegistry();

    nlohmann::json candidate = nlohmann::json::parse(before);
    candidate["Models"][0]["ModelName"] = nlohmann::json{"other-model"};
    const auto posted = client.Post("/api/models", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool found = false;
    for (const auto &diagnostic : body["diagnostics"])
    {
        if (diagnostic["path"] == "chat.default_model" &&
            diagnostic["severity"] == "error" &&
            diagnostic["modelReference"].get<bool>())
            found = true;
    }
    EXPECT_TRUE(found);
    EXPECT_EQ(readRegistry(), before);
    EXPECT_TRUE(registry->find("test-model").has_value()) << "拒绝保存时进程内副本不变";
}

// 保存前默认模型就已失效（线上现状）：保存一份不含旧名字、但增加了新模型的注册表
// 不应该被旧的失效引用挡住——200、带 warning、文件已写；部署者随后即可去配置页改默认模型
TEST_F(PanelServerFixture, PostModelsSavesWhenDefaultModelWasAlreadyUnregistered)
{
    httplib::Client client("127.0.0.1", port);
    // 注册表初始为空，配置里的 test-model 从一开始就不在表里
    const nlohmann::json creation = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["fresh-model"], "api_endpoint": "https://api.example.com/v1",
             "api_key": "sk-fresh", "APIStandard": "OpenAI"}
        ]
    })");
    const auto posted = client.Post("/api/models", authHeaders(), creation.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["hotReloaded"].get<bool>());
    bool warned = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "chat.default_model")
        {
            EXPECT_EQ(warning["severity"], "warning");
            EXPECT_NE(warning["message"].get<std::string>().find("本次保存前就已失效"),
                      std::string::npos);
            warned = true;
        }
    }
    EXPECT_TRUE(warned);

    const nlohmann::json written = nlohmann::json::parse(readRegistry());
    EXPECT_EQ(written["Models"][0]["ModelName"], nlohmann::json{"fresh-model"});
    EXPECT_TRUE(registry->find("fresh-model").has_value());
}

// 删掉只被软引用（affect.judge_model）引用的模型：照常保存并带 warning
TEST_F(PanelServerFixture, PostModelsDeletingSoftlyReferencedModelWarnsAndSaves)
{
    // judge_model 只在 affect 打开且策略选 judge 时才检查（与组合根一致）
    nlohmann::json config = nlohmann::json::parse(panelConfig);
    config["affect"] = nlohmann::json{{"enabled", true}, {"policy", "judge"},
                                      {"judge_model", "judge-soft"}};
    writeFile(config.dump(4));
    ASSERT_TRUE(store->reload().success);

    httplib::Client client("127.0.0.1", port);
    const nlohmann::json initial = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["test-model", "judge-soft"],
             "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI"}
        ]
    })");
    const auto created = client.Post("/api/models", authHeaders(), initial.dump(),
                                     "application/json");
    ASSERT_TRUE(created != nullptr);
    ASSERT_EQ(created->status, 200);

    nlohmann::json candidate = initial;
    candidate["Models"][0]["ModelName"] = nlohmann::json{"test-model"};
    const auto posted = client.Post("/api/models", authHeaders(), candidate.dump(),
                                    "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    bool warned = false;
    for (const auto &warning : body["warnings"])
    {
        if (warning["path"] == "affect.judge_model" &&
            warning["severity"] == "warning")
            warned = true;
    }
    EXPECT_TRUE(warned);
    const nlohmann::json written = nlohmann::json::parse(readRegistry());
    EXPECT_EQ(written["Models"][0]["ModelName"], nlohmann::json{"test-model"});
    EXPECT_FALSE(registry->find("judge-soft").has_value());
}

TEST_F(PanelServerFixture, PostModelsDeleteProviderDoesNotLeakKeyAcross)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json initial = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["model-a"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI"},
            {"ModelName": ["model-b", "test-model"], "api_endpoint": "https://b.example.com",
             "api_key": "sk-b", "APIStandard": "OpenAI"}
        ]
    })");
    ASSERT_TRUE(client.Post("/api/models", authHeaders(), initial.dump(), "application/json") != nullptr);

    const auto fetched = client.Get("/api/models", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body)["models"];
    candidate["Models"].erase(0); // 删除第一个供应商

    const auto posted = client.Post("/api/models", authHeaders(),
                                    candidate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json written = nlohmann::json::parse(readRegistry());
    ASSERT_EQ(written["Models"].size(), 1U);
    EXPECT_EQ(written["Models"][0]["ModelName"][0], "model-b");
    EXPECT_EQ(written["Models"][0]["api_key"], "sk-b");
}

TEST_F(PanelServerFixture, PostModelsRejectsMissingModelsArray)
{
    httplib::Client client("127.0.0.1", port);
    const auto posted = client.Post("/api/models", authHeaders(),
                                    R"({"not_models": []})", "application/json");
    ASSERT_TRUE(posted != nullptr);
    EXPECT_EQ(posted->status, 422);
}

// 勾选模型改动 ModelName 后，身份匹配（只认数组字段相等）会失配；
// 前端带回的 originIndexes 必须把掩码密钥按位恢复回去
TEST_F(PanelServerFixture, PostModelsRestoresMaskedKeyByOriginIndex)
{
    httplib::Client client("127.0.0.1", port);
    const nlohmann::json initial = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["model-a", "test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI", "describe": "A"}
        ]
    })");
    ASSERT_TRUE(client.Post("/api/models", authHeaders(), initial.dump(),
                            "application/json") != nullptr);

    const auto fetched = client.Get("/api/models", authHeaders());
    ASSERT_TRUE(fetched != nullptr);
    ASSERT_EQ(fetched->status, 200);
    nlohmann::json candidate = nlohmann::json::parse(fetched->body)["models"];
    candidate["Models"][0]["ModelName"] = nlohmann::json{"model-a2", "model-a3", "test-model"};
    candidate["Models"][0]["describe"] = "A(改名)";
    // 与前端 collectModels 一致：带回各卡片的注册表原始下标
    candidate["originIndexes"] = nlohmann::json{0};
    const auto posted = client.Post("/api/models", authHeaders(),
                                    candidate.dump(), "application/json");
    ASSERT_TRUE(posted != nullptr);
    ASSERT_EQ(posted->status, 200);

    const nlohmann::json body = nlohmann::json::parse(posted->body);
    EXPECT_TRUE(body["warnings"].empty());

    const nlohmann::json written = nlohmann::json::parse(readRegistry());
    EXPECT_EQ(written["Models"][0]["api_key"], "sk-a");
    EXPECT_EQ(written["Models"][0]["ModelName"],
              (nlohmann::json{"model-a2", "model-a3", "test-model"}));
    EXPECT_EQ(written["Models"][0]["describe"], "A(改名)");
    // originIndexes 是请求辅助字段，不能落盘
    EXPECT_EQ(written["Models"][0].contains("originIndexes"), false);
    EXPECT_EQ(written.contains("originIndexes"), false);
}

// 本地 mock 供应商端点：验证面板代拉模型列表/视觉探测的全链路（含 curl 外呼与密钥回退）
class MockProvider
{
public:
    MockProvider()
    {
        server.Get("/v1/models", [](const httplib::Request &, httplib::Response &response) {
            if (requestedBearer != "sk-good-key")
            {
                response.status = 401;
                return;
            }
            response.set_content(R"({"data": [{"id": "mock-a"}, {"id": "mock-b"}]})",
                                 "application/json");
        });
        // 视觉探测：按请求体里的模型名返回不同结论
        server.Post("/v1/chat/completions",
                    [](const httplib::Request &request, httplib::Response &response) {
            if (request.body.find("vision-ok") != std::string::npos)
            {
                response.set_content(
                    R"({"choices":[{"message":{"role":"assistant","content":"OK"}}]})",
                    "application/json");
                return;
            }
            if (request.body.find("vision-no") != std::string::npos)
            {
                response.status = 400;
                response.set_content(
                    R"({"error":{"message":"Image input is not supported for this model"}})",
                    "application/json");
                return;
            }
            if (request.body.find("vision-unknown") != std::string::npos)
            {
                response.status = 400;
                response.set_content(R"({"error":{"message":"model not found"}})",
                                     "application/json");
                return;
            }
            response.status = 401;
        });
        server.set_pre_routing_handler([](const httplib::Request &request, httplib::Response &) {
            if (request.has_header("Authorization"))
                requestedBearer = request.get_header_value("Authorization").substr(7);
            else
                requestedBearer.clear();
            return httplib::Server::HandlerResponse::Unhandled;
        });
        port = server.bind_to_any_port("127.0.0.1");
        thread = std::thread([this]() { server.listen_after_bind(); });
    }

    ~MockProvider()
    {
        server.stop();
        thread.join();
    }

    std::string chatEndpoint() const
    {
        return "http://127.0.0.1:" + std::to_string(port) + "/v1/chat/completions";
    }

    httplib::Server server;
    std::thread thread;
    int port = 0;
    inline static std::string requestedBearer;
};

TEST_F(PanelServerFixture, AvailableModelsRejectsInvalidRequestBeforeOutboundCall)
{
    httplib::Client client("127.0.0.1", port);

    const auto missingEndpoint = client.Post("/api/models/available", authHeaders(),
                                             R"({"APIStandard": "OpenAI"})",
                                             "application/json");
    ASSERT_TRUE(missingEndpoint != nullptr);
    EXPECT_EQ(missingEndpoint->status, 422);

    const auto badStandard = client.Post("/api/models/available", authHeaders(),
                                         R"({"api_endpoint": "https://x.example.com/v1/chat/completions",
                                            "APIStandard": "Gemini"})",
                                         "application/json");
    ASSERT_TRUE(badStandard != nullptr);
    EXPECT_EQ(badStandard->status, 422);

    // 无法推导列表地址
    const auto underivable = client.Post("/api/models/available", authHeaders(),
                                         R"({"api_endpoint": "https://x.example.com/v1/foo",
                                            "APIStandard": "OpenAI", "api_key": "sk-k"})",
                                         "application/json");
    ASSERT_TRUE(underivable != nullptr);
    EXPECT_EQ(underivable->status, 422);

    // 已存注册表也没有密钥可用
    const auto missingKey = client.Post("/api/models/available", authHeaders(),
                                        R"({"api_endpoint": "https://x.example.com/v1/messages",
                                           "APIStandard": "Anthropic"})",
                                        "application/json");
    ASSERT_TRUE(missingKey != nullptr);
    EXPECT_EQ(missingKey->status, 422);
    EXPECT_NE(missingKey->body.find("API Key"), std::string::npos);
}

TEST_F(PanelServerFixture, AvailableModelsFetchesFromEndpointWithStoredKeyFallback)
{
    // 预存一个供应商：请求不带密钥时从注册表回退取用
    {
        std::ofstream output(registryPath);
        output << R"({
            "Models": [
                {"ModelName": ["mock-a"], "api_key": "sk-good-key", "APIStandard": "OpenAI",
                 "describe": "Mock 供应商"}
            ]
        })";
    }

    MockProvider provider;
    const nlohmann::json payload = {
        {"api_endpoint", provider.chatEndpoint()},
        {"APIStandard", "OpenAI"},
        {"index", 0},
    };
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Post("/api/models/available", authHeaders(),
                                    payload.dump(), "application/json");

    ASSERT_TRUE(result != nullptr);
    ASSERT_EQ(result->status, 200);
    const nlohmann::json fetched = nlohmann::json::parse(result->body);
    EXPECT_EQ(fetched["models"], (nlohmann::json{"mock-a", "mock-b"}));
    EXPECT_EQ(MockProvider::requestedBearer, "sk-good-key");
}

TEST_F(PanelServerFixture, AvailableModelsPrefersExplicitKeyAndReportsUpstreamErrors)
{
    MockProvider provider;
    httplib::Client client("127.0.0.1", port);

    const nlohmann::json payload = {
        {"api_endpoint", provider.chatEndpoint()},
        {"APIStandard", "OpenAI"},
        {"api_key", "sk-wrong-key"},
    };
    const auto wrongKey = client.Post("/api/models/available", authHeaders(),
                                      payload.dump(), "application/json");
    ASSERT_TRUE(wrongKey != nullptr);
    EXPECT_EQ(wrongKey->status, 502);
    EXPECT_NE(wrongKey->body.find("401"), std::string::npos);
    EXPECT_EQ(MockProvider::requestedBearer, "sk-wrong-key");
}

// 视觉探测端点：同一供应商的三个模型分别得出 支持/不支持/无法判定 三态
TEST_F(PanelServerFixture, CheckVisionClassifiesProbeOutcomes)
{
    MockProvider provider;
    const nlohmann::json payloadBase = {
        {"api_endpoint", provider.chatEndpoint()},
        {"APIStandard", "OpenAI"},
        {"api_key", "sk-good-key"},
    };
    httplib::Client client("127.0.0.1", port);

    const auto probe = [&](const std::string &model) {
        nlohmann::json payload = payloadBase;
        payload["model"] = model;
        return client.Post("/api/models/check-vision", authHeaders(),
                           payload.dump(), "application/json");
    };

    const auto supported = probe("vision-ok");
    ASSERT_TRUE(supported != nullptr);
    ASSERT_EQ(supported->status, 200);
    EXPECT_EQ(nlohmann::json::parse(supported->body)["result"], "vision");

    const auto unsupported = probe("vision-no");
    ASSERT_TRUE(unsupported != nullptr);
    ASSERT_EQ(unsupported->status, 200);
    EXPECT_EQ(nlohmann::json::parse(unsupported->body)["result"], "no-vision");

    const auto unknown = probe("vision-unknown");
    ASSERT_TRUE(unknown != nullptr);
    ASSERT_EQ(unknown->status, 200);
    const nlohmann::json unknownBody = nlohmann::json::parse(unknown->body);
    EXPECT_EQ(unknownBody["result"], "unknown");
    EXPECT_FALSE(unknownBody["detail"].get<std::string>().empty());
}

TEST_F(PanelServerFixture, CheckVisionRejectsInvalidRequests)
{
    httplib::Client client("127.0.0.1", port);
    const auto post = [&](const std::string &body) {
        return client.Post("/api/models/check-vision", authHeaders(),
                           body, "application/json");
    };

    const auto missingModel = post(R"({"api_endpoint": "https://x.example.com/v1/chat/completions",
                                    "APIStandard": "OpenAI", "api_key": "sk-k"})");
    ASSERT_TRUE(missingModel != nullptr);
    EXPECT_EQ(missingModel->status, 422);

    const auto badStandard = post(R"({"api_endpoint": "https://x.example.com/v1/chat/completions",
                                    "APIStandard": "Gemini", "model": "m", "api_key": "sk-k"})");
    ASSERT_TRUE(badStandard != nullptr);
    EXPECT_EQ(badStandard->status, 422);

    const auto missingKey = post(R"({"api_endpoint": "https://x.example.com/v1/chat/completions",
                                  "APIStandard": "OpenAI", "model": "m"})");
    ASSERT_TRUE(missingKey != nullptr);
    EXPECT_EQ(missingKey->status, 422);
}

// Capabilities.vision 双形态校验：非法类型拒绝；名单含未知模型名给 Warning 放行
TEST_F(PanelServerFixture, PostModelsValidatesVisionCapabilityForms)
{
    httplib::Client client("127.0.0.1", port);

    const nlohmann::json badType = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["model-a", "test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI",
             "Capabilities": {"vision": "yes"}}
        ]
    })");
    const auto rejected = client.Post("/api/models", authHeaders(),
                                      badType.dump(), "application/json");
    ASSERT_TRUE(rejected != nullptr);
    EXPECT_EQ(rejected->status, 422);

    const nlohmann::json withTypo = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["model-a", "test-model"], "api_endpoint": "https://a.example.com",
             "api_key": "sk-a", "APIStandard": "OpenAI",
             "Capabilities": {"vision": ["model-a", "test-model", "typo-model"]}}
        ]
    })");
    const auto accepted = client.Post("/api/models", authHeaders(),
                                      withTypo.dump(), "application/json");
    ASSERT_TRUE(accepted != nullptr);
    ASSERT_EQ(accepted->status, 200);
    const nlohmann::json body = nlohmann::json::parse(accepted->body);
    ASSERT_FALSE(body["warnings"].empty());
    EXPECT_NE(body["warnings"].dump().find("typo-model"), std::string::npos);
}

namespace
{
class PanelGroupsFakeApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &action, nlohmann::json params,
                         std::chrono::milliseconds) override
    {
        (void)action;
        (void)params;
        return result;
    }

    OneBotApiResult result;
};
}

// 群列表选择器数据端点（T7c）：注入服务返回镜像；未注入返回空列表
TEST_F(PanelServerFixture, GetGroupsReturnsInjectedServiceSnapshot)
{
    PanelGroupsFakeApiChannel api;
    api.result.retcode = 0;
    api.result.data = nlohmann::json::array({
        {{"group_id", 8823}, {"group_name", "原神群"}, {"member_count", 420}},
    });
    OneBotJoinedGroups joinedGroups(api);
    groupsOwner = std::make_unique<GroupListService>(dir.string() + "/conversation.db", joinedGroups);
    groupsOwner->poll(1000);                    // 拉取群列表（含 8823）
    groupsOwner->setFeatureEnabled(true);       // 总开关入库
    groupsOwner->setMonitored(8823, true);      // 监控状态入库
    groupsService = groupsOwner.get();
    // 重建 server 以携带注入（fixture 的 server 已在 SetUp 起好，此处替换）
    server->stop();
    serverThread->join();
    server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader,
                                            *registry, *persona, groupsService);
    port = server->bind_to_any_port("127.0.0.1");
    serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });

    httplib::Client client("127.0.0.1", port);
    client.set_bearer_token_auth("panel-token");
    const auto result = client.Get("/api/groups");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, 200);
    const json body = json::parse(result->body);
    ASSERT_TRUE(body.contains("groups"));
    EXPECT_EQ(body["enabled"], true);
    ASSERT_EQ(body["groups"].size(), 1U);
    EXPECT_EQ(body["groups"][0]["group_id"], 8823ULL);
    EXPECT_EQ(body["groups"][0]["group_name"], "原神群");
    EXPECT_EQ(body["groups"][0]["monitored"], true);
    EXPECT_NE(std::string(body["groups"][0]["avatar_url"]).find("p.qlogo.cn"),
              std::string::npos);
}

TEST_F(PanelServerFixture, GetGroupsWithoutServiceReturnsEmptyList)
{
    httplib::Client client("127.0.0.1", port);
    client.set_bearer_token_auth("panel-token");
    const auto result = client.Get("/api/groups");
    ASSERT_TRUE(result);
    EXPECT_EQ(result->status, 200);
    const json body = json::parse(result->body);
    EXPECT_TRUE(body["groups"].is_array());
    EXPECT_TRUE(body["groups"].empty());
}

// 基础信息端点：注入通道时返回协议端登录信息（QQ 号/昵称）+ 进程内版本与运行时长
TEST_F(PanelServerFixture, GetBotInfoReturnsVersionAndLoginInfo)
{
    PanelGroupsFakeApiChannel api;
    api.result.retcode = 0;
    api.result.data = nlohmann::json({
        {"user_id", 123456},
        {"nickname", "Klein"},
    });
    server->stop();
    serverThread->join();
    server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader,
                                            *registry, *persona, groupsService, &api);
    port = server->bind_to_any_port("127.0.0.1");
    serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });

    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/api/botinfo", authHeaders());
    ASSERT_TRUE(result != nullptr);
    EXPECT_EQ(result->status, 200);
    const json body = json::parse(result->body);
    EXPECT_EQ(body["connected"], true);
    EXPECT_EQ(body["user_id"], 123456);
    EXPECT_EQ(body["nickname"], "Klein");
    EXPECT_EQ(body["version"], VersionInfo::versionString());
    EXPECT_EQ(body["git_hash"], VersionInfo::gitHash());
    EXPECT_TRUE(body["uptime_seconds"].is_number());
    // 实现端未返回签名字段 → 省略该键（"签名如果有的话"）
    EXPECT_FALSE(body.contains("signature"));

    // Issue #21：昵称是 null 时留空，其余照常
    api.result.data["nickname"] = nullptr;
    const auto unnamed = client.Get("/api/botinfo", authHeaders());
    ASSERT_TRUE(unnamed != nullptr);
    ASSERT_EQ(unnamed->status, 200);
    const json unnamedBody = json::parse(unnamed->body);
    EXPECT_EQ(unnamedBody["connected"], true);
    EXPECT_EQ(unnamedBody["user_id"], 123456);
    EXPECT_EQ(unnamedBody["nickname"], "");
}

// 未注入通道（或协议端离线）：降级为 connected=false，版本信息仍然可用
TEST_F(PanelServerFixture, GetBotInfoWithoutChannelDegradesGracefully)
{
    httplib::Client client("127.0.0.1", port);
    const auto result = client.Get("/api/botinfo", authHeaders());
    ASSERT_TRUE(result != nullptr);
    EXPECT_EQ(result->status, 200);
    const json body = json::parse(result->body);
    EXPECT_EQ(body["connected"], false);
    EXPECT_FALSE(body.contains("user_id"));
    EXPECT_FALSE(body.contains("nickname"));
    EXPECT_EQ(body["version"], VersionInfo::versionString());
}

// 观察通道状态端点：总开关与单群监控直接落库并即时生效（不再走配置）
TEST_F(PanelServerFixture, PerceptionEndpointsToggleStateImmediately)
{
    PanelGroupsFakeApiChannel api;
    api.result.retcode = 0;
    api.result.data = nlohmann::json::array({
        {{"group_id", 8823}, {"group_name", "甲群"}, {"member_count", 10}},
        {{"group_id", 9001}, {"group_name", "乙群"}, {"member_count", 20}},
    });
    OneBotJoinedGroups joinedGroups(api);
    groupsOwner = std::make_unique<GroupListService>(dir.string() + "/conversation.db", joinedGroups);
    groupsOwner->poll(1000);
    groupsService = groupsOwner.get();
    server->stop();
    serverThread->join();
    server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader,
                                            *registry, *persona, groupsService);
    port = server->bind_to_any_port("127.0.0.1");
    serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });

    httplib::Client client("127.0.0.1", port);
    client.set_bearer_token_auth("panel-token");

    // 初始：关闭且无群被监控
    {
        const auto response = client.Get("/api/groups");
        ASSERT_TRUE(response);
        const json body = json::parse(response->body);
        EXPECT_EQ(body["enabled"], false);
        for (const auto &group : body["groups"])
            EXPECT_EQ(group["monitored"], false);
    }

    // 开启总开关
    {
        const auto response = client.Post("/api/perception/enabled", authHeaders(),
                                          json({{"enabled", true}}).dump(), "application/json");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 200);
        EXPECT_TRUE(groupsService->featureEnabled()) << "落库即时生效，无需重启";
    }
    // 勾选一个群
    {
        const auto response = client.Post("/api/perception/monitored", authHeaders(),
                                          json({{"group_id", 8823}, {"monitored", true}}).dump(),
                                          "application/json");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 200);
        EXPECT_TRUE(groupsService->isMonitored(8823));
        EXPECT_FALSE(groupsService->isMonitored(9001));
    }
    // 回读：GET 反映最新状态
    {
        const auto response = client.Get("/api/groups");
        ASSERT_TRUE(response);
        const json body = json::parse(response->body);
        EXPECT_EQ(body["enabled"], true);
        for (const auto &group : body["groups"])
            EXPECT_EQ(group["monitored"], group["group_id"] == 8823U);
    }
    // 取消勾选
    {
        const auto response = client.Post("/api/perception/monitored", authHeaders(),
                                          json({{"group_id", 8823}, {"monitored", false}}).dump(),
                                          "application/json");
        ASSERT_TRUE(response);
        EXPECT_FALSE(groupsService->isMonitored(8823));
    }
    // 参数校验：缺字段/类型错 → 400
    {
        const auto missing = client.Post("/api/perception/monitored", authHeaders(),
                                         json({{"group_id", 8823}}).dump(), "application/json");
        ASSERT_TRUE(missing);
        EXPECT_EQ(missing->status, 400);
        const auto badType = client.Post("/api/perception/enabled", authHeaders(),
                                         json({{"enabled", "yes"}}).dump(), "application/json");
        ASSERT_TRUE(badType);
        EXPECT_EQ(badType->status, 400);
    }
}

// 未注入状态服务：/api/groups 返回关闭态空列表，写端点 503（不改任何状态）
TEST_F(PanelServerFixture, PerceptionEndpointsWithoutServiceFailSafely)
{
    httplib::Client client("127.0.0.1", port);
    client.set_bearer_token_auth("panel-token");
    {
        const auto response = client.Get("/api/groups");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 200);
        const json body = json::parse(response->body);
        EXPECT_EQ(body["enabled"], false);
        EXPECT_TRUE(body["groups"].is_array());
        EXPECT_TRUE(body["groups"].empty());
    }
    {
        const auto response = client.Post("/api/perception/monitored", authHeaders(),
                                          json({{"group_id", 8823}, {"monitored", true}}).dump(),
                                          "application/json");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 503);
    }
}

// ---------- 默认人格 ----------

namespace
{
std::string contentOf(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    std::ostringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

class PanelPersonaTest : public PanelServerFixture
{
protected:
    json get()
    {
        httplib::Client client("127.0.0.1", port);
        const auto result = client.Get("/api/persona", authHeaders());
        return result && result->status == 200 ? json::parse(result->body) : json::object();
    }
    // 返回状态码；没保存成时 error 是给人看的那句话
    int post(const std::string &body)
    {
        httplib::Client client("127.0.0.1", port);
        const auto result = client.Post("/api/persona", authHeaders(), body, "application/json");
        if (!result)
            return 0;
        error = json::parse(result->body).value("error", "");
        return result->status;
    }
    int save(const std::string &text) { return post(json({{"text", text}}).dump()); }

    std::filesystem::path soulPath() const { return dir / "source" / "soul.md"; }
    std::string error;
};
}

TEST_F(PanelPersonaTest, RequiresTheSameTokenAsOtherEndpoints)
{
    ASSERT_EQ(save("你是小满。"), 200);
    httplib::Client client("127.0.0.1", port);
    for (const httplib::Headers &headers : {httplib::Headers{}, authHeaders("wrong-token")})
    {
        const auto read = client.Get("/api/persona", headers);
        ASSERT_TRUE(read);
        EXPECT_EQ(read->status, 401);
        EXPECT_EQ(read->body.find("小满"), std::string::npos);
        const auto written = client.Post("/api/persona", headers, R"({"text":"换掉"})", "application/json");
        ASSERT_TRUE(written);
        EXPECT_EQ(written->status, 401);
    }
    EXPECT_EQ(contentOf(soulPath()), "你是小满。");
}

TEST_F(PanelPersonaTest, SavedTextIsWhatTheNextReadReturns)
{
    const json before = get();
    EXPECT_EQ(before["source"], "builtin");
    EXPECT_EQ(before["text"], "你是Klein，部署者的AI助手。");
    EXPECT_EQ(before["max_bytes"], 16384);

    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    const int status = save("  你是小满。\n话不多。\n\n");
    const json after = get();
    const std::string output =
        testing::internal::GetCapturedStdout() + testing::internal::GetCapturedStderr();
    EXPECT_EQ(status, 200);
    EXPECT_EQ(after["source"], "file");
    EXPECT_EQ(after["text"], "你是小满。\n话不多。");
    EXPECT_NE(output.find("默认人格已更新：28 字节"), std::string::npos) << output;
    EXPECT_EQ(output.find("小满"), std::string::npos) << "日志里不能有人格原文";
    // 只留人格文件本身：没有备份，也没有剩下的临时文件
    for (const auto &entry : std::filesystem::directory_iterator(dir / "source"))
        EXPECT_TRUE(entry.path().filename() == "soul.md" || entry.is_directory()) << entry.path();
}

TEST_F(PanelPersonaTest, RejectedTextLeavesTheFileAlone)
{
    ASSERT_EQ(save("原来的"), 200);
    EXPECT_EQ(save(" \n\t "), 422);
    EXPECT_NE(error.find("不能为空"), std::string::npos) << error;
    EXPECT_EQ(save(std::string(16385, 'a')), 422);
    EXPECT_NE(error.find("最多 16384 字节"), std::string::npos) << error;
    EXPECT_EQ(post("{\"text\":\"\xC4\xFF\"}"), 400);
    EXPECT_NE(error.find("UTF-8"), std::string::npos) << error;
    for (const char *body : {R"({"text":1})", "{}", "[]", "不是 JSON"})
    {
        EXPECT_EQ(post(body), 400) << body;
        EXPECT_FALSE(error.empty()) << body;
    }
    EXPECT_EQ(contentOf(soulPath()), "原来的");
    EXPECT_EQ(save(std::string(16384, 'a')), 200) << "正好到上限可以保存";
}

TEST_F(PanelPersonaTest, WriteFailureIsReported)
{
    // 上级“目录”其实是个文件：建不了目录也写不了临时文件，用什么账号跑都一样
    std::ofstream(dir / "blocked") << "x";
    DefaultPersona unwritable((dir / "blocked" / "soul.md").string(), live->bot);
    server->stop();
    serverThread->join();
    server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader, *registry, unwritable);
    port = server->bind_to_any_port("127.0.0.1");
    serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });

    EXPECT_EQ(save("你是小满。"), 500);
    EXPECT_NE(error.find("没有写进文件"), std::string::npos) << error;
    EXPECT_EQ(get()["source"], "builtin");
    server->stop();
    serverThread->join();
    serverThread.reset();
}

namespace
{
class PanelUsageTest : public PanelServerFixture
{
protected:
    void SetUp() override
    {
        PanelServerFixture::SetUp();
        if (HasFatalFailure())
            return;
        usage = std::make_unique<ModelUsageStore>((dir / "usage.db").string(), [this] { return now; });
        serveWith(usage.get());
    }
    void TearDown() override
    {
        PanelServerFixture::TearDown();
        usage.reset();
    }

    void serveWith(ModelUsageStore *usageStore)
    {
        server->stop();
        serverThread->join();
        server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader, *registry, *persona,
                                                nullptr, nullptr, usageStore);
        port = server->bind_to_any_port("127.0.0.1");
        serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });
    }

    void record(const std::string &label, int inputTokens, int cachedTokens, const std::string &model = "m1")
    {
        ModelUsage value;
        value.model = model;
        value.label = label;
        value.conversation_id = "onebot:group:8823";
        value.ok = true;
        value.input_tokens = inputTokens;
        value.cached_input_tokens = cachedTokens;
        value.output_tokens = 1;
        usage->report(value);
    }

    // 接口里 daysAgo 天前那一天应有的样子
    json day(int daysAgo, int privateInput, int privateCached, int groupInput, int groupCached) const
    {
        return {{"date", localDateIsoOf(static_cast<std::time_t>(today - daysAgo * kDay))},
                {"private", {{"input_tokens", privateInput}, {"cached_input_tokens", privateCached}}},
                {"group", {{"input_tokens", groupInput}, {"cached_input_tokens", groupCached}}}};
    }

    httplib::Result get(const std::string &path)
    {
        httplib::Client client("127.0.0.1", port);
        return client.Get(path, authHeaders());
    }

    static constexpr std::int64_t kDay = 24 * 3600;
    // 今天正午：前后几天的记录不会因为测试恰好跨零点而数错
    const std::int64_t today = static_cast<std::int64_t>(localDayStart(std::time(nullptr))) + kDay / 2;
    std::int64_t now = today; // 记录算在哪一刻
    std::unique_ptr<ModelUsageStore> usage;
};
} // namespace

// 标签写成原样而不引用常量：库里的旧记录靠这几个字才对得上
TEST_F(PanelUsageTest, FollowUpsAndTopicSessionsCountWhereTheyWereSaid)
{
    record("私聊回复", 1000, 700);
    record("私聊回复后续", 500, 450, "m2");
    record("群聊回复", 2000, 100);
    record("群聊回复后续", 300, 200);
    record("话题会话", 4000, 30);
    record("话题会话后续", 60, 5, "m2");

    const auto result = get("/api/usage?days=1");
    ASSERT_TRUE(result);
    ASSERT_EQ(result->status, 200);
    const std::string date = localDateIsoOf(static_cast<std::time_t>(today));
    EXPECT_EQ(json::parse(result->body),
              json({{"first_date", date}, {"last_date", date}, {"days", json::array({day(0, 1500, 1150, 6360, 335)})}}));
}

// 整份返回逐字比对：后台工作既不改变数字，也不以任何别的样子出现
TEST_F(PanelUsageTest, BackgroundWorkIsNowhereInTheResponse)
{
    record("私聊回复", 1000, 700);
    record("话题会话", 400, 30);
    const auto before = get("/api/usage");
    ASSERT_TRUE(before);
    ASSERT_EQ(before->status, 200);
    EXPECT_EQ(json::parse(before->body)["days"][6], day(0, 1000, 700, 400, 30));

    for (const char *background : {"话题会话杂务", "判定器", "回想", "看图", "长期记忆提取", "早安", "后续", ""})
        record(background, 90000, 80000, "background-model");
    now = today - kDay;
    record("判定器", 5000, 4000);

    const auto after = get("/api/usage");
    ASSERT_TRUE(after);
    EXPECT_EQ(after->body, before->body);
    EXPECT_EQ(after->body.find("onebot"), std::string::npos);
}

TEST_F(PanelUsageTest, DaysAreCheckedAndIncludeToday)
{
    const auto rangeOf = [this](const std::string &query)
    {
        const auto result = get("/api/usage" + query);
        if (!result || result->status != 200)
            return json();
        const json body = json::parse(result->body);
        return json::array({body["first_date"], body["last_date"], body["days"].size()});
    };
    const auto lastDays = [this](int count)
    {
        return json::array({localDateIsoOf(static_cast<std::time_t>(today - (count - 1) * kDay)),
                            localDateIsoOf(static_cast<std::time_t>(today)), count});
    };
    EXPECT_EQ(rangeOf(""), lastDays(7)) << "没写就是 7 天";
    EXPECT_EQ(rangeOf("?days=1"), lastDays(1));
    EXPECT_EQ(rangeOf("?days=30"), lastDays(30));
    EXPECT_EQ(rangeOf("?days=365"), lastDays(365));

    for (const char *days : {"0", "366", "-1", "7.5", "abc", "", "99999999999"})
    {
        const auto result = get(std::string("/api/usage?days=") + days);
        ASSERT_TRUE(result) << days;
        EXPECT_EQ(result->status, 400) << days;
    }
}

// 每天都有一行：没有记录的日子补 0，时段之外的日子不进来
TEST_F(PanelUsageTest, EveryDayInRangeHasARowInOrder)
{
    record("私聊回复", 100, 40);
    now = today - 2 * kDay;
    record("群聊回复", 7, 7);
    now = today - 3 * kDay;
    record("私聊回复", 9000, 0);

    const auto result = get("/api/usage?days=3");
    ASSERT_TRUE(result);
    ASSERT_EQ(result->status, 200);
    EXPECT_EQ(json::parse(result->body)["days"],
              json::array({day(2, 0, 0, 7, 7), day(1, 0, 0, 0, 0), day(0, 100, 40, 0, 0)}));
}

// 她在私聊里报的合计（query_model_usage）与这一页的数是同一个
TEST_F(PanelUsageTest, TheToolReportsTheSameTotalsAsThePage)
{
    const std::vector<std::string> labels{"私聊回复", "私聊回复后续", "群聊回复", "话题会话", "话题会话后续", "判定器"};
    for (int daysAgo = 0; daysAgo <= 31; ++daysAgo)
    {
        now = today - daysAgo * kDay;
        for (std::size_t index = 0; index < labels.size(); ++index)
            record(labels[index], 1000 + 37 * daysAgo + static_cast<int>(index), 300 + 11 * daysAgo);
    }

    ConversationStore conversations((dir / "conversation.db").string());
    UserSessionService session(*registry, conversations, live->bot, live->chat, *persona);
    ModelUsageAction action(session, usage.get(), [this] { return today; });
    const std::vector<std::pair<int, std::string>> ranges{{1, "today"}, {7, "last_7_days"}, {30, "last_30_days"}};
    for (const auto &[days, range] : ranges)
    {
        const auto page = get("/api/usage?days=" + std::to_string(days));
        ASSERT_TRUE(page);
        ASSERT_EQ(page->status, 200);
        const std::string told = action.execute({{"range", range}}, {}).content;
        const std::vector<std::pair<std::string, std::string>> parts{{"private", "私聊合计"}, {"group", "群聊合计"}};
        for (const auto &[key, name] : parts)
        {
            std::int64_t input = 0;
            std::int64_t cached = 0;
            const json body = json::parse(page->body);
            for (const json &oneDay : body["days"])
            {
                input += oneDay[key]["input_tokens"].get<std::int64_t>();
                cached += oneDay[key]["cached_input_tokens"].get<std::int64_t>();
            }
            const std::size_t at = told.find(name);
            ASSERT_NE(at, std::string::npos) << told;
            const std::string line = told.substr(at, told.find('\n', at) - at);
            EXPECT_NE(line.find("输入 " + std::to_string(input) + " token，其中命中缓存 " + std::to_string(cached) + " token"),
                      std::string::npos)
                << range << "：" << line;
        }
    }
}

TEST_F(PanelUsageTest, RequiresTheSameTokenAsOtherEndpoints)
{
    record("私聊回复", 10, 0);
    httplib::Client client("127.0.0.1", port);
    for (const httplib::Headers &headers : {httplib::Headers{}, authHeaders("wrong-token")})
    {
        const auto result = client.Get("/api/usage", headers);
        ASSERT_TRUE(result);
        EXPECT_EQ(result->status, 401);
        EXPECT_EQ(result->body.find("input_tokens"), std::string::npos);
    }
}

TEST_F(PanelUsageTest, SaysSoWhenTheRecordsAreUnavailable)
{
    serveWith(nullptr);
    const auto missing = get("/api/usage");
    ASSERT_TRUE(missing);
    EXPECT_EQ(missing->status, 503);

    std::filesystem::create_directories(dir / "unusable");
    ModelUsageStore unopened((dir / "unusable").string());
    serveWith(&unopened);
    const auto closed = get("/api/usage");
    ASSERT_TRUE(closed);
    EXPECT_EQ(closed->status, 503);
    server->stop();
}

// 打开之后才读不出来：不能显示成那几天没有用量
TEST_F(PanelUsageTest, SaysSoWhenReadingFails)
{
    record("私聊回复", 100, 40);
    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open((dir / "usage.db").string().c_str(), &other), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(other, "DROP TABLE model_usage;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(other);

    const auto response = get("/api/usage");
    ASSERT_TRUE(response);
    EXPECT_EQ(response->status, 503);
}

namespace
{
// 各项怎么数见 LearningReportTests；这里只看接口
class PanelLearningTest : public PanelServerFixture
{
protected:
    void SetUp() override
    {
        PanelServerFixture::SetUp();
        if (HasFatalFailure())
            return;
        report = std::make_unique<affect::LearningReport>(dbPath());
        serveWith(report.get());
    }

    std::string dbPath() const { return (dir / "learning.db").string(); }
    void serveWith(const affect::LearningReport *learning)
    {
        server->stop();
        serverThread->join();
        server = ConfigPanelServer::buildServer(settings, configPath.string(), *store, *reloader, *registry, *persona,
                                                nullptr, nullptr, nullptr, learning);
        port = server->bind_to_any_port("127.0.0.1");
        serverThread = std::make_unique<std::thread>([this]() { server->listen_after_bind(); });
    }
    void openStores()
    {
        ASSERT_TRUE(affect::KnowledgeLedger(dbPath()).open());
        ASSERT_TRUE(affect::DecisionStore(dbPath()).open());
    }
    void sql(const std::string &statement)
    {
        executeSql(SqliteConnection::openExisting(dbPath()), statement);
    }
    int statusOf(const std::string &path)
    {
        const auto result = httplib::Client("127.0.0.1", port).Get(path, authHeaders());
        body = result ? json::parse(result->body, nullptr, false) : json();
        text = result ? result->body : std::string();
        return result ? result->status : 0;
    }

    const std::int64_t now = static_cast<std::int64_t>(std::time(nullptr));
    std::unique_ptr<affect::LearningReport> report;
    json body;
    std::string text;
};
} // namespace

TEST_F(PanelLearningTest, SaysThereIsNothingYetBeforeTheTablesExist)
{
    SqliteConnection::openOrCreate(dbPath());
    EXPECT_EQ(statusOf("/api/learning"), 200);
    EXPECT_EQ(body, json({{"recorded", false}}));
    EXPECT_EQ(statusOf("/api/learning/changes?id=1"), 404);
}

// 整份返回逐字比对：多出任何一项（群号、QQ 号、依据、运行号）都会被发现
TEST_F(PanelLearningTest, ReturnsTheSummaryAndNothingThatIdentifiesAnyone)
{
    openStores();
    const std::int64_t id = seedLegacyKnowledge(dbPath(), "habit", 0, 0, "k", "当有人分享好消息时，我先接一句。", now);
    seedLegacyKnowledge(dbPath(), "person", 0, 20002, "p", "他喜欢猫", now);
    sql("INSERT INTO affect_knowledge_history (knowledge_id, version, text, strength, status, change, origin,"
        " evidence_json, run_id, created_at) VALUES (" + std::to_string(id) +
        ", 2, '当有人分享好消息时，我先接一句。', 0.7, 'active', 'confirm', 'reflection',"
        R"( '{"ids":["decision:dec_secret"]}', 'run_secret', )" + std::to_string(now) + ");"
        "INSERT INTO affect_executions (execution_id, decision_id, created_at, status, recall_json) VALUES"
        " ('e', 'dec_secret', " + std::to_string(now) + R"(, 'sent', '{"before":{"knowledge":[)" +
        std::to_string(id) + R"(],"person_cards":[20002]}}');)");

    const std::string date = localDateIsoOf(static_cast<std::time_t>(now));
    ASSERT_EQ(statusOf("/api/learning?days=1"), 200);
    EXPECT_EQ(body, json({{"recorded", true},
                          {"learned", {{"days", 7}, {"count", 1}}},
                          {"checks", {{"days", 30}, {"held", 1}, {"failed", 0}}},
                          {"used", {{"days", 14}, {"count", 1}}},
                          {"first_date", date},
                          {"last_date", date},
                          {"days", json::array({{{"date", date}, {"added", 1}, {"rewritten", 0}, {"dropped", 0}}})},
                          {"practices", json::array({{{"id", id},
                                                      {"text", "当有人分享好消息时，我先接一句。"},
                                                      {"held", 1},
                                                      {"failed", 0},
                                                      {"used", 1},
                                                      {"learned_on", date},
                                                      {"taught", false}}})}}));

    ASSERT_EQ(statusOf("/api/learning/changes?id=" + std::to_string(id)), 200);
    const json confirmed = {{"date", date}, {"change", "confirm"}, {"origin", "reflection"}, {"text", "当有人分享好消息时，我先接一句。"}};
    json added = confirmed;
    added["change"] = "add";
    EXPECT_EQ(body, json({{"changes", json::array({confirmed, added})}}));
}

// 一条正文坏了，不能让整页都打不开
TEST_F(PanelLearningTest, TextWithBrokenBytesStillComesBack)
{
    openStores();
    const std::int64_t id = seedLegacyKnowledge(dbPath(), "habit", 0, 0, "k", "先接一句\xE5", now);
    for (const std::string &path : {std::string("/api/learning"), "/api/learning/changes?id=" + std::to_string(id)})
    {
        EXPECT_EQ(statusOf(path), 200) << path;
        EXPECT_NE(text.find("先接一句"), std::string::npos) << path;
    }
}

TEST_F(PanelLearningTest, ParametersAreChecked)
{
    openStores();
    seedLegacyKnowledge(dbPath(), "habit", 0, 0, "k", "当有人分享好消息时，我先接一句。", now);
    const std::vector<std::pair<std::string, std::size_t>> ranges{{"", 7}, {"?days=1", 1}, {"?days=90", 90}, {"?days=365", 365}};
    for (const auto &[query, count] : ranges)
    {
        EXPECT_EQ(statusOf("/api/learning" + query), 200) << query;
        EXPECT_EQ(body["days"].size(), count) << query;
    }
    for (const std::string days : {"0", "366", "-1", "7.5", "abc", "", "99999999999"})
        EXPECT_EQ(statusOf("/api/learning?days=" + days), 400) << days;
    for (const std::string query : {"", "?id=", "?id=0", "?id=-1", "?id=1%20OR%201", "?id=99999999999999999999"})
        EXPECT_EQ(statusOf("/api/learning/changes" + query), 400) << query;
    EXPECT_EQ(statusOf("/api/learning/changes?id=99"), 404);
}

TEST_F(PanelLearningTest, RequiresTheSameTokenAsOtherEndpoints)
{
    openStores();
    seedLegacyKnowledge(dbPath(), "habit", 0, 0, "k", "当有人分享好消息时，我先接一句。", now);
    httplib::Client client("127.0.0.1", port);
    for (const std::string path : {"/api/learning", "/api/learning/changes?id=1"})
        for (const httplib::Headers &headers : {httplib::Headers{}, authHeaders("wrong-token")})
        {
            const auto result = client.Get(path, headers);
            ASSERT_TRUE(result);
            EXPECT_EQ(result->status, 401) << path;
            EXPECT_EQ(result->body.find("好消息"), std::string::npos) << path;
        }
}

// 读不出来不能显示成 0：那看上去像她什么都没学到
TEST_F(PanelLearningTest, SaysSoWhenTheRecordsAreUnreadable)
{
    for (const std::string path : {"/api/learning", "/api/learning/changes?id=1"})
        EXPECT_EQ(statusOf(path), 503) << "库文件不在：" << path;
    openStores();
    sql("DROP TABLE affect_knowledge_history;");
    for (const std::string path : {"/api/learning", "/api/learning/changes?id=1"})
    {
        EXPECT_EQ(statusOf(path), 503) << path;
        EXPECT_NE(text.find("读不出来"), std::string::npos) << text;
    }
    serveWith(nullptr);
    EXPECT_EQ(statusOf("/api/learning"), 503);
    EXPECT_EQ(statusOf("/api/learning/changes?id=1"), 503);
}

// 面板线程（Issue #22）：启动时抛、监听中抛（这时看门狗线程已经起来）都不穿出线程函数，隔一会儿重开；停止照常
TEST(PanelServeTest, FailuresWhileStartingOrListeningAreRetriedUntilStopped)
{
    int port = 0;
    {
        httplib::Server probe;
        port = probe.bind_to_any_port("127.0.0.1");
        probe.stop();
    }
    ASSERT_GT(port, 0);
    std::atomic<bool> running{true};
    std::atomic<int> attempts{0};
    const auto makeServer = [&attempts]
    {
        const int attempt = ++attempts;
        if (attempt == 1)
            throw std::runtime_error("启动时坏了");
        if (attempt == 2)
            throw 42;
        auto server = std::make_unique<httplib::Server>();
        if (attempt == 3)
            server->new_task_queue = []() -> httplib::TaskQueue * { throw std::runtime_error("监听时坏了"); };
        server->Get("/ping", [](const httplib::Request &, httplib::Response &response)
                    { response.set_content("pong", "text/plain"); });
        return server;
    };
    std::thread panel([&]
                      { ConfigPanelServer::serve(makeServer, "127.0.0.1", port, running, std::chrono::milliseconds(1)); });

    std::string answer;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (answer.empty() && std::chrono::steady_clock::now() < deadline)
    {
        httplib::Client client("127.0.0.1", port);
        if (const auto response = client.Get("/ping"))
            answer = response->body;
        else
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    running.store(false);
    panel.join();
    EXPECT_EQ(answer, "pong");
    EXPECT_EQ(attempts.load(), 4) << "前三次各坏一种，第四次好了就一直用着";
}
