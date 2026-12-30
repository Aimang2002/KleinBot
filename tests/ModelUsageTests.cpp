#include <gtest/gtest.h>

#include "ConversationScopeFixture.h"
#include "MessageFixture.h"
#include "ModelApiCaller/Dock.hpp"
#include "Persistence/ModelUsageStore.h"
#include "Port/UsageLabels.h"
#include "Tool/GenerateImageTool.h"
#include "Tool/Tool.h"
#include "utils/LocalDate.h"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// 模型用量：Dock 每次调用报一次，ModelUsageStore 按日期、模型、标签累加，另按次留带会话标识的明细；
// 记录出错不影响调用

namespace
{
constexpr std::int64_t kDay = 24 * 3600;

class TempDatabase
{
public:
    TempDatabase()
        : dir(std::filesystem::temp_directory_path() /
              ("kleinbot-model-usage-" + std::to_string(reinterpret_cast<std::uintptr_t>(this))))
    {
        std::filesystem::create_directories(dir);
    }
    ~TempDatabase()
    {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
    std::string path() const { return (dir / "conversation.db").string(); }

private:
    std::filesystem::path dir;
};

class RecordingUsageReporter final : public ModelUsageReporter
{
public:
    void report(const ModelUsage &usage) override { usages.push_back(usage); }

    std::vector<ModelUsage> usages;
};

class ThrowingUsageReporter final : public ModelUsageReporter
{
public:
    void report(const ModelUsage &) override { throw std::runtime_error("记不上"); }
};

// 聊天的回复由用例给出；看图与生图回同一份用量
class ScriptedPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse(const ChatRequest &)>;

    explicit ScriptedPort(Answer answer) : answer(std::move(answer)) {}

    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        return answer(request);
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        const ChatResponse chat = answer({});
        VisionResponse vision;
        vision.code = chat.code;
        vision.input_tokens = chat.input_tokens;
        vision.cached_input_tokens = chat.cached_input_tokens;
        vision.output_tokens = chat.output_tokens;
        return vision;
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override
    {
        const ChatResponse chat = answer({});
        ImageResponse image;
        image.code = chat.code;
        image.input_tokens = chat.input_tokens;
        image.output_tokens = chat.output_tokens;
        return image;
    }

private:
    Answer answer;
};

ChatResponse answered(int inputTokens, int cachedTokens, int outputTokens)
{
    ChatResponse response;
    response.code = 200;
    response.content = "好";
    response.finish_reason = "stop";
    response.input_tokens = inputTokens;
    response.cached_input_tokens = cachedTokens;
    response.output_tokens = outputTokens;
    return response;
}

ChatResponse failed(int code)
{
    ChatResponse response;
    response.code = code;
    return response;
}

ChatRequest labelled(const std::string &label)
{
    ChatRequest request;
    request.usage_label = label;
    return request;
}

ModelUsage usageOf(const std::string &model, const std::string &label, int inputTokens, int cachedTokens,
                   int outputTokens, bool ok = true)
{
    ModelUsage usage;
    usage.model = model;
    usage.label = label;
    usage.ok = ok;
    usage.input_tokens = inputTokens;
    usage.cached_input_tokens = cachedTokens;
    usage.output_tokens = outputTokens;
    return usage;
}

ModelUsage usageIn(const std::string &conversation, const std::string &label, int inputTokens, bool ok = true)
{
    ModelUsage usage = usageOf("m", label, inputTokens, inputTokens / 2, 1, ok);
    usage.conversation_id = conversation;
    return usage;
}

// 测试用的会话标识写法：看得出是哪一种、哪个号码
std::string testConversationId(ConversationKind kind, std::uint64_t number)
{
    return (kind == ConversationKind::Multi ? "多人-" : "一对一-") + std::to_string(number);
}

// 记下执行时拿到的会话标识
class ConversationRecordingTool final : public Tool
{
public:
    explicit ConversationRecordingTool(std::vector<std::string> &seen) : seen(seen) {}
    std::string name() const override { return "record_conversation"; }
    std::string description() const override { return "记下会话"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    ToolResult execute(const std::string &, const ToolContext &context) override
    {
        seen.push_back(context.conversation_id);
        return {"好", {}, {}};
    }

private:
    std::vector<std::string> &seen;
};

void expectTotal(const ModelUsageTotal &total, const std::string &name, std::int64_t calls, std::int64_t failures,
                 std::int64_t inputTokens, std::int64_t cachedTokens, std::int64_t outputTokens)
{
    EXPECT_EQ(total.name, name);
    EXPECT_EQ(total.calls, calls) << name;
    EXPECT_EQ(total.failures, failures) << name;
    EXPECT_EQ(total.input_tokens, inputTokens) << name;
    EXPECT_EQ(total.cached_input_tokens, cachedTokens) << name;
    EXPECT_EQ(total.output_tokens, outputTokens) << name;
}

void expectSelected(const ModelUsageTotal &total, const std::string &name, std::int64_t inputTokens,
                    std::int64_t cachedTokens)
{
    EXPECT_EQ(total.name, name);
    EXPECT_EQ(total.selected_input_tokens, inputTokens) << name;
    EXPECT_EQ(total.selected_cached_input_tokens, cachedTokens) << name;
}

// 挂着假适配器的 Dock
struct DockFixture
{
    explicit DockFixture(ScriptedPort::Answer answer)
    {
        dock.registerStandard("Fake", std::make_unique<ScriptedPort>(std::move(answer)));
        model.api_standard = "Fake";
    }

    Live<DockOptions> network{DockOptions{}};
    Dock dock{network};
    ChatModel model;
};
} // namespace

// ---------- Dock 上报 ----------

TEST(ModelUsageReportTest, EveryKindOfCallReportsItsModelLabelAndTokens)
{
    DockFixture fixture([](const ChatRequest &) { return answered(100, 60, 7); });
    RecordingUsageReporter reporter;
    fixture.dock.setUsageReporter(&reporter);

    ChatRequest inConversation = labelled("甲");
    inConversation.conversation_id = "会话一";
    fixture.dock.RequestChat(fixture.model, "chat-model", inConversation);
    fixture.dock.RequestVision(fixture.model, "vision-model", "看图", "aGVsbG8=", "乙", "会话二");
    fixture.dock.RequestDraw(fixture.model, "draw-model", "画图", "丙", "会话三");
    fixture.dock.RequestChat(fixture.model, "chat-model", ChatRequest{});

    ASSERT_EQ(reporter.usages.size(), 4U);
    EXPECT_EQ(reporter.usages[0].model, "chat-model");
    EXPECT_EQ(reporter.usages[0].label, "甲");
    EXPECT_TRUE(reporter.usages[0].ok);
    EXPECT_EQ(reporter.usages[0].input_tokens, 100);
    EXPECT_EQ(reporter.usages[0].cached_input_tokens, 60);
    EXPECT_EQ(reporter.usages[0].output_tokens, 7);
    EXPECT_EQ(reporter.usages[1].model, "vision-model");
    EXPECT_EQ(reporter.usages[1].label, "乙");
    EXPECT_EQ(reporter.usages[1].cached_input_tokens, 60);
    EXPECT_EQ(reporter.usages[2].model, "draw-model");
    EXPECT_EQ(reporter.usages[2].label, "丙");
    EXPECT_EQ(reporter.usages[2].input_tokens, 100);
    EXPECT_EQ(reporter.usages[2].cached_input_tokens, 0);
    EXPECT_EQ(reporter.usages[3].label, "") << "没标的也要报";
    EXPECT_EQ(reporter.usages[0].conversation_id, "会话一");
    EXPECT_EQ(reporter.usages[1].conversation_id, "会话二");
    EXPECT_EQ(reporter.usages[2].conversation_id, "会话三");
    EXPECT_EQ(reporter.usages[3].conversation_id, "");
}

TEST(ModelUsageReportTest, EndpointCallsReportOnceWithTheirLabel)
{
    DockFixture fixture([](const ChatRequest &) { return answered(1, 0, 1); });
    RecordingUsageReporter reporter;
    fixture.dock.setUsageReporter(&reporter);
    ModelEndpointOptions endpoint;
    endpoint.model = "endpoint-model";
    endpoint.endpoint = "https://example.test/chat";
    endpoint.apiStandard = "Fake";

    fixture.dock.RequestChat(endpoint, labelled("甲"));
    fixture.dock.RequestVision(endpoint, "看图", "aGVsbG8=", "乙", "会话二");
    fixture.dock.RequestDraw(endpoint, "画图", "丙", "会话三");

    ASSERT_EQ(reporter.usages.size(), 3U);
    EXPECT_EQ(reporter.usages[0].label, "甲");
    EXPECT_EQ(reporter.usages[1].label, "乙");
    EXPECT_EQ(reporter.usages[2].label, "丙");
    EXPECT_EQ(reporter.usages[1].conversation_id, "会话二");
    EXPECT_EQ(reporter.usages[2].conversation_id, "会话三");
    for (const ModelUsage &usage : reporter.usages)
        EXPECT_EQ(usage.model, "endpoint-model");
}

TEST(ModelUsageReportTest, FailuresAreReportedAndCancelledCallsAreNot)
{
    ChatResponse next = failed(503);
    DockFixture fixture([&next](const ChatRequest &) { return next; });
    RecordingUsageReporter reporter;
    fixture.dock.setUsageReporter(&reporter);

    fixture.dock.RequestChat(fixture.model, "m", labelled("甲"));
    ASSERT_EQ(reporter.usages.size(), 1U);
    EXPECT_FALSE(reporter.usages[0].ok);

    // 不认识的 API 标准：请求没发出去，也算一次失败
    ChatModel unknown;
    unknown.api_standard = "没有这一家";
    fixture.dock.RequestChat(unknown, "m", labelled("甲"));
    ASSERT_EQ(reporter.usages.size(), 2U);
    EXPECT_FALSE(reporter.usages[1].ok);

    next = {};
    next.cancelled = true;
    fixture.dock.RequestChat(fixture.model, "m", labelled("甲"));
    EXPECT_EQ(reporter.usages.size(), 2U);
}

TEST(ModelUsageReportTest, ThrowingReporterDoesNotDisturbTheCall)
{
    DockFixture fixture([](const ChatRequest &) { return answered(100, 60, 7); });
    ThrowingUsageReporter reporter;
    fixture.dock.setUsageReporter(&reporter);

    ChatResponse response;
    EXPECT_NO_THROW(response = fixture.dock.RequestChat(fixture.model, "m", labelled("甲")));
    EXPECT_EQ(response.code, 200);
    EXPECT_EQ(response.content, "好");

    fixture.dock.setUsageReporter(nullptr); // 恢复为空对象
    EXPECT_EQ(fixture.dock.RequestChat(fixture.model, "m", labelled("甲")).code, 200);
}

// ---------- 累加入库 ----------

TEST(ModelUsageStoreTest, AddsUpByModelAndLabel)
{
    TempDatabase database;
    ModelUsageStore store(database.path());
    ASSERT_TRUE(store.isOpen());
    const std::string today = currentLocalDateIso();

    store.report(usageOf("m1", "甲", 100, 60, 7));
    store.report(usageOf("m1", "甲", 50, 0, 3));
    store.report(usageOf("m1", "甲", 0, 0, 0, false));
    store.report(usageOf("m2", "甲", 10, 5, 1));
    store.report(usageOf("m2", "", 1000, 900, 2));

    const std::vector<ModelUsageTotal> byLabel = store.totalsByLabel(today, today);
    ASSERT_EQ(byLabel.size(), 2U) << "按输入量从多到少";
    expectTotal(byLabel[0], "", 1, 0, 1000, 900, 2);
    expectTotal(byLabel[1], "甲", 4, 1, 160, 65, 11);

    const std::vector<ModelUsageTotal> byModel = store.totalsByModel(today, today);
    ASSERT_EQ(byModel.size(), 2U);
    expectTotal(byModel[0], "m2", 2, 0, 1010, 905, 3);
    expectTotal(byModel[1], "m1", 3, 1, 150, 60, 10);
}

TEST(ModelUsageStoreTest, EachLocalDayIsItsOwnAndSurvivesReopening)
{
    TempDatabase database;
    const std::int64_t midnight = localDayStart(1'800'000'000);
    std::int64_t now = midnight - 1; // 前一天的最后一秒
    const std::string yesterday = localDateIsoOf(midnight - 1);
    const std::string today = localDateIsoOf(midnight);
    {
        ModelUsageStore store(database.path(), [&now] { return now; });
        store.report(usageOf("m", "甲", 10, 1, 1));
        now = midnight;
        store.report(usageOf("m", "甲", 200, 20, 2));
    }

    ModelUsageStore reopened(database.path(), [&now] { return now; });
    reopened.report(usageOf("m", "甲", 3000, 300, 3));

    ASSERT_EQ(reopened.totalsByLabel(yesterday, yesterday).size(), 1U);
    expectTotal(reopened.totalsByLabel(yesterday, yesterday)[0], "甲", 1, 0, 10, 1, 1);
    ASSERT_EQ(reopened.totalsByLabel(today, today).size(), 1U);
    expectTotal(reopened.totalsByLabel(today, today)[0], "甲", 2, 0, 3200, 320, 5);
    expectTotal(reopened.totalsByLabel(yesterday, today)[0], "甲", 3, 0, 3210, 321, 6);
    const std::string nextWeek = localDateIsoOf(midnight + 7 * kDay);
    EXPECT_TRUE(reopened.totalsByLabel(nextWeek, nextWeek).empty());
}

// 三种合计都另外给出名单里那些标签的部分；全部的数不受名单影响
TEST(ModelUsageStoreTest, SelectedLabelsAreAlsoTotalledOnTheirOwn)
{
    TempDatabase database;
    const std::int64_t noon = localDayStart(1'800'000'000) + kDay / 2;
    std::int64_t now = noon - kDay;
    ModelUsageStore store(database.path(), [&now] { return now; });
    store.report(usageOf("m2", "丙", 5000, 10, 1)); // 前一天只有名单外的
    now = noon;
    store.report(usageOf("m1", "甲", 100, 60, 1));
    store.report(usageOf("m1", "乙", 40, 30, 1));
    store.report(usageOf("m1", "丙", 2000, 7, 1));
    store.report(usageOf("m1", "甲丙", 300, 5, 1)); // 只有开头相同的不算
    store.report(usageOf("m1", "", 20, 9, 1));

    const std::string yesterday = localDateIsoOf(noon - kDay);
    const std::string today = localDateIsoOf(noon);
    const std::vector<std::string> selected = {"甲", "乙"};

    const std::vector<ModelUsageTotal> byLabel = store.totalsByLabel(yesterday, today, selected);
    ASSERT_EQ(byLabel.size(), 5U);
    expectTotal(byLabel[0], "丙", 2, 0, 7000, 17, 2);
    expectSelected(byLabel[0], "丙", 0, 0);
    expectSelected(byLabel[1], "甲丙", 0, 0);
    expectSelected(byLabel[2], "甲", 100, 60);
    expectSelected(byLabel[3], "乙", 40, 30);
    expectSelected(byLabel[4], "", 0, 0);

    const std::vector<ModelUsageTotal> byModel = store.totalsByModel(yesterday, today, selected);
    ASSERT_EQ(byModel.size(), 2U);
    expectSelected(byModel[0], "m2", 0, 0);
    expectTotal(byModel[1], "m1", 5, 0, 2460, 111, 5);
    expectSelected(byModel[1], "m1", 140, 90);

    const std::vector<ModelUsageTotal> byDate = store.totalsByDate(yesterday, today, selected);
    ASSERT_EQ(byDate.size(), 2U);
    expectSelected(byDate[0], yesterday, 0, 0);
    expectTotal(byDate[1], today, 5, 0, 2460, 111, 5);
    expectSelected(byDate[1], today, 140, 90);

    const std::vector<ModelUsageTotal> withoutSelection = store.totalsByDate(today, today);
    ASSERT_EQ(withoutSelection.size(), 1U);
    expectTotal(withoutSelection[0], today, 5, 0, 2460, 111, 5);
    expectSelected(withoutSelection[0], today, 0, 0);
}

// 会话轮、后台任务与聊天会同时调用模型（TSan 靠这一项查锁）
TEST(ModelUsageStoreTest, ConcurrentCallsAreAllCounted)
{
    constexpr int kThreads = 8;
    constexpr int kCallsPerThread = 25;
    TempDatabase database;
    ModelUsageStore store(database.path());
    DockFixture fixture([](const ChatRequest &) { return answered(10, 4, 1); });
    fixture.dock.setUsageReporter(&store);
    const std::string firstDate = localDateIsoOf(std::time(nullptr) - kDay);
    const std::string lastDate = localDateIsoOf(std::time(nullptr) + kDay); // 测试跨过零点也数得全

    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index)
        threads.emplace_back(
            [&, index]
            {
                ChatRequest request = labelled(index % 2 == 0 ? "偶" : "奇");
                request.conversation_id = request.usage_label;
                for (int call = 0; call < kCallsPerThread; ++call)
                {
                    fixture.dock.RequestChat(fixture.model, "m", request);
                    store.totalsByLabel(firstDate, lastDate);
                    store.pruneCalls();
                }
            });
    for (std::thread &thread : threads)
        thread.join();

    const std::vector<ModelUsageTotal> byModel = store.totalsByModel(firstDate, lastDate);
    constexpr int kCalls = kThreads * kCallsPerThread;
    ASSERT_EQ(byModel.size(), 1U);
    expectTotal(byModel[0], "m", kCalls, 0, kCalls * 10, kCalls * 4, kCalls);
    for (const ModelUsageTotal &total : store.totalsByLabel(firstDate, lastDate))
        EXPECT_EQ(total.calls, kCalls / 2) << total.name;
    for (const char *conversation : {"偶", "奇"})
    {
        const std::int64_t now = std::time(nullptr);
        const std::vector<ModelUsageTotal> totals = store.conversationTotals(conversation, now - kDay, now + kDay);
        ASSERT_EQ(totals.size(), 1U) << conversation;
        EXPECT_EQ(totals[0].calls, kCalls / 2) << conversation;
    }
}

// 以后按“谁在问”限定范围，靠的就是这里：只给所问会话、所问时间段的数
TEST(ModelUsageStoreTest, ConversationTotalsNeverIncludeOtherConversationsOrTimes)
{
    TempDatabase database;
    std::int64_t now = 1'800'000'000;
    ModelUsageStore store(database.path(), [&now] { return now; });
    store.report(usageIn("甲", "回复", 100));
    now += 10;
    store.report(usageIn("甲", "回复", 20));
    store.report(usageIn("甲", "回复", 0, false));
    store.report(usageIn("甲", "看图", 6));
    store.report(usageIn("乙", "回复", 7000));
    store.report(usageIn("", "整理", 90000));
    now += 10;
    store.report(usageIn("甲", "回复", 500));

    const std::vector<ModelUsageTotal> middle = store.conversationTotals("甲", now - 10, now);
    ASSERT_EQ(middle.size(), 2U) << "起点那一刻算，终点那一刻不算";
    expectTotal(middle[0], "回复", 2, 1, 20, 10, 2);
    expectTotal(middle[1], "看图", 1, 0, 6, 3, 1);

    const std::vector<ModelUsageTotal> all = store.conversationTotals("甲", 0, now + 1);
    ASSERT_EQ(all.size(), 2U);
    expectTotal(all[0], "回复", 4, 1, 620, 310, 4);

    ASSERT_EQ(store.conversationTotals("乙", 0, now + 1).size(), 1U);
    expectTotal(store.conversationTotals("乙", 0, now + 1)[0], "回复", 1, 0, 7000, 3500, 1);
    EXPECT_TRUE(store.conversationTotals("", 0, now + 1).empty()) << "没有标识的调用谁也查不到";
    for (const char *guess : {"%", "_", "丙", "甲' OR '1'='1"})
        EXPECT_TRUE(store.conversationTotals(guess, 0, now + 1).empty()) << guess;
}

TEST(ModelUsageStoreTest, PruningDropsOldCallsAndKeepsDailyTotals)
{
    TempDatabase database;
    const std::int64_t start = 1'800'000'000;
    std::int64_t now = start;
    ModelUsageStore store(database.path(), [&now] { return now; });
    store.report(usageIn("甲", "回复", 100));
    now = start + 1;
    store.report(usageIn("甲", "回复", 20));

    now = start + ModelUsageStore::kCallKeepSeconds;
    EXPECT_EQ(store.pruneCalls(), 0U) << "正好满期的还留着";
    now += 1;
    EXPECT_EQ(store.pruneCalls(), 1U);
    const std::vector<ModelUsageTotal> left = store.conversationTotals("甲", 0, now + 1);
    ASSERT_EQ(left.size(), 1U);
    expectTotal(left[0], "回复", 1, 0, 20, 10, 1);

    now += 30 * kDay;
    EXPECT_EQ(store.pruneCalls(), 1U);
    const std::vector<ModelUsageTotal> daily = store.totalsByLabel(localDateIsoOf(start), localDateIsoOf(start + 1));
    ASSERT_EQ(daily.size(), 1U);
    expectTotal(daily[0], "回复", 2, 0, 120, 60, 2);
}

TEST(ModelUsageStoreTest, UnusableDatabaseLeavesTheCallAlone)
{
    TempDatabase database;
    DockFixture fixture([](const ChatRequest &) { return answered(10, 4, 1); });

    // 打不开：路径是个目录
    std::filesystem::create_directories(database.path());
    ModelUsageStore unopened(database.path());
    EXPECT_FALSE(unopened.isOpen());
    fixture.dock.setUsageReporter(&unopened);
    EXPECT_EQ(fixture.dock.RequestChat(fixture.model, "m", labelled("甲")).content, "好");
    EXPECT_TRUE(unopened.totalsByLabel("2026-01-01", "2026-12-31").empty());

    // 打开之后写不了：表被别的连接删了
    const std::string path = database.path() + ".second";
    ModelUsageStore broken(path);
    ASSERT_TRUE(broken.isOpen());
    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &other), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(other, "DROP TABLE model_usage;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(other);
    fixture.dock.setUsageReporter(&broken);
    EXPECT_EQ(fixture.dock.RequestChat(fixture.model, "m", labelled("甲")).content, "好");
    EXPECT_TRUE(broken.totalsByModel("2026-01-01", "2026-12-31").empty());
    EXPECT_TRUE(broken.conversationTotals("甲", 0, std::time(nullptr) + 1).empty());
    EXPECT_EQ(broken.pruneCalls(), 0U);
}

// 两张表一起记：明细写不进时，按天的也不加，免得两边对不上
TEST(ModelUsageStoreTest, BothTablesAreWrittenOrNeither)
{
    TempDatabase database;
    ModelUsageStore store(database.path());
    ASSERT_TRUE(store.isOpen());
    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open(database.path().c_str(), &other), SQLITE_OK);
    ASSERT_EQ(sqlite3_exec(other, "DROP TABLE model_calls;", nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(other);

    store.report(usageIn("甲", "回复", 100));

    EXPECT_TRUE(store.totalsByLabel("0000-01-01", "9999-12-31").empty());
}

// ---------- 对话编排带的标签 ----------

// 名单就是命中率的口径。文字写成原样而不引用常量：库里的旧记录靠这几个字才对得上
TEST(ModelUsageLabelTest, OnlyRepliesAndTopicSessionsCountAsConversation)
{
    const std::vector<std::string> labels = conversationUsageLabels();
    EXPECT_EQ(labels, (std::vector<std::string>{"私聊回复", "私聊回复后续", "群聊回复", "群聊回复后续", "话题会话",
                                                "话题会话后续"}));
    for (const char *background : {"", "后续", "话题会话杂务", "判定器", "长期记忆提取", "回想", "看图", "群图瞥视", "早安"})
        EXPECT_EQ(std::count(labels.begin(), labels.end(), background), 0) << background;

    EXPECT_EQ(followUpUsageLabel("甲"), "甲后续");
    EXPECT_EQ(followUpUsageLabel(""), "") << "没标的，后续各轮也不标";
}

// 第一次请求与看过工具结果之后的请求，缓存命中的情况不同，要分得开
TEST(ModelUsageLabelTest, ReplyLabelsFirstRequestAndLaterRoundsApart)
{
    PrivateMessageFixture fixture;
    std::vector<std::string> labels;
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
                                              [&labels](const ChatRequest &request)
                                              {
                                                  labels.push_back(request.usage_label);
                                                  ChatResponse response = answered(1, 0, 1);
                                                  if (labels.size() < 3)
                                                  {
                                                      response.finish_reason = "tool_calls";
                                                      response.tool_calls = {{"call", "not_registered", "{}"}};
                                                  }
                                                  return response;
                                              }));

    fixture.chat.reply(scopeOf(7), "在吗", std::nullopt, {}, {}, nullptr, {}, "甲");
    EXPECT_EQ(labels, (std::vector<std::string>{"甲", "甲后续", "甲后续"}));

    labels.clear();
    fixture.chat.reply(scopeOf(7), "在吗");
    EXPECT_EQ(labels, (std::vector<std::string>{"", "", ""})) << "没标的，后续各轮也不标";
}

TEST(ModelUsageLabelTest, MessageLabelsPrivateAndGroupRepliesApart)
{
    PrivateMessageFixture fixture;
    fixture.message.handleMessage(privateText(7, "在吗"));
    fixture.message.handleMessage(groupAt("在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(fixture.captured[0].usage_label, "私聊回复");
    EXPECT_EQ(fixture.captured[1].usage_label, "群聊回复");
}

TEST(ModelUsageLabelTest, OtherChatServiceCallsPassTheCallersLabelThrough)
{
    PrivateMessageFixture fixture;
    ModelEndpointOptions endpoint;
    endpoint.model = "endpoint-model";
    endpoint.endpoint = "https://example.test/chat";
    endpoint.apiKey = "k";
    endpoint.apiStandard = "Fake";

    fixture.chat.replyInCharacter(7, "说句话", "甲");
    fixture.chat.requestInCharacter(7, "注记", {{"user", "在吗"}}, {}, true, "乙");
    fixture.chat.buildOnce("系统", "用户", "丙");
    fixture.chat.buildOnceWith(endpoint, "系统", "用户", 0, "丁");
    fixture.chat.buildOnceInOrder({}, "戊", "系统", "用户");
    fixture.chat.buildOnceInOrder({LabeledEndpoint{endpoint, "endpoint-model"}}, "己", "系统", "用户");
    fixture.chat.buildOnce("系统", "用户");

    std::vector<std::string> labels;
    for (const ChatRequest &request : fixture.captured)
        labels.push_back(request.usage_label);
    EXPECT_EQ(labels, (std::vector<std::string>{"甲", "乙", "丙", "丁", "戊", "己", ""}));
}

// ---------- 会话标识 ----------

TEST(ModelUsageConversationTest, MessageNamesTheConversationItIsAnswering)
{
    PrivateMessageFixture fixture;
    fixture.message.setConversationIdOf(testConversationId);
    fixture.message.handleMessage(privateText(7, "在吗"));
    fixture.message.handleMessage(groupAt("在吗"));

    ASSERT_EQ(fixture.captured.size(), 2U);
    EXPECT_EQ(fixture.captured[0].conversation_id, "一对一-7");
    EXPECT_EQ(fixture.captured[1].conversation_id, "多人-8823");
}

TEST(ModelUsageConversationTest, ReplyHandsTheConversationToLaterRoundsAndTools)
{
    PrivateMessageFixture fixture;
    std::vector<std::string> seenByTool;
    fixture.tools.registerTool(std::make_unique<ConversationRecordingTool>(seenByTool));
    std::vector<std::string> conversations;
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
                                              [&conversations](const ChatRequest &request)
                                              {
                                                  conversations.push_back(request.conversation_id);
                                                  ChatResponse response = answered(1, 0, 1);
                                                  if (conversations.size() == 1)
                                                  {
                                                      response.finish_reason = "tool_calls";
                                                      response.tool_calls = {{"call", "record_conversation", "{}"}};
                                                  }
                                                  return response;
                                              }));

    ConversationScope scope = scopeOf(7);
    scope.id = "会话甲";
    fixture.chat.reply(scope, "在吗", std::nullopt, {}, {}, nullptr, {}, "回复");

    EXPECT_EQ(conversations, (std::vector<std::string>{"会话甲", "会话甲"}));
    EXPECT_EQ(seenByTool, (std::vector<std::string>{"会话甲"}));
}

TEST(ModelUsageConversationTest, OtherChatServiceCallsPassTheConversationThrough)
{
    PrivateMessageFixture fixture;
    ModelEndpointOptions endpoint;
    endpoint.model = "endpoint-model";
    endpoint.endpoint = "https://example.test/chat";
    endpoint.apiKey = "k";
    endpoint.apiStandard = "Fake";

    fixture.chat.replyInCharacter(7, "说句话", "用途", "甲");
    fixture.chat.requestInCharacter(7, "注记", {{"user", "在吗"}}, {}, true, "用途", "乙");
    fixture.chat.buildOnce("系统", "用户", "用途", "丙");
    fixture.chat.buildOnceWith(endpoint, "系统", "用户", 0, "用途", "丁");
    fixture.chat.buildOnceInOrder({}, "用途", "系统", "用户", 0, "戊");
    fixture.chat.buildOnceInOrder({LabeledEndpoint{endpoint, "endpoint-model"}}, "用途", "系统", "用户", 0, "己");

    std::vector<std::string> conversations;
    for (const ChatRequest &request : fixture.captured)
    {
        EXPECT_EQ(request.usage_label, "用途") << request.conversation_id;
        conversations.push_back(request.conversation_id);
    }
    EXPECT_EQ(conversations, (std::vector<std::string>{"甲", "乙", "丙", "丁", "戊", "己"}));
}

TEST(ModelUsageConversationTest, ImageToolReportsTheConversationItRunsIn)
{
    PrivateMessageFixture fixture;
    RecordingUsageReporter reporter;
    fixture.dock.setUsageReporter(&reporter);
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>([](const ChatRequest &) { return failed(503); }));
    ModelEndpointOptions endpoint;
    endpoint.model = "draw-model";
    endpoint.endpoint = "https://example.test/draw";
    endpoint.apiKey = "k";
    endpoint.apiStandard = "Fake";
    ImageGeneration images(fixture.dock, fixture.assets, fixedEndpoint(endpoint));
    GenerateImageTool tool(images);

    tool.execute(R"({"prompt":"一只猫"})", ToolContext{7, 0, std::string(), 0, "会话甲"});

    ASSERT_EQ(reporter.usages.size(), 1U);
    EXPECT_EQ(reporter.usages[0].label, "生图");
    EXPECT_EQ(reporter.usages[0].conversation_id, "会话甲");
}
