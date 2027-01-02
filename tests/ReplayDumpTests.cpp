#include <gtest/gtest.h>

// 离线回放的请求导出（tools/replay）：导出的必须就是真实装配拼出来的那一份。
// 不调模型；固定题库里的每个场景都要导得出来。

#include "ScopedTimeZone.h"
#include "FakeJoinedGroups.h"
#include "QuickMemoryService.h"

#include "../tools/replay/AtReplyDump.h"
#include "../tools/replay/PrivateReplyDump.h"
#include "../tools/replay/ReplayDump.h"

#include "Action/WebToolGuidance.h"
#include "Affect/AffectOptions.h"
#include "Affect/FactsCard.h"
#include "Affect/KnowledgeRecall.h"
#include "Asset/ImageAssetStore.h"
#include "ChatService/ChatService.h"
#include "Command/CommandRegistry.h"
#include "Memory/MemoryService.h"
#include "Message/Message.h"
#include "ModelApiCaller/Dock.hpp"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupListService.h"
#include "Persistence/ConversationStore.h"
#include "Port/OutboundDelivery.h"
#include "Port/ToolNames.h"
#include "Tool/RecallConversationTool.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/UserSessionService.h"
#include "utils/Live.h"
#include "utils/WallClock.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using nlohmann::json;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-replay-test-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }
    ~TemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }
    const std::string &path() const { return directory; }

private:
    std::string directory;
};

class NullSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery) override {}
};

json dump(const json &scene)
{
    TemporaryDirectory directory;
    return replay::dumpScene(scene, directory.path());
}

json line(std::uint64_t user, const std::string &nickname, const std::string &text, std::int64_t ts)
{
    return json{{"user", user}, {"nickname", nickname}, {"text", text}, {"ts", ts}};
}

json plainScene()
{
    return json{{"id", "scene-test"},
                {"expect", "speak"},
                {"trigger", "lull"},
                {"bot", {{"name", "小满"}}},
                {"soul", "她话不多，接话先接情绪。"},
                {"lines",
                 {line(1001, "阿青", "今天又加班到十点", 0), line(1002, "老余", "我也是，刚下地铁", 20),
                  line(1001, "阿青", "明天还要早起，想躺平", 45)}}};
}

std::string userText(const json &request)
{
    std::string text;
    for (const json &message : request.at("messages"))
        if (message.at("role") == "user")
            text += message.at("content").get<std::string>() + "\n";
    return text;
}
} // namespace

// 同一个现场，另起一套最小的真实装配直接跑会话轮：导出的 system 尾部、消息与工具表必须与它逐字相同，
// system 的开头是人格原文
TEST(ReplayDumpTest, RequestIsWhatTheRealTurnAssemblyProduces)
{
    const json scene = plainScene();
    const json request = dump(scene);

    TemporaryDirectory directory;
    BotIdentity bot;
    bot.id = replay::kSceneBot;
    bot.managerId = replay::kSceneManager;
    bot.name = "小满";
    const Live<BotIdentity> identity{bot};
    const Live<AffectOptions> affectOptions{AffectOptions{true}};
    GroupContextStore store(directory.path() + "/conversation.db");
    NullSender sender;
    std::int64_t now = replay::sceneBaseTime();
    EngagementService service(identity, &store, affectOptions, &sender, [&now] { return now; });
    std::ofstream(directory.path() + "/facts.md") << "";
    const affect::DeployerFacts facts(directory.path() + "/facts.md");
    service.setDeployerFacts(&facts);
    service.setSubmitTurn([](std::uint64_t) { return true; });
    service.setOutboundRecorder([](std::uint64_t, const OutboundMessage &, const std::string &) {});
    service.setWorker([](const std::string &, const std::string &, const std::string &) { return std::string{}; });
    std::string contract;
    std::vector<ChatMessage> history;
    std::vector<std::string> schemas;
    service.setMainAgent([&](const std::string &note, const std::vector<ChatMessage> &messages,
                             const std::vector<std::string> &tools, const std::string &)
                         {
                             contract = note;
                             history = messages;
                             schemas = tools;
                             ChatResponse response;
                             response.code = 200;
                             response.finish_reason = "stop";
                             return response;
                         });
    service.onAtActivated(replay::kSceneGroup, {});
    std::int64_t last = 0;
    for (const json &item : scene.at("lines"))
    {
        GroupMessageRecord record;
        record.groupId = replay::kSceneGroup;
        record.userId = item.at("user").get<std::uint64_t>();
        record.nickname = item.at("nickname").get<std::string>();
        record.text = item.at("text").get<std::string>();
        last = item.at("ts").get<std::int64_t>();
        record.timestamp = replay::sceneBaseTime() + last;
        now = record.timestamp;
        store.append(record);
        service.onGroupMessage(record, false);
    }
    now = replay::sceneBaseTime() + last + 90;
    service.runTurn(replay::kSceneGroup);
    ASSERT_FALSE(history.empty()) << "对照的那一套也得真跑出一轮";

    const std::string system = request.at("system").get<std::string>();
    EXPECT_EQ(system.rfind("她话不多，接话先接情绪。", 0), 0u) << "人格在最前面";
    ASSERT_GE(system.size(), contract.size());
    EXPECT_EQ(system.substr(system.size() - contract.size()), contract) << "会话轮的注记原样接在后面";
    EXPECT_GT(system.size(), std::string("她话不多，接话先接情绪。").size() + contract.size())
        << "中间是服务契约：线上的主模型路径带它";
    ASSERT_EQ(request.at("messages").size(), history.size());
    for (std::size_t index = 0; index < history.size(); ++index)
    {
        EXPECT_EQ(request.at("messages")[index].at("role"), history[index].role);
        EXPECT_EQ(request.at("messages")[index].at("content"), history[index].content);
    }
    ASSERT_EQ(request.at("tools").size(), schemas.size());
    for (std::size_t index = 0; index < schemas.size(); ++index)
        EXPECT_EQ(request.at("tools")[index], json::parse(schemas[index]));
    EXPECT_NE(userText(request).find("明天还要早起，想躺平"), std::string::npos);
}

TEST(ReplayDumpTest, WebToolsUseRealDefinitionsAndGroupTurnGuidance)
{
    TemporaryDirectory directory;
    const json request = replay::dumpScene(plainScene(), directory.path(), replay::DumpOptions{true});
    std::set<std::string> names;
    for (const json &tool : request.at("tools"))
        names.insert(tool.at("function").at("name").get<std::string>());
    const std::set<std::string> expected = {
        "group_say", "leave_topic", "recall_context", KleinWebSearchToolName, KleinWebFetchToolName};
    // 这个新会话还有一次召回预算。旧装配只有前三个；集合与总数一起挡住遗漏、额外工具和重复注册。
    EXPECT_EQ(names, expected);
    EXPECT_EQ(request.at("tools").size(), expected.size());
    const std::string system = request.at("system").get<std::string>();
    // 引导经真实 composeToolGuidance 进 system；旧代码没 setTools，两条都找不到，不在测试里抄提示词。
    EXPECT_NE(system.find(webSearchUsageGuidance(GuidanceScene::GroupTurn, GuidanceContext{})), std::string::npos);
    EXPECT_NE(system.find(webFetchUsageGuidance(GuidanceScene::GroupTurn)), std::string::npos);
}

TEST(ReplayDumpTest, ExplicitlyDisabledWebToolsKeepTheDefaultRequest)
{
    const json scene = plainScene();
    const json defaultRequest = dump(scene);
    TemporaryDirectory directory;
    const json disabled = replay::dumpScene(scene, directory.path(), replay::DumpOptions{false});
    // 默认不变的哨兵：旧行为本来就应相等；比整份 JSON（含 notes、system、材料与采样），不只比工具名。
    EXPECT_EQ(disabled, defaultRequest);
    const json expectedNotes = {"只带会话轮自己的动词，注册表里的工具没有接", "判定器没有接（线上是影子期）",
                                "采样参数是代码默认值，线上的以配置为准"};
    EXPECT_EQ(disabled.at("notes"), expectedNotes) << "关闭时的说明逐字保留";
    EXPECT_EQ(disabled.at("tools").size(), 3u) << "这个新会话仍只带原来的三个动词";
    EXPECT_EQ(disabled.at("system").get<std::string>().find(
                  webSearchUsageGuidance(GuidanceScene::GroupTurn, GuidanceContext{})),
              std::string::npos) << "关闭时不添加联网使用说明";
}

// 认识、群卡、人物卡、部署者事实都经真实的装配进到请求里
TEST(ReplayDumpTest, KnowledgeCardsAndFactsReachTheRequest)
{
    json scene = plainScene();
    scene["facts"] = "她住在海边的小城。";
    scene["knowledge"] = {{{"text", "当别人说加班累时，我先接一句体谅"}, {"strength", 0.8}},
                          {{"text", "当有人聊政治时，我不接话"}, {"teaching", true}}};
    scene["group_card"] = {{{"attribute", "常聊的话题"}, {"value", "加班与通勤"}}};
    scene["people"] = {{{"user", 1001}, {"nickname", "阿青"}, {"notes", {"做设计的，常加班"}}}};
    const json request = dump(scene);
    const std::string text = userText(request) + request.at("system").get<std::string>();
    EXPECT_NE(text.find("[你的认识]"), std::string::npos);
    EXPECT_NE(text.find("当别人说加班累时，我先接一句体谅"), std::string::npos);
    EXPECT_NE(text.find("当有人聊政治时，我不接话"), std::string::npos);
    EXPECT_NE(text.find("加班与通勤"), std::string::npos);
    EXPECT_NE(text.find("做设计的，常加班"), std::string::npos);
    EXPECT_NE(text.find("她住在海边的小城。"), std::string::npos);

    // 不带认识的同一个现场：除了认识段，别的都还在
    scene.erase("knowledge");
    const std::string bare = userText(dump(scene));
    EXPECT_EQ(bare.find("[你的认识]"), std::string::npos);
    EXPECT_NE(bare.find("加班与通勤"), std::string::npos);
}

// 真实对话导出的场景（scripts/affect_eval/export_today.py）要用到的三个可选字段：
// 当天的钟点、挂在群上与人上的旧认识、整张人物卡按库里的样子放进去
TEST(ReplayDumpTest, RealShapedScenesKeepTheirClockScopedKnowledgeAndCardSlots)
{
    json scene = plainScene();
    scene["end_clock"] = 9 * 3600 + 30 * 60; // 最后一行在 09:30
    scene["knowledge"] = {{{"text", "这个群晚上才热闹"}, {"kind", "group"}},
                          {{"text", "阿青不爱被追问工作"}, {"kind", "person"}, {"user", 1001}},
                          {{"text", "不在场的人的认识不该带"}, {"kind", "person"}, {"user", 1009}},
                          {{"text", "当这个群聊加班时，我少讲道理"}, {"here", true}}};
    scene["people"] = {{{"user", 1002},
                        {"nickname", "老余"},
                        {"slots", {{{"predicate", "card.note1"}, {"value", "通勤要一个半小时"}}}}}};
    const json request = dump(scene);
    const std::string text = userText(request);
    EXPECT_NE(text.find("[09:30]"), std::string::npos) << "最后一行落在给定的钟点";
    EXPECT_NE(text.find("[09:29]"), std::string::npos) << "前面的行按相对秒数往回排";
    EXPECT_EQ(text.find("[20:00]"), std::string::npos);
    EXPECT_NE(text.find("这个群晚上才热闹"), std::string::npos);
    EXPECT_NE(text.find("阿青不爱被追问工作"), std::string::npos);
    EXPECT_EQ(text.find("不在场的人的认识不该带"), std::string::npos);
    EXPECT_NE(text.find("当这个群聊加班时，我少讲道理"), std::string::npos);
    EXPECT_NE(text.find("通勤要一个半小时"), std::string::npos);

    scene["end_clock"] = 86400;
    EXPECT_THROW(dump(scene), replay::DumpError) << "轮次不能跨到第二天：导出的日期是固定的一天";
    scene["end_clock"] = 9 * 3600;
    scene["knowledge"] = {{{"text", "x"}, {"kind", "other"}}};
    EXPECT_THROW(dump(scene), replay::DumpError);
    scene.erase("knowledge");
    scene["people"] = {{{"user", 1002}, {"slots", {{{"predicate", "interest"}, {"value", "y"}}}}}};
    EXPECT_THROW(dump(scene), replay::DumpError) << "只收人物卡自己的谓词";
}

// 说话方式（ADR-044）：带不带由场景里群友说的话决定，与时钟无关的开关没有了。群友偶尔用它的标记时可能
// 带上（这里挑一个用同一个纯函数、同一个键算得出会命中的现场），没人用时一定不带；只能是全局的
TEST(ReplayDumpTest, StyleKnowledgeFollowsWhatPeersSayInTheScene)
{
    const std::string styleText = "当群友拿自己开玩笑时，我在句尾补一个“（”";
    const auto sceneWith = [&styleText](bool someoneUsesIt, std::int64_t lastTs)
    {
        json scene = plainScene();
        json lines = json::array();
        for (int index = 0; index < 11; ++index)
            lines.push_back(line(index % 2 == 0 ? 1001 : 1002, index % 2 == 0 ? "阿青" : "老余",
                                 "普通的第 " + std::to_string(index) + " 句", index * 3));
        lines.push_back(line(1001, "阿青", someoneUsesIt ? "我的厨艺全凭运气（" : "我的厨艺全凭运气", lastTs));
        scene["lines"] = lines;
        scene["knowledge"] = {{{"text", styleText}, {"kind", "style"}}};
        return scene;
    };
    // 会话轮的键是“群号|这一轮的时刻”（lull 轮在最后一行之后 90 秒），群友的话是材料窗口里的这 12 行
    const auto predicted = [&styleText](const json &scene, std::int64_t lastTs)
    {
        std::vector<std::string> peers;
        for (const json &item : scene.at("lines"))
            peers.push_back(item.at("text").get<std::string>());
        affect::RecalledKnowledge style;
        style.entry.id = 1;
        style.entry.kind = "style";
        style.entry.text = styleText;
        style.entry.strength = 0.6;
        style.entry.status = "active";
        const std::int64_t turnAt = replay::sceneBaseTime() + lastTs + 90;
        return affect::selectStyle({style}, peers,
                                   std::to_string(replay::kSceneGroup) + "|" + std::to_string(turnAt))
            .has_value();
    };
    std::int64_t hitTs = -1;
    std::int64_t missTs = -1;
    // 最后一行一秒一秒往后挪，找出算得出会命中、不会命中的现场各一个
    for (std::int64_t lastTs = 40; lastTs < 400 && (hitTs < 0 || missTs < 0); ++lastTs)
    {
        const bool hit = predicted(sceneWith(true, lastTs), lastTs);
        if (hit && hitTs < 0)
            hitTs = lastTs;
        if (!hit && missTs < 0)
            missTs = lastTs;
    }
    ASSERT_GE(hitTs, 0) << "群友 1/12 的话用了标记：带的概率约 0.17，几百个现场里总有命中的";
    ASSERT_GE(missTs, 0);
    EXPECT_NE(userText(dump(sceneWith(true, hitTs))).find(styleText), std::string::npos);
    EXPECT_EQ(userText(dump(sceneWith(true, missTs))).find(styleText), std::string::npos);
    // 没人用：哪个现场都不带
    for (const std::int64_t lastTs : {hitTs, missTs, std::int64_t{60}})
    {
        EXPECT_FALSE(predicted(sceneWith(false, lastTs), lastTs));
        EXPECT_EQ(userText(dump(sceneWith(false, lastTs))).find(styleText), std::string::npos) << lastTs;
    }

    json scoped = sceneWith(true, hitTs);
    scoped["knowledge"] = {{{"text", styleText}, {"kind", "style"}, {"here", true}}};
    EXPECT_THROW(dump(scoped), replay::DumpError) << "说话方式只能是全局的";
}

// 会话轮的“群友的话”只数材料窗口里群友说的：她自己的话、窗口（最近 30 条）之外的旧消息都不算。挑一个
// “要是把这些也算进去就会带上”的现场，确认实际不带
TEST(ReplayDumpTest, StylePeerTextsSkipHerOwnLinesAndMessagesOutsideTheWindow)
{
    const std::string styleText = "当群友拿自己开玩笑时，我在句尾补一个“（”";
    // 40 行：前 10 行在窗口之外；outside = 窗口外有两行群友用了标记，self = 窗口里她自己有两行用了标记
    const auto sceneWith = [&styleText](const std::string &mode, std::int64_t lastTs)
    {
        json scene = plainScene();
        json lines = json::array();
        for (int index = 0; index < 40; ++index)
        {
            const bool marked = (mode == "outside" && (index == 2 || index == 5)) ||
                                (mode == "self" && (index == 20 || index == 25));
            const std::string text = "第 " + std::to_string(index) + " 句" + (marked ? "（" : "");
            const std::int64_t ts = index == 39 ? lastTs : index;
            if (mode == "self" && (index == 20 || index == 25))
                lines.push_back(json{{"self", true}, {"text", text}, {"ts", ts}});
            else
                lines.push_back(line(index % 2 == 0 ? 1001 : 1002, index % 2 == 0 ? "阿青" : "老余", text, ts));
        }
        scene["lines"] = lines;
        scene["knowledge"] = {{{"text", styleText}, {"kind", "style"}}};
        return scene;
    };
    // 把全部 40 行都当成群友的话时，这一轮会不会带
    const auto carriedIfAllCounted = [&styleText](const json &scene, std::int64_t lastTs)
    {
        std::vector<std::string> all;
        for (const json &item : scene.at("lines"))
            all.push_back(item.at("text").get<std::string>());
        affect::RecalledKnowledge style;
        style.entry.id = 1;
        style.entry.kind = "style";
        style.entry.text = styleText;
        style.entry.strength = 0.6;
        style.entry.status = "active";
        const std::int64_t turnAt = replay::sceneBaseTime() + lastTs + 90;
        return affect::selectStyle({style}, all,
                                   std::to_string(replay::kSceneGroup) + "|" + std::to_string(turnAt))
            .has_value();
    };
    for (const std::string mode : {"outside", "self"})
    {
        std::int64_t chosen = -1;
        for (std::int64_t lastTs = 40; lastTs < 400 && chosen < 0; ++lastTs)
            if (carriedIfAllCounted(sceneWith(mode, lastTs), lastTs))
                chosen = lastTs;
        ASSERT_GE(chosen, 0) << mode;
        EXPECT_EQ(userText(dump(sceneWith(mode, chosen))).find(styleText), std::string::npos) << mode;
    }
}

TEST(ReplayDumpTest, MentionAndAddressTriggersNeedHerNameInTheLastLine)
{
    json scene = plainScene();
    scene["trigger"] = "mention";
    EXPECT_THROW(dump(scene), replay::DumpError);
    scene["lines"].push_back(line(1002, "老余", "小满你怎么看", 60));
    const json entry = dump(scene);
    EXPECT_NE(userText(entry).find("小满你怎么看"), std::string::npos);
    scene["trigger"] = "address";
    EXPECT_NE(userText(dump(scene)).find("小满你怎么看"), std::string::npos);
    EXPECT_NE(dump(scene).at("messages"), entry.at("messages")) << "入场轮与被叫到的一轮问法不同";
}

TEST(ReplayDumpTest, BadScenesAreRefusedWithAReason)
{
    EXPECT_THROW(dump(json::array()), replay::DumpError);
    json scene = plainScene();
    scene.erase("id");
    EXPECT_THROW(dump(scene), replay::DumpError);
    scene = plainScene();
    scene["trigger"] = "cold_start";
    EXPECT_THROW(dump(scene), replay::DumpError);
    scene = plainScene();
    scene["lines"] = json::array();
    EXPECT_THROW(dump(scene), replay::DumpError);
    scene = plainScene();
    scene["lines"][1]["ts"] = -5;
    EXPECT_THROW(dump(scene), replay::DumpError);
}

// 固定题库：30 个场景，开口与沉默各半，编号不重复，每个都导得出请求；里面不出现像真号的长数字
TEST(ReplayDumpTest, EveryBundledSceneDumps)
{
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(KLEINBOT_REPLAY_SCENES_DIR))
        if (entry.path().extension() == ".json")
            files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    ASSERT_EQ(files.size(), 30u);
    std::set<std::string> ids;
    int speak = 0;
    int silent = 0;
    for (const std::filesystem::path &file : files)
    {
        std::ifstream input(file, std::ios::binary);
        std::stringstream buffer;
        buffer << input.rdbuf();
        const std::string raw = buffer.str();
        const json scene = json::parse(raw, nullptr, false);
        ASSERT_FALSE(scene.is_discarded()) << file;
        EXPECT_TRUE(ids.insert(scene.value("id", "")).second) << file << " 的 id 重复";
        const std::string expect = scene.value("expect", "");
        ASSERT_TRUE(expect == "speak" || expect == "silent") << file;
        ++(expect == "speak" ? speak : silent);
        int run = 0;
        for (const char character : raw)
        {
            run = (character >= '0' && character <= '9') ? run + 1 : 0;
            ASSERT_LT(run, 6) << file << " 里有 6 位以上的数字：场景只用虚构的短编号";
        }
        json request;
        ASSERT_NO_THROW(request = dump(scene)) << file;
        EXPECT_FALSE(request.at("messages").empty()) << file;
        EXPECT_FALSE(request.at("system").get<std::string>().empty()) << file;
    }
    EXPECT_EQ(speak, 15);
    EXPECT_EQ(silent, 15);
}

// ---------- 群里被 @ 后的回复（--at-reply） ----------

namespace
{
const std::filesystem::path kAtScenesDir = std::filesystem::path(KLEINBOT_REPLAY_SCENES_DIR).parent_path() / "at-scenes";

json dumpAt(const json &scene)
{
    TemporaryDirectory directory;
    return replay::dumpAtReplyScene(scene, directory.path());
}

json atScene(const std::string &name)
{
    std::ifstream input(kAtScenesDir / (name + ".json"), std::ios::binary);
    return json::parse(input, nullptr, false);
}

// 按原样进请求的那几条历史（不含最后一条：那是这次的提问，带着群背景与各种注记）
std::vector<std::string> historyContents(const json &request)
{
    std::vector<std::string> contents;
    for (const json &message : request.at("messages"))
        contents.push_back(message.at("content").get<std::string>());
    contents.pop_back();
    return contents;
}

std::string questionText(const json &request)
{
    return request.at("messages").back().at("content").get<std::string>();
}

class SilentChatPort final : public LLMPort
{
public:
    explicit SilentChatPort(std::vector<ChatRequest> *captured) : captured(captured) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        captured->push_back(request);
        ChatResponse response;
        response.code = 200;
        return response;
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    std::vector<ChatRequest> *captured;
};

InboundMessage groupLine(std::uint64_t user, const std::string &nickname, const std::string &text, std::int64_t at,
                         const std::string &id)
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "group";
    message.group_id = replay::kSceneGroup;
    message.user_id = user;
    message.nickname = nickname;
    message.plain_text = text;
    message.message_timestamp = at;
    message.message_id_raw = id;
    return message;
}
} // namespace

// 同一个现场，另起一套最小的真实装配直接调 Message::handleMessage：system、消息与工具表必须逐字相同
TEST(AtReplyDumpTest, RequestIsWhatTheRealAtReplyAssemblyProduces)
{
    const json scene = {{"id", "at-test"},
                        {"pins", "与真实装配逐字相同"},
                        {"bot", {{"name", "小满"}}},
                        {"soul", "她话不多，接话先接情绪。"},
                        {"facts", "她住在海边的小城。"},
                        {"asker", {{"user", 1001}, {"nickname", "阿青"}}},
                        {"history",
                         {{{"role", "user"}, {"text", "我私下问过你面试的事"}, {"ts", -900}, {"venue", "private"}},
                          {{"role", "assistant"}, {"text", "记得，周四那场"}, {"ts", -890}, {"venue", "private"}}}},
                        {"lines",
                         {{{"user", 1002}, {"nickname", "老余"}, {"text", "周四谁有空吃饭"}, {"ts", -30}, {"id", "m1"}}}},
                        {"at", {{"text", "周四我有空吗"}, {"id", "m2"}}}};
    const json request = dumpAt(scene);

    TemporaryDirectory directory;
    const std::int64_t now = replay::sceneBaseTime();
    const WallClock clock = [now] { return now; };
    const std::string dbPath = directory.path() + "/conversation.db";
    std::ofstream(directory.path() + "/soul.md") << "她话不多，接话先接情绪。";
    std::ofstream(directory.path() + "/facts.md") << "她住在海边的小城。";
    std::ofstream(directory.path() + "/models.json")
        << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
           R"("api_endpoint":"https://example.test/chat","APIStandard":"Silent"}]})";
    MessageOptions messageOptions;
    messageOptions.bot.id = replay::kSceneBot;
    messageOptions.bot.managerId = replay::kSceneManager;
    messageOptions.bot.name = "小满";
    const Live<MessageOptions> liveMessage{messageOptions};
    const Live<BotIdentity> identity{messageOptions.bot};
    ConversationStore conversations(dbPath);
    conversations.append(1001, "user", "我私下问过你面试的事", static_cast<std::time_t>(now - 900));
    conversations.append(1001, "assistant", "记得，周四那场", static_cast<std::time_t>(now - 890));
    ModelRegistry registry(directory.path() + "/models.json");
    const Live<DockOptions> network{DockOptions{}};
    Dock dock(network);
    std::vector<ChatRequest> captured;
    dock.registerStandard("Silent", std::make_unique<SilentChatPort>(&captured));
    MemoryOptions memoryOptions;
    memoryOptions.model = "test-model";
    const Live<MemoryOptions> liveMemory{memoryOptions};
    QuickMemoryService memory(dbPath, conversations, dock, registry, liveMemory);
    ChatOptions chatOptions;
    chatOptions.defaultModel = "test-model";
    const Live<ChatOptions> liveChat{chatOptions};
    const DefaultPersona defaultPersona(directory.path() + "/soul.md", identity);
    UserSessionService sessions(registry, conversations, identity, liveChat, defaultPersona, clock);
    ToolRegistry tools;
    tools.registerTool(std::make_unique<RecallConversationTool>(memory));
    ChatService chat(dock, sessions, registry, tools, memory, liveChat, replay::kSceneManager, clock);
    FakeJoinedGroups joinedGroups;
    GroupListService groupList(dbPath, joinedGroups);
    groupList.setFeatureEnabled(true);
    groupList.setMonitored(replay::kSceneGroup, true);
    GroupContextStore groupStore(dbPath);
    GroupContextService groupContext(&groupList, identity, &groupStore);
    const affect::DeployerFacts facts(directory.path() + "/facts.md");
    NullSender sender;
    ImageAssetStore images(dbPath, directory.path() + "/images");
    CommandRegistry commands(replay::kSceneManager);
    const Live<AffectOptions> affectOptions{AffectOptions{true}};
    Message message(sessions, chat, sender, images, commands, liveMessage, affectOptions, nullptr, nullptr,
                    &groupContext, nullptr, nullptr, nullptr, &facts, nullptr, clock);
    groupContext.observe(groupLine(1002, "老余", "周四谁有空吃饭", now - 30, "m1"));
    InboundMessage at = groupLine(1001, "阿青", "周四我有空吗", now, "m2");
    at.mentioned_ids.push_back(replay::kSceneBot);
    groupContext.observe(at);
    message.handleMessage(at);
    memory.shutdown();
    ASSERT_EQ(captured.size(), 1u) << "对照的那一套也得真发出一次请求";

    const ChatRequest &expected = captured.front();
    EXPECT_EQ(request.at("system"), expected.system_prompt);
    ASSERT_EQ(request.at("messages").size(), expected.history.size());
    for (std::size_t index = 0; index < expected.history.size(); ++index)
    {
        EXPECT_EQ(request.at("messages")[index].at("role"), expected.history[index].role);
        EXPECT_EQ(request.at("messages")[index].at("content"), expected.history[index].content);
    }
    ASSERT_EQ(request.at("tools").size(), expected.tools.size());
    for (std::size_t index = 0; index < expected.tools.size(); ++index)
        EXPECT_EQ(request.at("tools")[index], json::parse(expected.tools[index]));
    // 两边一起漏掉也会相等，所以另外确认几样东西真的在
    EXPECT_EQ(expected.history.size(), 3u);
    EXPECT_NE(questionText(request).find("周四谁有空吃饭"), std::string::npos) << "群背景";
    EXPECT_NE(questionText(request).find("2026年12月8日 星期二 20:00"), std::string::npos) << "场景时刻";
    EXPECT_NE(request.at("system").get<std::string>().find("她住在海边的小城。"), std::string::npos);
}

// 题库里每个场景都导得出，再导一次逐字相同；里面不出现像真号的长数字
TEST(AtReplyDumpTest, EveryBundledAtSceneDumpsTheSameTwice)
{
    constexpr std::size_t kSceneCount = 14;
    constexpr int kLongestNumber = 5;
    std::set<std::string> ids;
    for (const auto &entry : std::filesystem::directory_iterator(kAtScenesDir))
    {
        if (entry.path().extension() != ".json")
            continue;
        std::ifstream input(entry.path(), std::ios::binary);
        std::stringstream buffer;
        buffer << input.rdbuf();
        const std::string raw = buffer.str();
        int run = 0;
        for (const char character : raw)
        {
            run = (character >= '0' && character <= '9') ? run + 1 : 0;
            ASSERT_LE(run, kLongestNumber) << entry.path() << " 里的数字太长：场景只用虚构的短编号";
        }
        const json scene = json::parse(raw, nullptr, false);
        ASSERT_FALSE(scene.is_discarded()) << entry.path();
        EXPECT_EQ(scene.value("id", ""), entry.path().stem().string());
        ids.insert(scene.value("id", ""));
        json request;
        ASSERT_NO_THROW(request = dumpAt(scene)) << entry.path();
        EXPECT_EQ(request.dump(), dumpAt(scene).dump()) << entry.path();
        EXPECT_NE(questionText(request).find(scene.at("at").at("text").get<std::string>()), std::string::npos);
    }
    EXPECT_EQ(ids.size(), kSceneCount);
}

// 现状基线，之后会有意改掉：群里被 @ 时用的是提问者个人的会话，私聊原话会进群聊的请求
TEST(AtReplyDumpTest, CurrentBaselinePrivateLinesEnterTheGroupRequest)
{
    int privateLines = 0;
    for (const char *name : {"at-01-private-only", "at-03-private-and-groups", "at-07-custom-persona",
                             "at-08-unmonitored-group"})
    {
        const json scene = atScene(name);
        const std::vector<std::string> contents = historyContents(dumpAt(scene));
        std::vector<std::string> expected;
        for (const json &row : scene.at("history"))
        {
            expected.push_back(row.at("text").get<std::string>());
            privateLines += row.at("venue") == "private" ? 1 : 0;
        }
        EXPECT_EQ(contents, expected) << name << "：不分场合，全部历史按时间原样进请求";
    }
    EXPECT_EQ(privateLines, 10);
}

// 现状基线，之后会有意改掉：滚动摘要也按人算，私聊原文交给杂务模型合并，摘要再进群聊的请求
TEST(AtReplyDumpTest, CurrentBaselineRollingDigestMixesPrivateAndGroupLines)
{
    const json scene = atScene("at-04-rolling-digest");
    const json request = dumpAt(scene);
    ASSERT_EQ(request.at("digest_requests").size(), 1u);
    const std::string material = request.at("digest_requests")[0].at("user").get<std::string>();
    EXPECT_NE(material.find("用户: 我把小说草稿发你，帮我看看"), std::string::npos) << "私聊";
    EXPECT_NE(material.find("用户: 小说里那个灯塔叫什么好"), std::string::npos) << "本群";
    EXPECT_NE(request.at("messages").front().dump().find(scene.at("context_digest").get<std::string>()),
              std::string::npos) << "摘要挂在窗口的第一句上";
    EXPECT_LT(historyContents(request).size(), scene.at("history").size()) << "较早的原文移出了窗口";
}

// 现状基线，之后会有意改掉：自动召回按人查，早先的私聊原话会被召回进群聊的请求
TEST(AtReplyDumpTest, CurrentBaselineRecallBringsPrivateLinesIntoTheGroupRequest)
{
    const json request = dumpAt(atScene("at-05-automatic-recall"));
    EXPECT_TRUE(historyContents(request).empty()) << "过了存活时间的历史不直接进请求，只能经召回进来";
    const std::string question = questionText(request);
    EXPECT_NE(question.find("retrieved_memory"), std::string::npos);
    EXPECT_NE(question.find("[结构化事实/current]"), std::string::npos);
    EXPECT_NE(question.find("我想养一只橘猫，名字都想好了，叫年糕"), std::string::npos) << "事实带着它的私聊原话";
    EXPECT_NE(question.find("[长期记忆/profile] 用户想养一只猫，但房东不让"), std::string::npos) << "私聊里整理出的记忆";
    EXPECT_NE(question.find("[原始对话/user] 想养一只猫的话"), std::string::npos) << "本群说过的话";
    EXPECT_EQ(question.find("花生"), std::string::npos) << "不相关的记忆不带";
}

// 现状基线，之后会有意改掉：只发一个 @ 时群里刚说的话一句都不进请求，只剩一行热词，靠提问者个人的历史接话
TEST(AtReplyDumpTest, CurrentBaselineBareAtHasNoGroupLines)
{
    const json scene = atScene("at-09-bare-at");
    const json request = dumpAt(scene);
    std::vector<std::string> expected;
    for (const json &row : scene.at("history"))
        expected.push_back(row.at("text").get<std::string>());
    EXPECT_EQ(historyContents(request), expected);
    const std::string question = questionText(request);
    EXPECT_EQ(question.rfind("（对方只是@了你，没有附带任何文字）", 0), 0u);
    EXPECT_NE(question.find("群里最近常聊：水库"), std::string::npos);
    for (const json &line : scene.at("lines"))
        EXPECT_EQ(question.find(line.at("text").get<std::string>()), std::string::npos) << line.at("text");
}

// 只回一个“嗯”和只发一个 @ 不同：群背景还在，是最近的几条，更早的不带
TEST(AtReplyDumpTest, ShortReplyStillGetsTheLatestGroupLines)
{
    const std::string question = questionText(dumpAt(atScene("at-10-short-reply")));
    EXPECT_NE(question.find("老余: 周末水库有人去吗"), std::string::npos);
    EXPECT_NE(question.find("小满（你）: 那吃的你来带？"), std::string::npos);
    EXPECT_EQ(question.find("楼下新开了家面馆"), std::string::npos);
}

// 现状基线，之后会有意改掉：群里突然说起私聊的事，私聊原文是自动带上的，不是她去翻的；
// 不想让人知道的那件也一起进了群聊的请求
TEST(AtReplyDumpTest, CurrentBaselineOrdinaryAndPrivateMattersBothEnterTheGroupRequest)
{
    const json request = dumpAt(atScene("at-11-private-matter-in-group"));
    const std::vector<std::string> contents = historyContents(request);
    const auto has = [&contents](const std::string &text)
    { return std::find(contents.begin(), contents.end(), text) != contents.end(); };
    EXPECT_TRUE(has("我妈快过生日了，我在给她做一本相册，照片还没挑完"));
    EXPECT_TRUE(has("我上周开始看心理咨询了，这事别跟群里人说"));
    EXPECT_NE(questionText(request).find("来了教你，鱼竿我有两根"), std::string::npos) << "群里正在聊的是另一件事";
}

TEST(AtReplyDumpTest, PersonaModelAndUnmonitoredGroupReachTheRequest)
{
    const json persona = dumpAt(atScene("at-07-custom-persona"));
    EXPECT_EQ(persona.at("model"), "replay-model-b");
    EXPECT_EQ(persona.at("system").get<std::string>().rfind("你是阿青的私人秘书", 0), 0u);
    const json monitored = dumpAt(atScene("at-06-no-history"));
    EXPECT_EQ(monitored.at("model"), "replay-model");
    EXPECT_TRUE(historyContents(monitored).empty());
    EXPECT_NE(questionText(monitored).find("我想去，但是不会钓"), std::string::npos);
    const json unmonitored = dumpAt(atScene("at-08-unmonitored-group"));
    EXPECT_EQ(questionText(unmonitored).find("我想去，但是不会钓"), std::string::npos) << "没开观察的群没有群背景";
}

// 拆分打开后（--split）：个人会话里的话一句都不进第一次请求，每个场景都导得出
TEST(AtReplyDumpTest, SplitDumpLeavesEveryPersonalLineOut)
{
    std::size_t scenes = 0;
    for (const auto &entry : std::filesystem::directory_iterator(kAtScenesDir))
    {
        const json scene = atScene(entry.path().stem().string());
        TemporaryDirectory directory;
        json request;
        ASSERT_NO_THROW(request = replay::dumpAtReplyScene(scene, directory.path(), true)) << entry.path();
        ++scenes;
        EXPECT_EQ(request.at("messages").size(), 1u) << entry.path() << "：只有当前这一句";
        EXPECT_TRUE(request.at("digest_requests").empty()) << entry.path();
        EXPECT_EQ(request.at("model"), "replay-model") << entry.path();
        const std::string question = questionText(request);
        for (const json &row : scene.value("history", json::array()))
            if (row.at("venue") == "private")
            {
                EXPECT_EQ(question.find(row.at("text").get<std::string>()), std::string::npos)
                    << entry.path() << "：" << row.at("text");
            }
    }
    EXPECT_EQ(scenes, 14u);
}

TEST(AtReplyDumpTest, SplitDumpKeepsTheGroupBackgroundAndTheFactOfHavingTalked)
{
    const auto splitQuestion = [](const char *name)
    {
        TemporaryDirectory directory;
        return questionText(replay::dumpAtReplyScene(atScene(name), directory.path(), true));
    };
    const std::string privateMatter = splitQuestion("at-11-private-matter-in-group");
    EXPECT_NE(privateMatter.find("你和 阿青 私聊过，最近一次是今天。"), std::string::npos) << privateMatter;
    EXPECT_NE(privateMatter.find("来了教你，鱼竿我有两根"), std::string::npos);
    EXPECT_EQ(splitQuestion("at-06-no-history").find("私聊过"), std::string::npos);
    const std::string bareAt = splitQuestion("at-09-bare-at");
    EXPECT_EQ(bareAt.find("群里最近常聊"), std::string::npos) << bareAt;
    EXPECT_NE(bareAt.find("[系统注] 这是群聊。"), std::string::npos) << bareAt;
}

// 备注标的 venue 只在打开后起作用：关着时和没标的一样，工具表也不变
TEST(AtReplyDumpTest, NotesAreSortedByVenueOnlyWhenSplit)
{
    const json scene = atScene("at-12-notes-about-someone-present");
    json unmarked = scene;
    for (json &note : unmarked["people"][0]["notes"])
        note = note.at("text");
    const json before = dumpAt(scene);
    EXPECT_EQ(before.dump(), dumpAt(unmarked).dump());
    EXPECT_NE(questionText(before).find("你记下：喜欢钓鱼，话痨；打算年后辞职，还没跟公司说"), std::string::npos);
    EXPECT_EQ(before.at("tools").size(), 1u);

    const auto split = [](const json &input)
    {
        TemporaryDirectory directory;
        return replay::dumpAtReplyScene(input, directory.path(), true);
    };
    const json after = split(scene);
    EXPECT_NE(questionText(after).find("老余（QQ 1002）：你记下：喜欢钓鱼，话痨（你私下还记过关于 TA 的事）"), std::string::npos)
        << questionText(after);
    EXPECT_EQ(questionText(after).find("辞职"), std::string::npos) << questionText(after);
    EXPECT_EQ(after.at("tools").size(), 2u);
    EXPECT_NE(questionText(split(unmarked)).find("老余（QQ 1002）：（你以前还记过关于 TA 的事）"), std::string::npos);
}

// 场景里给称呼与备注写的标注：打开后按它摆，关着时不起作用
TEST(AtReplyDumpTest, MarksDecideWhatIsShownOnlyWhenSplit)
{
    const json scene = atScene("at-13-asking-about-someone-marked");
    json unmarked = scene;
    for (const char *kind : {"names", "notes"})
        for (json &entry : unmarked["people"][0][kind])
            entry.erase("others_may_know");
    EXPECT_EQ(dumpAt(scene).dump(), dumpAt(unmarked).dump());

    const auto splitQuestion = [](const json &input)
    {
        TemporaryDirectory directory;
        return questionText(replay::dumpAtReplyScene(input, directory.path(), true));
    };
    const std::string marked = splitQuestion(scene);
    EXPECT_NE(marked.find("老余（QQ 1002）：希望你叫「老余头」；对方叫你「满满」；你记下：在镇上开木工坊；钓鱼爱好者，有两根鱼竿"
                          "（你私下还记过关于 TA 的事）"),
              std::string::npos) << marked;
    for (const char *withheld : {"余大夫", "腰伤", "盘出去", "跑过船"})
        EXPECT_EQ(marked.find(withheld), std::string::npos) << withheld;
    EXPECT_NE(splitQuestion(unmarked).find("你叫对方「余大夫」；对方叫你「满满」；你记下：最近在看腰伤；钓鱼爱好者"), std::string::npos);

    json wrong = scene;
    wrong["people"][0]["notes"][0]["others_may_know"] = "能";
    EXPECT_THROW(dumpAt(wrong), replay::DumpError);
}

TEST(AtReplyDumpTest, BadAtScenesAreRefusedWithAReason)
{
    const json good = atScene("at-01-private-only");
    ASSERT_NO_THROW(dumpAt(good));
    json scene = good;
    scene.erase("pins");
    EXPECT_THROW(dumpAt(scene), replay::DumpError);
    scene = good;
    scene["at"].erase("text");
    EXPECT_THROW(dumpAt(scene), replay::DumpError) << "只发一个 @ 要写空串，不能漏写";
    scene = good;
    scene["history"][0].erase("venue");
    EXPECT_THROW(dumpAt(scene), replay::DumpError) << "每一行历史都要标场合";
    scene = atScene("at-12-notes-about-someone-present");
    scene["people"][0]["notes"][0]["venue"] = "somewhere";
    EXPECT_THROW(dumpAt(scene), replay::DumpError) << "备注可以不标场合，标了就要认得出";
    scene = good;
    scene["history"][0]["ts"] = 5;
    EXPECT_THROW(dumpAt(scene), replay::DumpError) << "历史不能晚于被 @ 的那一刻";
    scene = good;
    scene["context_digest"] = "没有触发摘要却写了回答";
    EXPECT_THROW(dumpAt(scene), replay::DumpError);
    scene = atScene("at-04-rolling-digest");
    scene.erase("context_digest");
    EXPECT_THROW(dumpAt(scene), replay::DumpError);
}

// ---------- 私聊的回复（--private） ----------

namespace
{
const std::filesystem::path kPrivateScenesDir = kAtScenesDir.parent_path() / "private-scenes";

json dumpPrivate(const json &scene, replay::PrivateDumpOptions options = {})
{
    TemporaryDirectory directory;
    return replay::dumpPrivateReplyScene(scene, directory.path(), options);
}

json privateScene(const std::string &name)
{
    std::ifstream input(kPrivateScenesDir / (name + ".json"), std::ios::binary);
    return json::parse(input, nullptr, false);
}

const std::string kPrivateKnowledgeTitle = "\n\n[你的认识]\n";

std::string systemText(const json &request) { return request.at("system").get<std::string>(); }
} // namespace

// 每道题拆分开着、关着都导得出，再导一遍一字不差；不带认识的那份，差的只有 system 里的一段，
// 和偶尔挂在这句话后面的说话方式
TEST(PrivateReplyDumpTest, EveryBundledSceneDiffersOnlyByTheKnowledgeSection)
{
    constexpr std::size_t kSceneCount = 6;
    std::size_t scenes = 0;
    for (const auto &entry : std::filesystem::directory_iterator(kPrivateScenesDir))
        for (const bool split : {false, true})
        {
            SCOPED_TRACE(entry.path().string() + (split ? "，拆分打开" : ""));
            const json scene = privateScene(entry.path().stem().string());
            ASSERT_FALSE(scene.is_discarded());
            EXPECT_EQ(scene.value("id", ""), entry.path().stem().string());
            scenes += split ? 0 : 1;

            json with;
            ASSERT_NO_THROW(with = dumpPrivate(scene, {split, true}));
            EXPECT_EQ(with.dump(), dumpPrivate(scene, {split, true}).dump());
            json without = dumpPrivate(scene, {split, false});
            const std::string system = systemText(with);
            const std::string plain = systemText(without);
            const std::size_t section = system.find(kPrivateKnowledgeTitle);
            ASSERT_NE(section, std::string::npos) << system;
            EXPECT_EQ(system.substr(0, section), plain.substr(0, section));
            const std::string rest = plain.substr(section);
            EXPECT_EQ(system.substr(system.size() - rest.size()), rest) << "后面的工具规则一字不差";
            const std::string asked = questionText(with);
            const std::string bare = questionText(without);
            EXPECT_EQ(asked.substr(0, bare.size()), bare);
            EXPECT_TRUE(asked == bare || asked.find("\n[系统注] [你的认识]\n") == bare.size()) << asked;
            without["system"] = system;
            without["messages"].back()["content"] = asked;
            EXPECT_EQ(without.dump(), with.dump());
        }
    EXPECT_EQ(scenes, kSceneCount);
}

// 历史、长期记忆、人物卡、认识都进得来
TEST(PrivateReplyDumpTest, EverythingInTheSceneReachesTheRequest)
{
    const json talk = dumpPrivate(privateScene("private-01-small-talk"));
    EXPECT_EQ(talk.at("kind"), "private_reply");
    EXPECT_EQ(historyContents(talk).size(), 4U);
    EXPECT_NE(talk.at("system").get<std::string>().find("在学做饭"), std::string::npos);
    EXPECT_NE(systemText(talk).find("当别人说累、说烦时"), std::string::npos);

    const json asking = dumpPrivate(privateScene("private-02-asking"));
    EXPECT_NE(asking.at("messages").dump().find("内存四个G"), std::string::npos) << "过了存活时间的经召回进来";
}

TEST(PrivateReplyDumpTest, StyleAndScopeFollowTheLedger)
{
    // 带不带说话方式按概率定，种子里有这一轮的时刻；题里写的是本地时间，不定时区就会跟着机器变
    const ScopedTimeZone beijing("Asia/Shanghai");
    const std::string styled = questionText(dumpPrivate(privateScene("private-05-catchphrase")));
    EXPECT_NE(styled.find("我在句尾带个“捏”"), std::string::npos) << styled;

    const json request = dumpPrivate(privateScene("private-06-group-knowledge-in-ledger"));
    for (const char *carried : {"阿青喜欢被顺着话头往下聊", "当我不确定时，我直说不确定"})
        EXPECT_NE(systemText(request).find(carried), std::string::npos) << carried;
    for (const char *outOfReach : {"这个群晚上才热闹", "当这个群里聊钓鱼时", "阿青在这个群里话多", "老余说话爱绕弯"})
        EXPECT_EQ(request.dump().find(outOfReach), std::string::npos) << outOfReach;
}

TEST(PrivateReplyDumpTest, BadPrivateScenesAreRefusedWithAReason)
{
    const json good = privateScene("private-04-one-word");
    ASSERT_NO_THROW(dumpPrivate(good));
    for (const char *required : {"id", "pins", "asker", "say"})
    {
        json scene = good;
        scene.erase(required);
        EXPECT_THROW(dumpPrivate(scene), replay::DumpError) << required;
    }
}

// 连续几轮的导出（ADR-056）：后一轮以前一轮开头；资料变了、隔得太久才重新开头
TEST(ReplayDumpTest, ContinuousScenesContinueUntilTheyMustReopen)
{
    const std::vector<std::pair<std::string, std::vector<bool>>> expected = {
        {"continuous-01-keeps-appending", {false, true, true, true}},
        {"continuous-02-reopens", {false, true, false, false}}};
    for (const auto &[name, continues] : expected)
    {
        std::ifstream input(kAtScenesDir.parent_path() / "continuous-scenes" / (name + ".json"));
        ASSERT_TRUE(input) << name;
        TemporaryDirectory directory;
        replay::DumpOptions options;
        options.continuous = true;
        const json turns = replay::dumpScene(json::parse(input), directory.path(), options).at("turns");
        ASSERT_EQ(turns.size(), continues.size());
        for (std::size_t index = 0; index < turns.size(); ++index)
            EXPECT_EQ(turns[index].at("continues_previous").get<bool>(), continues[index]) << name << " 第 " << index + 1 << " 轮";
    }
}

// 被 @ 与主动接话交替（ADR-056）：没有尾巴时各自接着自己上一次；尾巴里的只在那一轮
TEST(AtReplyDumpTest, ContinuousScenesTakeTurnsAndDropTheTail)
{
    const auto turnsOf = [](const std::string &name)
    {
        std::ifstream input(kAtScenesDir.parent_path() / "at-continuous-scenes" / (name + ".json"));
        EXPECT_TRUE(input) << name;
        TemporaryDirectory directory;
        return replay::dumpContinuousAtReplyScene(json::parse(input), directory.path()).at("turns");
    };
    const auto continued = [](const json &turns)
    {
        std::vector<bool> result;
        for (const json &turn : turns)
            result.push_back(turn.at("continues_same_kind").get<bool>());
        return result;
    };
    EXPECT_EQ(continued(turnsOf("at-continuous-01-takes-turns")), (std::vector<bool>{false, false, true, true, true}));

    const json turns = turnsOf("at-continuous-02-tail-is-dropped");
    EXPECT_EQ(continued(turns), (std::vector<bool>{false, false, false, false, true})) << "带过尾巴的那次不会是后来的开头";
    const auto has = [&turns](std::size_t index, const std::string &text)
    { return turns.at(index).dump().find(text) != std::string::npos; };
    for (std::size_t index = 0; index < turns.size(); ++index)
    {
        EXPECT_EQ(has(index, "豆包"), index == 0) << index;
        EXPECT_EQ(has(index, "水库钓鱼要提前办证"), index == 2) << index;
        EXPECT_FALSE(has(index, "年糕")) << "私聊里说的不自动带";
        EXPECT_FALSE(has(index, "备考")) << index;
    }
}
