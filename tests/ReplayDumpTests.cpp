#include <gtest/gtest.h>

// 离线回放的请求导出（tools/replay）：导出的必须就是真实装配拼出来的那一份。
// 不调模型；固定题库里的每个场景都要导得出来。

#include "../tools/replay/ReplayDump.h"

#include "Action/WebToolGuidance.h"
#include "Affect/AffectOptions.h"
#include "Affect/FactsCard.h"
#include "Affect/KnowledgeRecall.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextStore.h"
#include "Port/OutboundDelivery.h"
#include "Port/ToolNames.h"
#include "utils/Live.h"
#include "utils/LocalDate.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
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
    service.setSubmitTurn([](std::uint64_t) {});
    service.setOutboundRecorder([](std::uint64_t, const OutboundMessage &, const std::string &) {});
    service.setWorker([](const std::string &, const std::string &) { return std::string{}; });
    std::string contract;
    std::vector<ChatMessage> history;
    std::vector<std::string> schemas;
    service.setMainAgent([&](const std::string &note, const std::vector<ChatMessage> &messages,
                             const std::vector<std::string> &tools)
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

// 认识、群卡、人物卡、部署者事实都经真实的装配进到请求里；固定的现场日期不是对照组，认识照常带
TEST(ReplayDumpTest, KnowledgeCardsAndFactsReachTheRequest)
{
    ASSERT_FALSE(affect::holdoutDay(replay::kSceneGroup,
                                    localDateIsoOf(static_cast<std::time_t>(replay::sceneBaseTime()))))
        << "现场日期要落在“照常”的一组，否则学来的认识不会带";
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
    EXPECT_THROW(dump(scene), replay::DumpError) << "轮次不能跨到第二天：对照分组按日期算";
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
                                   std::to_string(replay::kSceneGroup) + "|" + std::to_string(turnAt), false)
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
                                   std::to_string(replay::kSceneGroup) + "|" + std::to_string(turnAt), false)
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
