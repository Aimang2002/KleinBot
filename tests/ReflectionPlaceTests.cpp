#include <gtest/gtest.h>

#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/ReflectionWording.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupReflectionScene.h"
#include "Perception/ReflectionService.h"
#include "Persistence/LearningBacklog.h"
#include "utils/LocalDate.h"

#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// 回想的单位是场合：同一套调度、进度、积压与写账本，接上另一种场合（这里用假的一对一）也照样走
namespace
{
constexpr std::uint64_t kBot = 987654321;
constexpr std::uint64_t kAqing = 20002;
constexpr std::int64_t kMinute = 60;
constexpr std::int64_t kHour = 3600;

// 故意用同一个号：群号与对方的号相同时，也得是两处
constexpr std::uint64_t kSameNumber = 800000002;
const affect::ReflectionPlace kGroupPlace{ConversationKind::Multi, kSameNumber};
const affect::ReflectionPlace kDirectPlace{ConversationKind::Direct, kSameNumber};

// 一对一：没有卡片、没有她没参与的现场、没有只在这里算数的认识，所以那几样都不覆盖、不填
class FakeDirectScene : public affect::ReflectionScene
{
public:
    std::vector<affect::DecisionRecord> made;
    std::vector<GroupMessageRecord> said;

    ConversationKind kind() const override { return ConversationKind::Direct; }
    const affect::ReflectionWording &wording() const override
    {
        static const affect::ReflectionWording wording = []
        {
            affect::ReflectionWording text;
            text.opening = "【一对一的开头】";
            text.untrustedNote = "【一对一的收尾】";
            text.placeIdLead = "对方的号：";
            return text;
        }();
        return wording;
    }
    std::vector<std::uint64_t> places() const override
    {
        return made.empty() ? std::vector<std::uint64_t>() : std::vector<std::uint64_t>{kSameNumber};
    }
    std::vector<affect::DecisionRecord> decisions(std::uint64_t, std::int64_t after, std::int64_t until, std::size_t,
                                                  const std::string &) const override
    {
        std::vector<affect::DecisionRecord> found;
        for (const affect::DecisionRecord &decision : made)
            if (decision.createdAt > after && decision.createdAt <= until)
                found.push_back(decision);
        return found;
    }
    std::vector<GroupMessageRecord> lines(std::uint64_t) const override { return said; }
};

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-place-XXXXXX";
        if (mkdtemp(pattern.data()) != nullptr)
            directory = pattern;
    }
    ~TemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }
    std::string file(const std::string &name) const { return directory + "/" + name; }

private:
    std::string directory;
};

struct TwoPlaces
{
    TemporaryDirectory directory;
    std::int64_t now = static_cast<std::int64_t>(localDayStart(1'800'000'000)) + 10 * kHour;
    Live<AffectOptions> affect{AffectOptions{true, "judge", false, ""}};
    Live<BotIdentity> identity{BotIdentity{kBot, 10001, "Klein"}};
    affect::DecisionStore store{directory.file("conversation.db")};
    affect::DecisionRecorder recorder{store, affect, [this] { return now; }};
    affect::KnowledgeLedger ledger{directory.file("conversation.db"), [this] { return now; }};
    GroupContextStore groups{directory.file("conversation.db")};
    LearningBacklog backlog{directory.file("backlog.db"), [this] { return now; }};
    GroupCardFixture facts{directory.file("memory.db")};
    affect::GroupReflectionScene groupScene{store, &groups};
    FakeDirectScene directScene;

    std::string reply = "{\"readings\":[]}"; // 模型回什么；空 = 没返回
    std::function<void()> duringCall;
    std::vector<std::string> systems;
    std::vector<std::string> users;
    std::vector<std::optional<affect::ReflectionPlace>> askedFor;
    affect::ReflectionService service{
        store, recorder, ledger, {&groupScene, &directScene}, affect, identity,
        [this](const std::optional<affect::ReflectionPlace> &place) -> affect::ReflectionService::Target
        {
            askedFor.push_back(place);
            return {[this](const std::string &system, const std::string &user, const std::string &)
                    {
                        if (duringCall)
                            duringCall();
                        systems.push_back(system);
                        users.push_back(user);
                        return affect::ReflectionService::Answer{reply, ""};
                    },
                    "fake-reflect"};
        },
        [this] { return now; }};

    TwoPlaces()
    {
        EXPECT_TRUE(recorder.enabled()); // 打开决策库
        EXPECT_TRUE(ledger.open());
        groupScene.setGroupCards(&facts.cards);
        service.setBacklog(&backlog);
    }

    // 在那里说了一句，对方接了一句；返回决策号
    std::string speak(const affect::ReflectionPlace &place, std::int64_t at)
    {
        const bool inGroup = place.kind == ConversationKind::Multi;
        affect::DecisionRecord decision;
        decision.source = inGroup ? "engagement_turn" : "direct_reply";
        decision.groupId = inGroup ? place.id : 0;
        decision.createdAt = at;
        decision.plan.action = "reply";
        decision.decisionId = recorder.recordDecision(decision);
        affect::ExecutionRecord execution;
        execution.executionId = affect::DecisionRecorder::newExecutionId();
        execution.decisionId = decision.decisionId;
        execution.createdAt = at;
        execution.status = "sent";
        execution.actualText = "辛苦了";
        EXPECT_TRUE(recorder.recordExecution(execution));

        GroupMessageRecord answer;
        answer.groupId = place.id;
        answer.userId = kAqing;
        answer.nickname = "阿青";
        answer.text = inGroup ? "群里接的一句" : "私下接的一句";
        answer.timestamp = at + kMinute;
        if (inGroup)
            groups.append(answer);
        else
        {
            directScene.made.push_back(decision);
            directScene.said.push_back(answer);
        }
        return decision.decisionId;
    }

    std::size_t stored(ConversationKind kind) { return backlog.list(affect::backlogKind(kind)).value().size(); }
};

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}
} // namespace

// 库里已有的群进度与积压都按老名字存着，改了就认不出来
TEST(ReflectionPlaceTest, AGroupKeepsItsStoredNamesAndAPrivateChatHasItsOwn)
{
    EXPECT_EQ(affect::progressKey({ConversationKind::Multi, 7}), "affect.reflection.7");
    EXPECT_EQ(affect::progressKey({ConversationKind::Direct, 7}), "affect.reflection.private.7");
    EXPECT_STREQ(affect::backlogKind(ConversationKind::Multi), "reflection");
    EXPECT_STREQ(affect::backlogKind(ConversationKind::Direct), "reflection.private");
    EXPECT_EQ(affect::placeLabel({ConversationKind::Multi, 7}), "群 7");
    EXPECT_EQ(affect::placeLabel({ConversationKind::Direct, 7}), "私聊 7");
}

TEST(ReflectionPlaceTest, TheSameNumberInAGroupAndAPrivateChatIsTwoPlaces)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - 7 * kHour);
    world.speak(kDirectPlace, world.now - 7 * kHour + kMinute);
    EXPECT_EQ(world.service.duePlaces(world.now), (std::vector<affect::ReflectionPlace>{kGroupPlace, kDirectPlace}));

    EXPECT_TRUE(world.service.runNow(kGroupPlace, false).ran);
    EXPECT_TRUE(contains(world.users.back(), "群里接的一句"));
    EXPECT_FALSE(contains(world.users.back(), "私下接的一句"));
    EXPECT_EQ(world.askedFor.back(), kGroupPlace);
    EXPECT_EQ(world.service.duePlaces(world.now), std::vector<affect::ReflectionPlace>{kDirectPlace});
    EXPECT_EQ(world.service.progressOf(kDirectPlace).cursor, 0);

    EXPECT_TRUE(world.service.runNow(kDirectPlace, false).ran);
    EXPECT_TRUE(contains(world.users.back(), "私下接的一句"));
    EXPECT_FALSE(contains(world.users.back(), "群里接的一句"));
    EXPECT_EQ(world.askedFor.back(), kDirectPlace);
    EXPECT_EQ(world.service.progressOf(kDirectPlace).cursor, world.now - 7 * kHour + kMinute);
    EXPECT_EQ(world.service.progressOf(kGroupPlace).cursor, world.now - 7 * kHour);
    EXPECT_TRUE(world.service.duePlaces(world.now).empty());
}

// 队列也按场合去重：同一个号的两处各排一次，都会跑到
TEST(ReflectionPlaceTest, BothPlacesAreQueuedAndRun)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    EXPECT_EQ(world.service.requestNow(std::nullopt).scheduled, 2u);
    EXPECT_EQ(world.service.requestNow(kDirectPlace).waiting, 1u);

    world.service.start();
    const auto bothDone = [&world]
    { return world.service.progressOf(kGroupPlace).lastRun != 0 && world.service.progressOf(kDirectPlace).lastRun != 0; };
    for (int tries = 0; tries < 1000 && !bothDone(); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    world.service.shutdown();
    EXPECT_TRUE(bothDone());
    EXPECT_EQ(world.users.size(), 2u);
}

// 没有卡片、没有旁观的场合：提示词里没有那两段；模型硬给了卡片也没处写，不算挡掉；做法照样写成到处都算的
TEST(ReflectionPlaceTest, APlaceWithoutACardOrBystandersHasNoSuchSections)
{
    TwoPlaces world;
    const std::string id = world.speak(kDirectPlace, world.now - kHour);
    world.reply = nlohmann::json{
        {"readings", {{{"decision_id", id}, {"reading", "这次接住了"}, {"polarity", "good"}, {"confidence", 0.8}}}},
        {"changes", {{{"op", "add"}, {"text", "当别人说累时，我先体谅"}, {"search_text", "累"}}}},
        {"group_card", {{{"attribute", "常聊的话题"}, {"value", "加班"}}}}}
                      .dump();
    const affect::ReflectionReport report = world.service.runNow(kDirectPlace, false);
    EXPECT_TRUE(report.skipped.empty()) << report.skipped;
    EXPECT_EQ(report.readings, 1u);
    EXPECT_EQ(report.written, 1u);
    EXPECT_EQ(report.cardWritten, 0u);
    EXPECT_EQ(report.rejected, 0u);
    EXPECT_TRUE(world.facts.cards.load(kSameNumber).empty());
    ASSERT_EQ(world.ledger.query({}).size(), 1u);
    EXPECT_EQ(world.ledger.query({}).front().scopeGroup, 0u);

    const std::string &system = world.systems.back();
    EXPECT_EQ(system.rfind("【一对一的开头】", 0), 0u);
    EXPECT_TRUE(contains(system, "【一对一的收尾】"));
    EXPECT_TRUE(contains(system, "\"why\":\"…\"}]}\n\nreadings")) << "没有卡片那一项时，格式仍是完整的 JSON";
    EXPECT_FALSE(contains(system, "group_card"));
    EXPECT_FALSE(contains(system, "没参与"));
    const std::string &user = world.users.back();
    EXPECT_TRUE(contains(user, "对方的号：" + std::to_string(kSameNumber)));
    EXPECT_FALSE(contains(user, "群卡"));
    EXPECT_FALSE(contains(user, "没参与"));
    // 整段都没有，不是只少了标题
    EXPECT_TRUE(contains(user, "其中的“我”指她）：\n（还没有）\n\n在场的人"));
    const std::string lastLine = "私下接的一句\n";
    EXPECT_EQ(user.substr(user.size() - lastLine.size()), lastLine);
}

// 挂在某个群上的旧认识只在那个群里看得到：号码恰好相同的私聊看不到
TEST(ReflectionPlaceTest, KnowledgeOfAGroupIsNotShownInAPrivateChatWithTheSameNumber)
{
    TwoPlaces world;
    const std::string path = world.directory.file("conversation.db");
    ASSERT_NE(seedLegacyKnowledge(path, "habit", kSameNumber, 0, "k1", "在这里少说两句", world.now - 2 * kHour), 0);
    ASSERT_NE(seedLegacyKnowledge(path, "habit", 0, 0, "k2", "别人说累就先体谅", world.now - 2 * kHour), 0);
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);

    ASSERT_TRUE(world.service.runNow(kGroupPlace, false).ran);
    EXPECT_TRUE(contains(world.users.back(), "在这里少说两句"));
    EXPECT_TRUE(contains(world.users.back(), "别人说累就先体谅"));
    ASSERT_TRUE(world.service.runNow(kDirectPlace, false).ran);
    EXPECT_FALSE(contains(world.users.back(), "在这里少说两句"));
    EXPECT_TRUE(contains(world.users.back(), "别人说累就先体谅"));

    EXPECT_EQ(world.service.forget(kDirectPlace).knowledge, 0u);
    EXPECT_EQ(world.ledger.query({}).size(), 2u) << "忘掉私聊不删群的";
}

// 没成的请求按场合各存各的，到点都补得上
TEST(ReflectionPlaceTest, EachPlaceHasItsOwnBacklogAndAllOfItIsReplayed)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    world.reply.clear();
    EXPECT_NE(world.service.runNow(kGroupPlace, false).backlogId, 0);
    EXPECT_NE(world.service.runNow(kDirectPlace, false).backlogId, 0);
    EXPECT_EQ(world.stored(ConversationKind::Multi), 1u);
    EXPECT_EQ(world.stored(ConversationKind::Direct), 1u);

    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    world.reply = "{\"readings\":[]}";
    EXPECT_TRUE(world.service.replayDue().skipped.empty());
    EXPECT_EQ(world.askedFor.back(), kGroupPlace);
    EXPECT_TRUE(world.service.replayDue().skipped.empty());
    EXPECT_EQ(world.askedFor.back(), kDirectPlace);
    EXPECT_TRUE(contains(world.users.back(), "私下接的一句"));
    EXPECT_EQ(world.service.replayDue().skipped, "没有到点的积压");
}

// 在私聊里回想改不到挂在同号群上的认识
TEST(ReflectionPlaceTest, APrivateChatCannotChangeKnowledgeOfTheGroupWithTheSameNumber)
{
    TwoPlaces world;
    const std::int64_t id = seedLegacyKnowledge(world.directory.file("conversation.db"), "habit", kSameNumber, 0, "k1",
                                                "在这里少说两句", world.now - 2 * kHour);
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    world.reply = nlohmann::json{{"changes", {{{"op", "retire"}, {"id", id}}}}}.dump();
    EXPECT_EQ(world.service.runNow(kDirectPlace, false).rejected, 1u);
    EXPECT_EQ(world.ledger.find(id)->status, "active");
    EXPECT_EQ(world.service.runNow(kGroupPlace, false).written, 1u);
    EXPECT_EQ(world.ledger.find(id)->status, "retired");
}

// 只有一对一那边有到点的积压时，定时检查也会排上
TEST(ReflectionPlaceTest, TheTimerPicksUpBacklogOfAnyPlace)
{
    TwoPlaces world;
    world.speak(kDirectPlace, world.now - kHour);
    world.reply.clear();
    ASSERT_NE(world.service.runNow(kDirectPlace, false).backlogId, 0);
    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    world.reply = "{\"readings\":[]}";
    world.service.start();
    world.service.pump(world.now);
    for (int tries = 0; tries < 300 && world.stored(ConversationKind::Direct) != 0; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    world.service.shutdown();
    EXPECT_EQ(world.stored(ConversationKind::Direct), 0u);
}

// 整理合并出的正文里不许写人：只在私聊里出现过的昵称也挡得住
TEST(ReflectionPlaceTest, ConsolidationRefusesNicknamesSeenInAnyPlace)
{
    TwoPlaces world;
    const std::int64_t id = seedLegacyKnowledge(world.directory.file("conversation.db"), "habit", 0, 0, "k1",
                                                "别人说累就先体谅", world.now - 2 * kHour);
    world.reply = nlohmann::json{
        {"merges", {{{"from", {id}}, {"text", "当阿青喊累时，我先接一句体谅"}, {"search_text", "累 体谅"}}}}}
                      .dump();
    EXPECT_EQ(world.service.proposeNow().rejected, 0u) << "没人叫这个名字时看不出是昵称";
    world.speak(kDirectPlace, world.now - kHour);
    EXPECT_EQ(world.service.proposeNow().rejected, 1u);
}

// 排在前面的场合一直补不上时，不会把后面的堵住
TEST(ReflectionPlaceTest, ABacklogThatKeepsFailingDoesNotBlockTheOtherPlace)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    world.reply.clear();
    world.service.runNow(kGroupPlace, false);
    world.service.runNow(kDirectPlace, false);

    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    EXPECT_EQ(world.service.replayDue().skipped, "模型没有返回");
    EXPECT_EQ(world.askedFor.back(), kGroupPlace);
    EXPECT_EQ(world.service.replayDue().skipped, "模型没有返回");
    EXPECT_EQ(world.askedFor.back(), kDirectPlace);
}

// 忘掉一处只动那一处：另一处同一个号的进度、积压都还在
TEST(ReflectionPlaceTest, ForgettingAPrivateChatLeavesTheGroupWithTheSameNumberAlone)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    world.reply.clear();
    world.service.runNow(kGroupPlace, false);
    world.service.runNow(kDirectPlace, false);
    ASSERT_TRUE(world.facts.cards.write(kSameNumber, "常聊的话题", "加班").ok);
    const std::int64_t groupCursor = world.service.progressOf(kGroupPlace).cursor;

    const affect::GroupForgetResult forgotten = world.service.forget(kDirectPlace);
    EXPECT_EQ(forgotten.knowledge, 0u);
    EXPECT_EQ(forgotten.card, 0u);
    EXPECT_EQ(forgotten.backlog, 1u);
    EXPECT_FALSE(forgotten.cardOff);
    EXPECT_EQ(world.service.progressOf(kDirectPlace).cursor, world.now);
    EXPECT_EQ(nlohmann::json::parse(world.ledger.readMeta(affect::progressKey(kDirectPlace)))["cursor"], world.now);
    EXPECT_EQ(world.stored(ConversationKind::Direct), 0u);

    EXPECT_EQ(world.service.progressOf(kGroupPlace).cursor, groupCursor);
    EXPECT_EQ(world.stored(ConversationKind::Multi), 1u);
    EXPECT_EQ(world.facts.cards.load(kSameNumber).size(), 1u);
}

// 正在回想时被忘掉的只作废那一处的结果
TEST(ReflectionPlaceTest, OnlyTheForgottenPlaceLosesTheRunInProgress)
{
    TwoPlaces world;
    world.speak(kGroupPlace, world.now - kHour);
    world.speak(kDirectPlace, world.now - kHour);
    world.duringCall = [&world] { world.service.forget(kDirectPlace); };
    EXPECT_TRUE(world.service.runNow(kGroupPlace, false).skipped.empty());
    world.speak(kDirectPlace, world.now + kMinute);
    world.now += kHour;
    EXPECT_EQ(world.service.runNow(kDirectPlace, false).skipped, "这个私聊在回想期间被忘掉了");
}

// 组合根没接的场合不能悄悄当成别的场合
TEST(ReflectionPlaceTest, APlaceWhoseKindIsNotWiredIsAnError)
{
    TwoPlaces world;
    affect::ReflectionService groupsOnly{world.store, world.recorder, world.ledger, {&world.groupScene},
                                         world.affect, world.identity, {}, [&world] { return world.now; }};
    EXPECT_THROW(groupsOnly.runNow(kDirectPlace, false), std::logic_error);
}
