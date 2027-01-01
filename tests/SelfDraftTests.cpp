// 离线试写“我自己的样子”（tools/replay 的 SelfMaterialExport 与 SelfDraft）：从库里取什么、不取什么，
// 导出的文件里没有号码和名字，同一份材料的请求逐字相同。库都经真正的写入口写
#include <gtest/gtest.h>

#include "../tools/replay/SelfDraft.h"
#include "../tools/replay/SelfMaterialExport.h"

#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Perception/GroupContextStore.h"
#include "Persistence/SqliteConnection.h"
#include "Persistence/SqliteStatement.h"

#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"
#include "TestTempPath.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

namespace
{
using nlohmann::json;

constexpr std::uint64_t kChattyGroup = 700000001;
constexpr std::uint64_t kPoliteGroup = 700000002;
constexpr std::uint64_t kAqing = 800000001;
constexpr std::int64_t kDay = 24 * 3600;
constexpr std::int64_t kStart = 1796000000;
const std::filesystem::path kScenesDir =
    std::filesystem::path(__FILE__).parent_path().parent_path() / "tools/replay/self-scenes";

std::string contentOf(const std::filesystem::path &path)
{
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

json sceneNamed(const std::string &name)
{
    return json::parse(contentOf(kScenesDir / (name + ".json")));
}

bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

bool mentioned(const std::vector<std::string> &notes, const std::string &part)
{
    for (const std::string &note : notes)
        if (has(note, part))
            return true;
    return false;
}

class SelfMaterialExportTest : public ::testing::Test
{
protected:
    SelfMaterialExportTest()
    {
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    ~SelfMaterialExportTest() override { std::filesystem::remove_all(directory); }

    void writeCard(std::uint64_t group, const std::string &attribute, const std::string &value)
    {
        GroupCardFixture fixture(path);
        const auto result = fixture.cards.write(group, attribute, value);
        ASSERT_TRUE(result.ok) << result.error;
    }
    void nameThePerson(const std::string &slot, const std::string &name)
    {
        MemoryStore store(path);
        ASSERT_TRUE(store.setCardSlot(kAqing, "card." + slot, name, name, 0, "", false));
    }
    void hear(std::uint64_t group, const std::string &nickname, bool self = false)
    {
        GroupContextStore store(path);
        GroupMessageRecord record;
        record.groupId = group;
        record.userId = self ? 900000001 : kAqing;
        record.nickname = nickname;
        record.text = "早";
        record.timestamp = kStart;
        record.isSelf = self;
        store.append(record);
    }
    std::int64_t learn(const std::string &kind, const std::string &text, const std::string &origin = "reflection",
                       std::uint64_t group = 0, std::uint64_t user = 0)
    {
        affect::KnowledgeLedger ledger(path);
        EXPECT_TRUE(ledger.open());
        return seedLegacyKnowledge(path, kind, group, user, text, text, kStart, 0.6, origin);
    }
    void test(std::int64_t id, const std::string &op)
    {
        affect::KnowledgeLedger ledger(path);
        ASSERT_TRUE(ledger.open());
        affect::KnowledgeChange change;
        change.op = op;
        change.targetId = id;
        change.evidence = {"decision:d1"};
        affect::KnowledgeRunContext context;
        context.origin = "reflection";
        context.evidenceExists = [](const std::string &) { return true; };
        ASSERT_EQ(ledger.apply({change}, context).written.size(), 1u);
    }
    // 在 group 里回应一次；status 为空 = 只有决策，没有执行
    void respond(std::uint64_t group, std::int64_t at, const std::string &status, const std::string &text = "在")
    {
        affect::DecisionStore decisions(path);
        ASSERT_TRUE(decisions.open());
        const std::string number = std::to_string(++responses);
        affect::DecisionRecord decision = affect::makeBaselineDecision("at_reply", group, kAqing, "", "reply");
        decision.decisionId = "dec" + number;
        decision.createdAt = at;
        ASSERT_TRUE(decisions.appendDecision(decision));
        if (status.empty())
            return;
        affect::ExecutionRecord execution;
        execution.executionId = "exe" + number;
        execution.decisionId = decision.decisionId;
        execution.createdAt = at;
        execution.status = status;
        execution.actualText = text;
        ASSERT_TRUE(decisions.appendExecution(execution));
    }
    replay::ExportedSelfMaterial exported(const std::set<int> &places = {}, const std::string &soul = "你是小满。")
    {
        return replay::exportSelfMaterial(path, soul, places);
    }

    const std::filesystem::path directory = testTempPath("self-draft");
    const std::string path = (directory / "bot.db").string();
    int responses = 0;
};
} // namespace

TEST_F(SelfMaterialExportTest, TakesOnlySpeechShapesAndNumbersThePlaces)
{
    writeCard(kPoliteGroup, "说话形态（商量办事）", "先打招呼再说事");
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    writeCard(kChattyGroup, "常玩的游戏", "下棋");
    nameThePerson("note1", "爱下棋");
    const auto material = exported().material;
    ASSERT_EQ(material.places.size(), 2u);
    EXPECT_EQ(material.places[0].number, 1);
    ASSERT_EQ(material.places[0].shapes.size(), 1u);
    EXPECT_EQ(material.places[0].shapes[0].attribute, "说话形态（平时闲聊）");
    EXPECT_EQ(material.places[0].shapes[0].value, "一句三五个字");
    EXPECT_EQ(material.places[1].shapes[0].value, "先打招呼再说事");
}

TEST_F(SelfMaterialExportTest, CountsWhatSheSaidAndHowLongSheStayed)
{
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    writeCard(kPoliteGroup, "说话形态（商量办事）", "先打招呼再说事");
    respond(kChattyGroup, kStart, "sent");
    respond(kChattyGroup, kStart + kDay, "sent");
    respond(kChattyGroup, kStart + 2 * kDay, "failed");
    respond(kChattyGroup, kStart + 2 * kDay, "sent", "");
    respond(kChattyGroup, kStart + 4 * kDay, "");
    respond(0, kStart + 9 * kDay, "sent"); // 私聊里的不算在哪个群头上
    const auto material = exported().material;
    EXPECT_EQ(material.places[0].said, 2);
    EXPECT_EQ(material.places[0].days, 5);
    EXPECT_FALSE(material.places[1].said); // 没有记录是数不出来，不是 0
    EXPECT_FALSE(material.places[1].days);
}

TEST_F(SelfMaterialExportTest, WithoutDecisionTablesTheCountsAreUnknown)
{
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    const auto result = exported();
    EXPECT_FALSE(result.material.places.at(0).said);
    EXPECT_FALSE(result.material.places.at(0).days);
    EXPECT_TRUE(mentioned(result.notes, "没有认识账本的表"));
}

TEST_F(SelfMaterialExportTest, OwnPracticesAndTaughtOnesAreKeptApart)
{
    const std::int64_t own = learn("habit", "当别人说累时，我先体谅。");
    const std::int64_t taught = learn("habit", "当别人问事时，我先给结论。", "teaching");
    const std::int64_t taughtStyle = learn("style", "当大家起哄时，我用“哈”收尾。", "teaching");
    learn("style", "当大家玩梗时，我用“（”收尾。");
    learn("habit", "只在一个群里用的做法", "reflection", kChattyGroup);
    learn("group", "这个群常下棋", "reflection", kChattyGroup);
    learn("person", "他爱下棋", "teaching", 0, kAqing);
    const std::int64_t dropped = learn("habit", "当没人理时，我追着问。");
    test(own, "confirm");
    test(own, "confirm");
    test(own, "contradict");
    test(dropped, "retire");
    const auto material = exported().material;
    ASSERT_EQ(material.practices.size(), 1u);
    EXPECT_EQ(material.practices[0].id, own);
    EXPECT_EQ(material.practices[0].held, 2);
    EXPECT_EQ(material.practices[0].failed, 1);
    ASSERT_EQ(material.taught.size(), 2u);
    EXPECT_EQ(material.taught[0].id, taught);
    EXPECT_EQ(material.taught[1].id, taughtStyle);
}

// 每一种会带出身份的来源各放一个，导出的文件里一个都不能有
TEST_F(SelfMaterialExportTest, NoGroupNumberAccountNumberOrNameLeaves)
{
    hear(kChattyGroup, "阿青本青");
    hear(kChattyGroup, "小满", true);
    hear(kPoliteGroup, "小满"); // 有人和她同名
    nameThePerson("wanted_name", "青青子");
    nameThePerson("wanted_name", "青哥哥"); // 换掉的旧称呼也认得
    nameThePerson("my_name", "老青头");
    executeSql(SqliteConnection::openExisting(path),
               "CREATE TABLE group_cache (group_id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT '');"
               "INSERT INTO group_cache VALUES (700000001, '棋友茶馆');");
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    writeCard(kChattyGroup, "说话形态（起哄玩梗）", "都跟着阿青本青起哄");
    writeCard(kPoliteGroup, "说话形态（商量办事）", "先喊青青子再说事");
    learn("habit", "当老青头说话时，我先听完。");
    learn("habit", "当青哥哥来时，我打招呼。");
    learn("habit", "当有人提 800000001 时，我不接。");
    learn("habit", "当别人说累时，我先体谅。");
    learn("habit", "当在棋友茶馆时，我少说话。", "teaching");
    respond(kChattyGroup, kStart, "sent", "阿青本青早");

    const auto result = exported({}, "你是小满。\n部署者的号是 800000001。\n你和阿青本青很熟。\n你话不多。");
    const std::string file = replay::selfMaterialJson(result.material, result.notes).dump();
    for (const std::string secret : {"700000001", "700000002", "800000001", "900000001", "阿青本青", "青青子", "青哥哥",
                                     "老青头", "棋友茶馆"})
        EXPECT_FALSE(has(file, secret)) << secret;
    EXPECT_EQ(result.material.soul, "你是小满。\n你话不多。");
    ASSERT_EQ(result.material.places.size(), 1u); // 第 2 处唯一的一项不能导出，整处都没有
    EXPECT_EQ(result.material.places[0].shapes.size(), 1u);
    EXPECT_EQ(result.material.practices.size(), 1u);
    EXPECT_TRUE(mentioned(result.notes, "有 8 段"));
}

TEST_F(SelfMaterialExportTest, PartOfThePlacesKeepTheirNumbers)
{
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    writeCard(kPoliteGroup, "说话形态（商量办事）", "先打招呼再说事");
    const auto material = exported({2}).material;
    ASSERT_EQ(material.places.size(), 1u);
    EXPECT_EQ(material.places[0].number, 2);
    EXPECT_EQ(material.places[0].shapes[0].value, "先打招呼再说事");
    EXPECT_THROW(exported({3}), replay::DumpError);
}

TEST_F(SelfMaterialExportTest, DatabaseIsOnlyRead)
{
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    learn("habit", "当别人说累时，我先体谅。");
    const std::string before = contentOf(path);
    exported();
    EXPECT_EQ(contentOf(path), before);
    EXPECT_THROW(executeSql(SqliteConnection::openReadOnly(path), "DELETE FROM affect_knowledge;"), SqliteError);
}

TEST_F(SelfMaterialExportTest, WrongFileIsAnErrorNotAnEmptyMaterial)
{
    EXPECT_THROW(exported(), SqliteError);
    EXPECT_FALSE(std::filesystem::exists(path));
    executeSql(SqliteConnection::openOrCreate(path), "CREATE TABLE other (id INTEGER);");
    EXPECT_THROW(exported(), replay::DumpError);
}

TEST_F(SelfMaterialExportTest, ExportedFileCanBeReadBack)
{
    writeCard(kChattyGroup, "说话形态（平时闲聊）", "一句三五个字");
    learn("habit", "当别人说累时，我先体谅。");
    const auto result = exported();
    const json file = replay::selfMaterialJson(result.material, result.notes);
    EXPECT_EQ(affect::selfPortraitUserPrompt(replay::selfMaterialFrom(file)),
              affect::selfPortraitUserPrompt(result.material));
}

TEST(SelfDraftTest, EverySceneGivesTheSameRequestEachTime)
{
    std::size_t scenes = 0;
    for (const auto &file : std::filesystem::directory_iterator(kScenesDir))
    {
        if (file.path().extension() != ".json")
            continue;
        ++scenes;
        const json material = json::parse(contentOf(file.path()));
        const json request = replay::selfDraftRequest(material);
        EXPECT_EQ(request.dump(), replay::selfDraftRequest(material).dump());
        EXPECT_EQ(request["system"], affect::selfPortraitSystemPrompt());
        EXPECT_EQ(request["messages"].size(), 1u);
    }
    EXPECT_GE(scenes, 3u);
}

TEST(SelfDraftTest, UnknownFieldsAreRefused)
{
    json material = sceneNamed("self-02-one-place");
    material["places"][0]["group_id"] = 1;
    EXPECT_THROW(replay::selfDraftRequest(material), replay::DumpError);
}

TEST(SelfDraftTest, SampleAnswerIsCheckedItemByItem)
{
    const json result = replay::checkSelfDraft(sceneNamed("self-03-already-has-self"), contentOf(kScenesDir / "answer-03.txt"));
    ASSERT_EQ(result["accepted"].size(), 2u);
    ASSERT_EQ(result["refused"].size(), 2u);
    EXPECT_EQ(result["refused"][0]["reason"], "一条只能写一句");
    EXPECT_EQ(result["refused"][1]["reason"], "一次至多动 2 条");
    ASSERT_EQ(result["self"].size(), 4u);
    EXPECT_EQ(result["self"][1]["from"], json::array({"第 4 处", "做法 12"}));
    EXPECT_EQ(result["self"][3]["from"], json::array({"第 2 处", "做法 40"}));
    // 结果里的 self 抄进材料，就能接着试下一次
    json next = sceneNamed("self-03-already-has-self");
    next["self"] = result["self"];
    EXPECT_NO_THROW(replay::selfDraftRequest(next));
}

TEST(SelfDraftTest, UnreadableAnswerIsAnError)
{
    EXPECT_THROW(replay::checkSelfDraft(sceneNamed("self-02-one-place"), "{\"changes\":[{"), replay::DumpError);
}

TEST(SelfDraftTest, CommandsWriteTheirFileOnlyWhenTheyWork)
{
    const std::filesystem::path directory = testTempPath("self-draft-command");
    std::filesystem::create_directories(directory);
    const std::string scene = (kScenesDir / "self-03-already-has-self.json").string();
    const std::string output = (directory / "out.json").string();
    EXPECT_TRUE(replay::isSelfDraftCommand({"--self-request", scene, output}));
    EXPECT_FALSE(replay::isSelfDraftCommand({"--reflection", scene, output}));
    EXPECT_EQ(replay::runSelfDraftCommand({"--self-check", scene, scene, output}), 1); // 材料不是回答
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_EQ(replay::runSelfDraftCommand({"--self-request", scene}), 2);
    EXPECT_EQ(replay::runSelfDraftCommand({"--self-material", "--places", "1,x", "a", "b", output}), 1);
    EXPECT_EQ(replay::runSelfDraftCommand({"--self-request", scene, output}), 0);
    EXPECT_EQ(json::parse(contentOf(output)), replay::selfDraftRequest(sceneNamed("self-03-already-has-self")));
    std::filesystem::remove_all(directory);
}
