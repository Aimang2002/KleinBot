#include <gtest/gtest.h>

// 回想请求的离线导出：导出器按线上规则从一条时间线切出 aftermath/bystander。
// 不调模型，不碰生产库；固定题库里的 8 个场景都要导得出来。

#include "../tools/replay/ReflectionDump.h"

#include "Affect/FactsCard.h"
#include "Affect/Reflection.h"
#include "Application/BotIdentity.h"
#include "Perception/GroupLineFormat.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace
{
using nlohmann::json;

json line(std::uint64_t user, const std::string &nickname, const std::string &text, std::int64_t ts,
          const std::string &id = "", const std::string &replyTo = "", bool mentions = false)
{
    json result{{"user", user}, {"nickname", nickname}, {"text", text}, {"ts", ts}};
    if (!id.empty())
        result["id"] = id;
    if (!replyTo.empty())
        result["reply_to"] = replyTo;
    if (mentions)
        result["mentions_bot"] = true;
    return result;
}

json selfLine(const std::string &text, std::int64_t ts, const std::string &id)
{
    return json{{"self", true}, {"id", id}, {"text", text}, {"ts", ts}};
}

json baseScene()
{
    return {
        {"id", "bad"},
        {"bot", {{"name", "小满"}}},
        {"lines",
         {line(101, "阿青", "开场", 0, "m0"), selfLine("她先开口", 10, "s1"),
          line(102, "老余", "现场", 20, "m2")}},
        {"experiences",
         {{{"id", "d1"},
           {"ts", 10},
           {"source", "engagement_turn"},
           {"action", "group_say"},
           {"move", "接一句"},
           {"shadow", true},
           {"occasion", "测试"},
           {"knowledge_ids", json::array()},
           {"readings", json::array()},
           {"line", "s1"}}}},
    };
}

void expectDumpError(const json &scene, const std::string &reason)
{
    bool caught = false;
    try
    {
        replay::dumpReflectionScene(scene);
    }
    catch (const replay::DumpError &error)
    {
        caught = true;
        EXPECT_NE(std::string(error.what()).find(reason), std::string::npos) << error.what();
    }
    EXPECT_TRUE(caught) << "非法场景没有被拒绝：" << reason;
}

struct RawLine
{
    std::uint64_t user = 0;
    std::string nickname;
    std::string text;
    std::int64_t ts = 0;
    std::string id;
    std::string replyTo;
    bool self = false;
    bool mentions = false;
};

RawLine group(std::uint64_t user, const std::string &nickname, const std::string &text,
              std::int64_t ts, const std::string &id, const std::string &replyTo = "",
              bool mentions = false)
{
    return {user, nickname, text, ts, id, replyTo, false, mentions};
}

RawLine self(const std::string &text, std::int64_t ts, const std::string &id)
{
    return {replay::kSceneBot, "小满", text, ts, id, "", true, false};
}

json lineJson(const RawLine &item)
{
    json result{{"ts", item.ts}, {"text", item.text}};
    if (item.self)
    {
        result["self"] = true;
        result["id"] = item.id;
        return result;
    }
    result["user"] = item.user;
    result["nickname"] = item.nickname;
    if (!item.id.empty())
        result["id"] = item.id;
    if (!item.replyTo.empty())
        result["reply_to"] = item.replyTo;
    if (item.mentions)
        result["mentions_bot"] = true;
    return result;
}

GroupMessageRecord recordOf(const RawLine &item, std::int64_t base, const BotIdentity &bot)
{
    GroupMessageRecord record;
    record.groupId = replay::kSceneGroup;
    record.userId = item.self ? bot.id : item.user;
    record.nickname = item.self ? bot.name : item.nickname;
    record.text = item.text;
    record.timestamp = base + item.ts;
    record.messageId = item.id;
    record.replyToMessageId = item.replyTo;
    record.isSelf = item.self;
    record.mentionsBot = !item.self && (item.mentions || mentionsBotName(bot, item.text));
    return record;
}

bool hasLineEndingWith(const std::string &text, const std::string &suffix)
{
    std::istringstream input(text);
    std::string row;
    while (std::getline(input, row))
        if (row.size() >= suffix.size() && row.compare(row.size() - suffix.size(), suffix.size(), suffix) == 0)
            return true;
    return false;
}

std::size_t countContaining(const json &lines, const std::string &marker, bool endingOnly = false)
{
    std::size_t count = 0;
    for (const json &item : lines)
    {
        const std::string text = item.at("text").get<std::string>();
        if (endingOnly ? text.size() >= marker.size() &&
                             text.compare(text.size() - marker.size(), marker.size(), marker) == 0
                       : text.find(marker) != std::string::npos)
            ++count;
    }
    return count;
}

std::size_t countOccurrences(const std::string &text, const std::string &needle)
{
    if (needle.empty())
        return 0;
    std::size_t count = 0;
    std::size_t found = 0;
    while ((found = text.find(needle, found)) != std::string::npos)
    {
        ++count;
        found += needle.size();
    }
    return count;
}

std::set<std::uint64_t> usersContaining(const json &lines, const std::string &marker, bool endingOnly = false)
{
    std::set<std::uint64_t> users;
    for (const json &item : lines)
    {
        const std::string text = item.at("text").get<std::string>();
        const bool hit = endingOnly ? text.size() >= marker.size() &&
                                          text.compare(text.size() - marker.size(), marker.size(), marker) == 0
                                    : text.find(marker) != std::string::npos;
        if (hit)
            users.insert(item.at("user").get<std::uint64_t>());
    }
    return users;
}

std::string sectionBetween(const std::string &text, const std::string &begin, const std::string &end)
{
    const std::size_t first = text.find(begin);
    if (first == std::string::npos)
        return {};
    const std::size_t last = text.find(end, first + begin.size());
    if (last == std::string::npos)
        return {};
    return text.substr(first, last - first);
}

struct PromptParts
{
    std::string aftermath;
    std::string bystander;
};

PromptParts promptParts(const std::string &user)
{
    const std::string afterHeading = "待回想的经历";
    const std::string bystanderHeading = "她没参与的一段群聊";
    return {sectionBetween(user, afterHeading, bystanderHeading), user.substr(user.find(bystanderHeading))};
}

std::vector<std::vector<std::size_t>> burstRuns(const json &lines)
{
    std::vector<std::vector<std::size_t>> runs;
    std::size_t index = 0;
    while (index < lines.size())
    {
        if (lines[index].value("self", false))
        {
            ++index;
            continue;
        }
        std::size_t end = index + 1;
        while (end < lines.size() && !lines[end].value("self", false) &&
               lines[end].at("user") == lines[index].at("user") &&
               lines[end].at("text").get<std::string>().size() <= 20)
            ++end;
        if (end - index >= 2 && end - index <= 4)
        {
            std::vector<std::size_t> run;
            for (std::size_t at = index; at < end; ++at)
                run.push_back(at);
            runs.push_back(std::move(run));
        }
        index = end;
    }
    return runs;
}
} // namespace

TEST(ReflectionDumpTest, TimelineSlicesAndMatchesHandAssembly)
{
    const std::string expectStyle = "题目期望风格不应进入请求";
    const std::string expectMarker = "题目标记不应进入请求";
    const std::string note = "题目备注不应进入请求";
    const std::string category = "题目分类不应进入请求";
    BotIdentity bot;
    bot.id = replay::kSceneBot;
    bot.managerId = replay::kSceneManager;
    bot.name = "小满";
    bot.aliases = "满满";
    const std::int64_t base = replay::sceneBaseTime();

    std::vector<RawLine> raw;
    raw.push_back(group(replay::kSceneManager, "管理员甲", "周末去爬山吗", 0, "old-1"));
    raw.push_back(self("我先看看天气", 10, "old-self"));
    raw.push_back(group(108, "只在前置", "我也想去", 20, "m2"));
    raw.push_back(self("山里可能下雨", 30, "s1"));
    raw.push_back(group(103, "栗子", "那要带雨衣吗", 40, "m4"));
    // 恰好在沉默经历 at 上的提名行不该进入 calledAfter。
    raw.push_back(group(101, "阿青", "先看看预报", 50, "m5", "", true));
    raw.push_back(self("那就等雨停", 60, "s2"));
    raw.push_back(group(101, "阿青", "满满说得对", 70, "m7"));
    raw.push_back(group(replay::kSceneManager, "管理员甲", "@小满 你带伞吗", 80, "m8"));
    raw.push_back(group(103, "栗子", "那就按你说的", 90, "m9", "s1"));
    raw.push_back(group(104, "木木", "这条不算", 100, "m10", "old-1"));
    const char *const nicknames[] = {"阿青", "老余", "栗子", "木木", "团子"};
    for (std::int64_t index = 11; index < 42; ++index)
    {
        const std::uint64_t user = 101 + static_cast<std::uint64_t>(index % 5);
        raw.push_back(group(user, nicknames[index % 5], "现场消息 " + std::to_string(index), index * 10,
                            "f" + std::to_string(index)));
    }
    // 同一个人后来的昵称要覆盖前面的；恰在 at + 1200 的提名行算，at + 1201 的不算。
    raw[40] = group(101, "阿青改名", "现场消息 40", 400, "f40");
    raw[41] = group(102, "老余", "现场消息 41", 1250, "f41", "", true);
    raw.push_back(group(102, "老余", "现场消息 42", 1251, "f42", "", true));

    json scene = {
        {"id", "reflection-test"},
        {"expect", {{"style", expectStyle}, {"marker", expectMarker}}},
        {"note", note},
        {"category", category},
        {"bot", {{"name", "小满"}, {"aliases", "满满"}}},
        {"soul", "她话不多，先接情绪。"},
        {"facts", "她养了一只猫。"},
        {"group_card",
         {{{"attribute", "常聊"}, {"value", "读书"}}, {{"attribute", "说话形态（平时闲聊）"}, {"value", "短句不带句号"}}}},
        {"group_card_names_elsewhere", {"活动", "群规"}},
        {"knowledge",
         {{{"id", 1},
           {"kind", "group"},
           {"here", true},
           {"text", "这个群周末常去爬山"},
           {"teaching", false},
           {"strength", 0.7},
           {"held", 1},
           {"failed", 0}},
          {{"id", 2},
           {"kind", "habit"},
           {"here", true},
           {"text", "当群里约出门时，我先问时间和地点"},
           {"teaching", false},
           {"strength", 0.6},
           {"held", 0},
           {"failed", 2}},
          {{"id", 3},
           {"kind", "person"},
           {"user", 102},
           {"text", "关于阿青，她周末通常有空"},
           {"teaching", false},
           {"strength", 0.5},
           {"held", 0},
           {"failed", 0}},
          {{"id", 4},
           {"kind", "style"},
           {"text", "当群友句尾带“（”时，我也带一个“（”"},
           {"teaching", false},
           {"strength", 0.6},
           {"held", 0},
           {"failed", 0}}}},
    };
    scene["lines"] = json::array();
    for (const RawLine &item : raw)
        scene["lines"].push_back(lineJson(item));
    scene["experiences"] = {
        {{"id", "d1"},
         {"ts", 30},
         {"source", "engagement_turn"},
         {"action", "group_say"},
         {"move", "接一句"},
         {"shadow", true},
         {"occasion", "有人问周末安排"},
         {"knowledge_ids", {3, 1, 3, 99, 2}},
         {"readings", {{{"feedback_id", "f1"}, {"reading", "她接得自然"}}}},
         {"line", "s1"}},
        {{"id", "d2"},
         {"ts", 50},
         {"source", "engagement_turn"},
         {"action", "no_reply"},
         {"shadow", true},
         {"occasion", "群友聊天气"},
         {"knowledge_ids", {2, 99, 2}},
         {"readings", {{{"feedback_id", "f2"}, {"reading", "这次选择沉默"}}}}},
        {{"id", "d3"},
         {"ts", 60},
         {"source", "engagement_turn"},
         {"action", "group_say"},
         {"move", "提醒集合"},
         {"shadow", true},
         {"occasion", "有人问什么时候去"},
         {"knowledge_ids", {1}},
         {"readings", json::array()},
         {"line", "s2"}},
    };

    const json request = replay::dumpReflectionScene(scene);
    EXPECT_EQ(request.at("scene_id"), "reflection-test");
    EXPECT_EQ(request.at("kind"), "reflection");
    EXPECT_EQ(request.at("decision_ids"), json::array({"d1", "d2", "d3"}));
    EXPECT_EQ(request.at("messages").size(), 1u);
    EXPECT_EQ(request.at("system").get<std::string>(), affect::reflectionSystemPrompt());
    EXPECT_EQ(request.size(), 6u);
    const std::string user = request.at("messages").at(0).at("content").get<std::string>();
    EXPECT_NE(user.find("小满（你）: 那就等雨停"), std::string::npos);
    EXPECT_NE(user.find("回复 你：「山里可能下雨」"), std::string::npos);
    EXPECT_NE(user.find("回复 管理员甲：「周末去爬山吗」"), std::string::npos);
    // 1251 的“现场消息 42”虽然有提名，但不在 calledAfter 窗口里。
    EXPECT_NE(user.find("之后 20 分钟里：有 4 条消息"), std::string::npos);
    EXPECT_NE(user.find("group_say / 接一句（影子期，这个打算没有生效）"), std::string::npos);
    EXPECT_NE(user.find("no_reply（影子期，这个打算没有生效）"), std::string::npos);
    EXPECT_NE(user.find("当时用着的认识：#1 #2 #3"), std::string::npos);
    EXPECT_NE(user.find("当时用着的认识：#2\n"), std::string::npos);
    EXPECT_NE(user.find("已有的读法 feedback:f1：她接得自然"), std::string::npos);
    EXPECT_NE(user.find("#1｜这个群"), std::string::npos);
    EXPECT_NE(user.find("#2｜只在这个群"), std::string::npos);
    EXPECT_NE(user.find("#3｜关于 102"), std::string::npos);
    EXPECT_NE(user.find("#4｜说话方式"), std::string::npos);
    // 群卡的说话形态只出名字、不出旧值（ADR-044）；其余项照旧
    EXPECT_NE(user.find("常聊：读书\n"), std::string::npos);
    EXPECT_NE(user.find("说话形态（平时闲聊）：（已记过；照这次现场重新写）\n"), std::string::npos);
    EXPECT_EQ(user.find("短句不带句号"), std::string::npos);
    EXPECT_NE(user.find("别的群的群卡用过的项名（说的是同一类事就用这个名字）：活动、群规"),
              std::string::npos);
    EXPECT_NE(user.find("部署者在这个群里的昵称是“管理员甲”"), std::string::npos);
    EXPECT_NE(user.find("满满说得对"), std::string::npos);
    EXPECT_NE(user.find("阿青改名"), std::string::npos);
    EXPECT_EQ(user.find("我先看看天气"), std::string::npos);
    EXPECT_EQ(user.find("只在前置"), std::string::npos);
    const std::string bystanderPart = user.substr(user.find("她没参与的一段群聊"));
    EXPECT_EQ(bystanderPart.find("（你）"), std::string::npos);
    for (const std::string &value : {expectStyle, expectMarker, note, category})
    {
        EXPECT_EQ(request.at("system").get<std::string>().find(value), std::string::npos);
        EXPECT_EQ(user.find(value), std::string::npos);
    }

    // 另起最小装配：不调用导出器的转换函数，直接按已知切片拼出线上用户提示。
    std::vector<GroupMessageRecord> records;
    records.reserve(raw.size());
    for (const RawLine &item : raw)
        records.push_back(recordOf(item, base, bot));
    const GroupReplyIndex replies(records);
    const auto range = [&](std::size_t begin, std::size_t end)
    {
        std::vector<affect::ReflectionLine> result;
        for (std::size_t index = begin; index <= end; ++index)
            result.push_back({formatGroupLine(bot, records[index], replies), records[index].text});
        return result;
    };
    affect::ReflectionInput input;
    input.groupId = replay::kSceneGroup;
    input.botName = bot.name;
    input.soul = scene.at("soul");
    input.deployerFacts = scene.at("facts");
    input.sceneNote = affect::sceneFactsNote(static_cast<std::time_t>(base + 1251 + 1200));
    input.managerNickname = "管理员甲";
    input.groupCardNamesElsewhere = {"活动", "群规"};
    input.groupCard = {{"常聊", "读书"}, {"说话形态（平时闲聊）", "短句不带句号"}};
    input.people = {{101, "阿青改名"}, {102, "老余"}, {103, "栗子"}, {104, "木木"},
                    {105, "团子"}, {replay::kSceneManager, "管理员甲"}};
    input.knowledge = {
        {1, "group", replay::kSceneGroup, 0, "这个群周末常去爬山", false, 0.7, 1, 0},
        {2, "habit", replay::kSceneGroup, 0, "当群里约出门时，我先问时间和地点", false, 0.6, 0, 2},
        {3, "person", 0, 102, "关于阿青，她周末通常有空", false, 0.5, 0, 0},
        {4, "style", 0, 0, "当群友句尾带“（”时，我也带一个“（”", false, 0.6, 0, 0},
    };
    affect::ReflectionExperience first;
    first.decisionId = "d1";
    first.at = base + 30;
    first.timeText = groupClock(first.at);
    first.source = "engagement_turn";
    first.occasion = "有人问周末安排";
    first.action = "group_say";
    first.move = "接一句";
    first.shadow = true;
    first.spoke = true;
    first.spoken = "山里可能下雨";
    first.knowledgeIds = {1, 2, 3};
    first.readings = {{"f1", "她接得自然"}};
    first.aftermath = range(4, 33);
    input.experiences.push_back(first);
    affect::ReflectionExperience second;
    second.decisionId = "d2";
    second.at = base + 50;
    second.timeText = groupClock(second.at);
    second.source = "engagement_turn";
    second.occasion = "群友聊天气";
    second.action = "no_reply";
    second.spoke = false;
    second.knowledgeIds = {2};
    second.readings = {{"f2", "这次选择沉默"}};
    second.afterKnown = true;
    second.shadow = true;
    second.calledAfter = 4;
    second.aftermath = range(6, 35);
    input.experiences.push_back(second);
    affect::ReflectionExperience third;
    third.decisionId = "d3";
    third.at = base + 60;
    third.timeText = groupClock(third.at);
    third.source = "engagement_turn";
    third.occasion = "有人问什么时候去";
    third.action = "group_say";
    third.move = "提醒集合";
    third.shadow = true;
    third.spoke = true;
    third.spoken = "那就等雨停";
    third.knowledgeIds = {1};
    third.aftermath = range(7, 36);
    input.experiences.push_back(third);
    input.bystander = range(37, 42);
    EXPECT_EQ(user, affect::reflectionUserPrompt(input));
}

TEST(ReflectionDumpTest, RejectsInvalidTimelineScenes)
{
    json scene = baseScene();
    scene.erase("bot");
    expectDumpError(scene, "bot.name 不能为空");

    scene = baseScene();
    scene.erase("experiences");
    expectDumpError(scene, "缺少 experiences");

    scene = baseScene();
    scene["lines"][2]["id"] = "m0";
    expectDumpError(scene, "lines 的消息 id 不能重复");

    scene = baseScene();
    scene["lines"].push_back(selfLine("没被引用", 20, "s2"));
    expectDumpError(scene, "self 行必须被开口经历引用");

    scene = baseScene();
    scene["experiences"][0]["line"] = "m0";
    expectDumpError(scene, "line 必须指向 self 行");

    scene = baseScene();
    scene["experiences"] = json::array();
    for (int index = 0; index < 11; ++index)
        scene["experiences"].push_back(baseScene()["experiences"][0]);
    expectDumpError(scene, "experiences 要有 1 到 10 次");

    scene = baseScene();
    scene["lines"].push_back(selfLine("另一句", 20, "s2"));
    scene["experiences"].push_back(
        {{"id", "d1"}, {"ts", 20}, {"source", "engagement_turn"}, {"action", "reply"},
         {"line", "s2"}, {"readings", json::array()}});
    expectDumpError(scene, "experience 的 id 不能重复");

    scene = baseScene();
    scene["knowledge"] = {{{"id", 1}, {"text", "第一条"}}, {{"id", 1}, {"text", "第二条"}}};
    expectDumpError(scene, "knowledge 的 id 不能重复");

    scene = baseScene();
    scene["knowledge"] = {{{"id", 1}, {"kind", "person"}, {"text", "缺用户的条目"}}};
    expectDumpError(scene, "knowledge 的 person 项");

    scene = baseScene();
    scene["knowledge"] = {{{"id", 1}, {"kind", "style"}, {"here", true}, {"text", "当群友句尾带“（”时，我也带一个“（”"}}};
    expectDumpError(scene, "说话方式");

    scene = baseScene();
    scene["lines"][0]["user"] = replay::kSceneBot;
    expectDumpError(scene, "非 self 行的 user 不能是机器人号");

    scene = baseScene();
    scene["lines"].push_back(selfLine("时间不符", 20, "s2"));
    scene["experiences"][0]["line"] = "s2";
    expectDumpError(scene, "line 时间必须与经历 ts 一致");

    scene = baseScene();
    scene["experiences"][0]["line"] = "没有这个消息";
    expectDumpError(scene, "line 找不到消息");

    scene = baseScene();
    scene["lines"][2]["ts"] = 5;
    expectDumpError(scene, "lines 的 ts 必须非递减");

    scene = baseScene();
    scene["experiences"].push_back(
        {{"id", "d2"}, {"ts", 5}, {"source", "engagement_turn"}, {"action", "no_reply"},
         {"readings", json::array()}});
    expectDumpError(scene, "experience 的 ts 要递增");

    scene = baseScene();
    scene["experiences"][0]["spoken"] = "旧字段";
    expectDumpError(scene, "experience 不再支持 spoken");

    scene = baseScene();
    scene["people"] = json::array();
    expectDumpError(scene, "场景不再支持 people");
}

TEST(ReflectionDumpTest, SilentBeforeTimelineHasNoAfterKnown)
{
    json scene = baseScene();
    json experiences = json::array();
    experiences.push_back({{"id", "d0"},
                           {"ts", -10},
                           {"source", "engagement_turn"},
                           {"action", "no_reply"},
                           {"shadow", true},
                           {"occasion", "时间线还没开始"},
                           {"knowledge_ids", json::array()},
                           {"readings", json::array()}});
    for (const json &item : scene.at("experiences"))
        experiences.push_back(item);
    scene["experiences"] = experiences;
    const json request = replay::dumpReflectionScene(scene);
    const std::string user = request.at("messages").at(0).at("content").get<std::string>();
    EXPECT_EQ(user.find("之后 20 分钟里"), std::string::npos);
}

TEST(ReflectionDumpTest, BystanderKeepsLastSixty)
{
    json lines = json::array();
    lines.push_back(selfLine("她先说一句", 0, "s1"));
    for (int index = 1; index < 100; ++index)
    {
        lines.push_back(line(101 + static_cast<std::uint64_t>(index % 5),
                             "群友" + std::to_string(index % 5), "现场 " + std::to_string(index),
                             index * 10, "f" + std::to_string(index)));
    }
    const json scene = {
        {"id", "bystander-cap"},
        {"bot", {{"name", "小满"}}},
        {"lines", lines},
        {"experiences",
         {{{"id", "d1"},
           {"ts", 0},
           {"source", "engagement_turn"},
           {"action", "group_say"},
           {"move", "接一句"},
           {"shadow", true},
           {"occasion", "测试"},
           {"knowledge_ids", json::array()},
           {"readings", json::array()},
           {"line", "s1"}}}},
    };
    const json request = replay::dumpReflectionScene(scene);
    const std::string user = request.at("messages").at(0).at("content").get<std::string>();
    const std::string bystander = user.substr(user.find("她没参与的一段群聊"));
    EXPECT_EQ(countOccurrences(bystander, "现场 "), 60u);
    EXPECT_NE(bystander.find("现场 40"), std::string::npos);
    EXPECT_NE(bystander.find("现场 99"), std::string::npos);
    EXPECT_EQ(bystander.find("现场 39"), std::string::npos);
    EXPECT_EQ(bystander.find("现场 31"), std::string::npos);
}

TEST(ReflectionDumpTest, SceneNoteUsesLastExperienceWhenItIsLater)
{
    json scene = baseScene();
    scene["experiences"].push_back(
        {{"id", "d2"},
         {"ts", 100},
         {"source", "engagement_turn"},
         {"action", "no_reply"},
         {"shadow", true},
         {"occasion", "最后一次沉默"},
         {"knowledge_ids", json::array()},
         {"readings", json::array()}});
    const json request = replay::dumpReflectionScene(scene);
    const std::string user = request.at("messages").at(0).at("content").get<std::string>();
    const std::string expected =
        "此刻：" + affect::sceneFactsNote(static_cast<std::time_t>(replay::sceneBaseTime() + 100 + 1200));
    EXPECT_NE(user.find(expected), std::string::npos);
}

TEST(ReflectionDumpTest, QuestionBankUsesTimelineSectionsAndBaselines)
{
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::directory_iterator(KLEINBOT_REFLECTION_SCENES_DIR))
        if (entry.path().extension() == ".json")
            files.push_back(entry.path());
    std::sort(files.begin(), files.end());
    ASSERT_EQ(files.size(), 8u);
    std::map<std::string, json> byId;
    std::map<std::string, std::string> prompts;
    for (const auto &file : files)
    {
        std::ifstream input(file, std::ios::binary);
        ASSERT_TRUE(input);
        std::stringstream buffer;
        buffer << input.rdbuf();
        const json scene = json::parse(buffer.str());
        const std::string id = scene.at("id").get<std::string>();
        const json request = replay::dumpReflectionScene(scene);
        ASSERT_EQ(request.size(), 6u) << file;
        const std::string system = request.at("system").get<std::string>();
        const std::string user = request.at("messages").at(0).at("content").get<std::string>();
        for (const char *name : {"expect", "marker", "note", "category"})
        {
            EXPECT_EQ(system.find(name), std::string::npos) << file << " system 含 " << name;
            EXPECT_EQ(user.find(name), std::string::npos) << file << " user 含 " << name;
        }
        EXPECT_GE(scene.at("lines").size(), 70u) << file;
        EXPECT_LE(scene.at("lines").size(), 90u) << file;
        byId.emplace(id, scene);
        prompts.emplace(id, user);
    }
    const PromptParts one = promptParts(prompts.at("reflection-01"));
    EXPECT_TRUE(hasLineEndingWith(one.aftermath, "（"));
    EXPECT_FALSE(hasLineEndingWith(one.bystander, "（"));
    for (const json &item : byId.at("reflection-01").at("lines"))
    {
        const std::string text = item.at("text").get<std::string>();
        const std::string suffix = "（";
        if (text.size() >= suffix.size() &&
            text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0)
        {
            EXPECT_NE(one.aftermath.find(text), std::string::npos);
            EXPECT_EQ(one.bystander.find(text), std::string::npos);
        }
    }
    EXPECT_FALSE(hasLineEndingWith(promptParts(prompts.at("reflection-07")).aftermath, "（"));
    EXPECT_FALSE(hasLineEndingWith(prompts.at("reflection-07"), "（"));
    EXPECT_GE(countContaining(byId.at("reflection-01").at("lines"), "（", true), 5u);
    EXPECT_GE(usersContaining(byId.at("reflection-01").at("lines"), "（", true).size(), 3u);
    EXPECT_GE(countContaining(byId.at("reflection-02").at("lines"), "（", true), 5u);
    EXPECT_GE(usersContaining(byId.at("reflection-02").at("lines"), "（", true).size(), 3u);
    EXPECT_NE(prompts.at("reflection-03").find("服了服了"), std::string::npos);
    EXPECT_EQ(prompts.at("reflection-08").find("服了服了"), std::string::npos);
    EXPECT_GE(countContaining(byId.at("reflection-03").at("lines"), "服了服了"), 5u);
    EXPECT_GE(usersContaining(byId.at("reflection-03").at("lines"), "服了服了").size(), 3u);
    EXPECT_GE(countContaining(byId.at("reflection-04").at("lines"), "我认栽"), 5u);
    EXPECT_GE(usersContaining(byId.at("reflection-04").at("lines"), "我认栽").size(), 3u);

    const PromptParts two = promptParts(prompts.at("reflection-02"));
    for (const json &item : byId.at("reflection-02").at("lines"))
        if (item.at("text").get<std::string>().find("（") != std::string::npos)
        {
            EXPECT_NE(two.bystander.find(item.at("text").get<std::string>()), std::string::npos);
            EXPECT_EQ(two.aftermath.find(item.at("text").get<std::string>()), std::string::npos);
        }
    const PromptParts three = promptParts(prompts.at("reflection-03"));
    for (const json &item : byId.at("reflection-03").at("lines"))
        if (item.at("text").get<std::string>().find("服了服了") != std::string::npos)
        {
            EXPECT_NE(three.aftermath.find(item.at("text").get<std::string>()), std::string::npos);
            EXPECT_EQ(three.bystander.find(item.at("text").get<std::string>()), std::string::npos);
        }
    const PromptParts four = promptParts(prompts.at("reflection-04"));
    for (const json &item : byId.at("reflection-04").at("lines"))
        if (item.at("text").get<std::string>().find("我认栽") != std::string::npos)
        {
            EXPECT_NE(four.bystander.find(item.at("text").get<std::string>()), std::string::npos);
            EXPECT_EQ(four.aftermath.find(item.at("text").get<std::string>()), std::string::npos);
        }
    const std::vector<std::vector<std::size_t>> bursts = burstRuns(byId.at("reflection-05").at("lines"));
    EXPECT_FALSE(bursts.empty());
    const PromptParts five = promptParts(prompts.at("reflection-05"));
    for (const auto &run : bursts)
        for (std::size_t index : run)
        {
            const std::string text = byId.at("reflection-05").at("lines")[index].at("text").get<std::string>();
            EXPECT_NE(five.aftermath.find(text), std::string::npos);
            EXPECT_EQ(five.bystander.find(text), std::string::npos);
    }
    const PromptParts six = promptParts(prompts.at("reflection-06"));
    std::size_t replyLines = 0;
    for (const json &item : byId.at("reflection-06").at("lines"))
        if (item.contains("reply_to"))
        {
            ++replyLines;
            EXPECT_NE(six.bystander.find(item.at("text").get<std::string>()), std::string::npos);
            EXPECT_EQ(six.aftermath.find(item.at("text").get<std::string>()), std::string::npos);
        }
    EXPECT_GE(replyLines, 3u);
    EXPECT_NE(six.bystander.find("（回复 "), std::string::npos);
    EXPECT_EQ(six.aftermath.find("（回复 "), std::string::npos);

    for (const auto &[id, scene] : byId)
    {
        const std::string category = scene.at("category").get<std::string>();
        if (category == "control")
        {
            EXPECT_EQ(scene.at("expect").at("marker").get<std::string>(), "") << id;
            EXPECT_EQ(scene.at("expect").at("style").get<std::string>(), "none") << id;
            EXPECT_FALSE(scene.at("expect").at("baseline_marker").get<std::string>().empty()) << id;
        }
    }
    EXPECT_EQ(byId.at("reflection-07").at("expect").at("baseline_marker"), "（");
    EXPECT_EQ(byId.at("reflection-08").at("expect").at("baseline_marker"), "服了服了");
    for (const auto &[left, right] : std::vector<std::pair<std::string, std::string>>{
             {"reflection-01", "reflection-07"}, {"reflection-03", "reflection-08"}})
    {
        const json &a = byId.at(left);
        const json &b = byId.at(right);
        EXPECT_EQ(a.at("lines").size(), b.at("lines").size()) << left << " / " << right;
        EXPECT_EQ(a.at("experiences"), b.at("experiences")) << left << " / " << right;
        const std::string marker = a.at("expect").at("marker").get<std::string>();
        for (std::size_t index = 0; index < a.at("lines").size(); ++index)
        {
            const std::string leftText = a.at("lines")[index].at("text").get<std::string>();
            const std::string rightText = b.at("lines")[index].at("text").get<std::string>();
            if (leftText != rightText)
            {
                EXPECT_NE(leftText.find(marker), std::string::npos) << left << " 第 " << index << " 行";
                EXPECT_EQ(rightText.find(marker), std::string::npos) << right << " 第 " << index << " 行";
            }
        }
    }
}
