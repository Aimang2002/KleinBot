// 回复这条路上的“现在”都出自注入的时钟：历史过期、现场时间、工具规则里的日期、对照分组、记忆与群缓冲的时间

#include <gtest/gtest.h>

#include "LegacyKnowledgeSeed.h"
#include "MessageFixture.h"

#include "Affect/KnowledgeRecall.h"
#include "Memory/MemoryStore.h"
#include "Perception/PerceptionChannel.h"
#include "Perception/PerceptionStore.h"
#include "Port/ToolNames.h"
#include "utils/WallClock.h"

#include <cstdint>
#include <ctime>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace
{
constexpr std::uint64_t kUser = 7;
constexpr std::uint64_t kGroup = 8823; // groupAt 的群
constexpr std::int64_t kSecondsPerDay = 86400;

// 2026 年 12 月 <day> 日 <hour>:30（本地时间）
std::int64_t december(int day, int hour)
{
    std::tm local{};
    local.tm_year = 2026 - 1900;
    local.tm_mon = 11;
    local.tm_mday = day;
    local.tm_hour = hour;
    local.tm_min = 30;
    local.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&local));
}

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// 使用规则里只写拿到的日期
class DateGuidanceTool final : public Tool
{
public:
    std::string name() const override { return KleinWebSearchToolName; }
    std::string description() const override { return "测试用"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    std::string usageGuidance(GuidanceScene, const GuidanceContext &context) const override
    {
        return "今天是" + context.localDate;
    }
    ToolResult execute(const std::string &, const ToolContext &) override { return {}; }
};
} // namespace

TEST(ReplyClockTest, HistoryIsStampedAndExpiresByTheGivenClock)
{
    std::int64_t now = december(8, 9);
    const std::int64_t start = now;
    PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, nullptr, [&now] { return now; });
    const long survival = fixture.liveChat.get()->messageSurvivalSeconds;

    fixture.message.handleMessage(privateText(kUser, "第一句"));
    now = start + survival; // 刚好还没过期
    fixture.message.handleMessage(privateText(kUser, "第二句"));
    now = start + survival + 1; // 第一轮过期，第二轮还在
    fixture.message.handleMessage(privateText(kUser, "第三句"));

    ASSERT_EQ(fixture.captured.size(), 3U);
    ASSERT_EQ(fixture.captured[1].history.size(), 3U);
    EXPECT_EQ(fixture.captured[1].history[0].content, "第一句");
    ASSERT_EQ(fixture.captured[2].history.size(), 3U);
    EXPECT_EQ(fixture.captured[2].history[0].content, "第二句");
    const std::vector<TimestampedMessage> stored = fixture.store.loadAll(kUser);
    ASSERT_EQ(stored.size(), 6U);
    EXPECT_EQ(stored[0].timestamp, start);
    EXPECT_EQ(stored[1].timestamp, start);
    EXPECT_EQ(stored[5].timestamp, start + survival + 1);
}

TEST(ReplyClockTest, SceneTimeAndGuidanceDateFollowTheGivenClock)
{
    CoalesceTemporaryDirectory directory;
    const std::string factsPath = directory.path() + "/facts.md";
    std::ofstream(factsPath) << "她住在海边的小城。";
    const affect::DeployerFacts facts(factsPath);
    std::int64_t now = december(8, 9);
    PrivateMessageFixture fixture(nullptr, nullptr, &facts, nullptr, nullptr, [&now] { return now; });
    fixture.liveAffect.set(AffectOptions{true});
    fixture.tools.registerTool(std::make_unique<DateGuidanceTool>());

    fixture.message.handleMessage(groupAt("在吗"));
    now = december(9, 21);
    fixture.message.handleMessage(groupAt("在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_TRUE(contains(fixture.captured[0].history.back().content, "2026年12月8日 星期二 09:30"));
    EXPECT_TRUE(contains(fixture.captured[0].system_prompt, "今天是2026-12-08"));
    EXPECT_TRUE(contains(fixture.captured[1].history.back().content, "2026年12月9日 星期三 21:30"));
    EXPECT_TRUE(contains(fixture.captured[1].system_prompt, "今天是2026-12-09"));
}

// 对照组的日子只带教导（ADR-042）：哪一天由时钟定
TEST(ReplyClockTest, HoldoutDayFollowsTheGivenClock)
{
    const std::string learned = "当别人说加班累时，我先接一句体谅";
    CoalesceTemporaryDirectory directory;
    const std::string ledgerPath = directory.path() + "/affect.db";
    affect::KnowledgeLedger ledger(ledgerPath);
    ASSERT_TRUE(ledger.open());
    ASSERT_NE(seedLegacyKnowledge(ledgerPath, "habit", 0, 0, "learned", learned, december(1, 0)), 0);
    std::int64_t now = december(1, 12);
    PrivateMessageFixture fixture(nullptr, nullptr, nullptr, &ledger, nullptr, [&now] { return now; });
    fixture.liveAffect.set(AffectOptions{true});

    // 连着十天里两种日子都有
    constexpr int kDays = 10;
    int holdoutDays = 0;
    for (int day = 1; day <= kDays; ++day)
    {
        now = december(day, 12);
        const std::string date = (day < 10 ? "2026-12-0" : "2026-12-") + std::to_string(day);
        const bool holdout = affect::holdoutDay(kGroup, date);
        holdoutDays += holdout ? 1 : 0;
        fixture.captured.clear();
        fixture.message.handleMessage(groupAt("在吗"));
        ASSERT_EQ(fixture.captured.size(), 1U);
        EXPECT_EQ(contains(fixture.captured[0].history.back().content, learned), !holdout) << date;
    }
    EXPECT_GT(holdoutDays, 0);
    EXPECT_LT(holdoutDays, kDays);
}

TEST(ReplyClockTest, GroupBufferUsesTheGivenClockWhenAMessageHasNoTime)
{
    ObservedGroup observed;
    std::int64_t now = december(8, 9);
    GroupContextService service(&observed.state, observed.bot, &observed.store, nullptr, [&now] { return now; });

    service.observe(groupAt("没带时间的一句"));
    InboundMessage timed = groupAt("带了时间的一句");
    timed.message_timestamp = now + 5;
    service.observe(timed);
    now += 60;
    service.recordOutbound(kGroup, TextMessage{"她说的一句"});

    const std::vector<GroupMessageRecord> lines = observed.store.snapshot(kGroup);
    ASSERT_EQ(lines.size(), 3U);
    EXPECT_EQ(lines[0].timestamp, december(8, 9));
    EXPECT_EQ(lines[1].timestamp, december(8, 9) + 5);
    EXPECT_EQ(lines[2].timestamp, december(8, 9) + 60);
}

// 热词窗口两小时：没带时间的消息按时钟算新旧
TEST(ReplyClockTest, TopicWindowUsesTheGivenClockWhenAMessageHasNoTime)
{
    ObservedGroup observed;
    PerceptionStore store(observed.directory.path() + "/perception.db");
    std::int64_t now = december(8, 9);
    PerceptionChannel perception(&observed.state, &store, [&now] { return now; });

    perception.observeMessage(groupAt("水库"));
    perception.observeMessage(groupAt("水库"));
    EXPECT_TRUE(contains(perception.topicNoteFor(kGroup), "水库"));
    now += kSecondsPerDay;
    perception.observeMessage(groupAt("面包"));
    perception.observeMessage(groupAt("面包"));

    const std::string note = perception.topicNoteFor(kGroup);
    EXPECT_TRUE(contains(note, "面包")) << note;
    EXPECT_FALSE(contains(note, "水库")) << note;
}

TEST(ReplyClockTest, MemoriesAreStampedByTheGivenClock)
{
    CoalesceTemporaryDirectory directory;
    std::int64_t now = december(8, 9);
    MemoryStore store(directory.path() + "/memory.db", [&now] { return now; });
    MemoryItem item;
    item.user_id = kUser;
    item.memory_key = "plant";
    item.memory_type = "preference";
    item.canonical_text = "他在阳台养了薄荷";
    item.search_text = item.canonical_text;
    store.upsert(item);
    now += 60;
    store.upsert(item);

    const std::vector<MemoryItem> found = store.search(kUser, {"薄荷"}, 5).value();
    ASSERT_EQ(found.size(), 1U);
    EXPECT_EQ(found[0].created_at, december(8, 9));
    EXPECT_EQ(found[0].updated_at, december(8, 9) + 60);
}

TEST(ReplyClockTest, EmptyClockMeansSystemTime)
{
    const std::int64_t before = static_cast<std::int64_t>(std::time(nullptr));
    const std::int64_t read = orSystemClock({})();
    EXPECT_GE(read, before);
    EXPECT_LE(read, static_cast<std::int64_t>(std::time(nullptr)));
}
