#include <gtest/gtest.h>

#include "MessageFixture.h"
#include "ModelApiCaller/Dock.hpp"
#include "Persistence/ModelUsageStore.h"
#include "utils/LocalDate.h"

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

// 模型用量：Dock 每次调用报一次，ModelUsageStore 按日期、模型、标签累加；记录出错不影响调用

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

    fixture.dock.RequestChat(fixture.model, "chat-model", labelled("甲"));
    fixture.dock.RequestVision(fixture.model, "vision-model", "看图", "aGVsbG8=", "乙");
    fixture.dock.RequestDraw(fixture.model, "draw-model", "画图", "丙");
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
    fixture.dock.RequestVision(endpoint, "看图", "aGVsbG8=", "乙");
    fixture.dock.RequestDraw(endpoint, "画图", "丙");

    ASSERT_EQ(reporter.usages.size(), 3U);
    EXPECT_EQ(reporter.usages[0].label, "甲");
    EXPECT_EQ(reporter.usages[1].label, "乙");
    EXPECT_EQ(reporter.usages[2].label, "丙");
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
                const std::string label = index % 2 == 0 ? "偶" : "奇";
                for (int call = 0; call < kCallsPerThread; ++call)
                {
                    fixture.dock.RequestChat(fixture.model, "m", labelled(label));
                    store.totalsByLabel(firstDate, lastDate);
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
}

// ---------- 对话编排带的标签 ----------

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

    fixture.chat.reply(7, "在吗", std::nullopt, {}, {}, 0, nullptr, {}, "甲");
    EXPECT_EQ(labels, (std::vector<std::string>{"甲", "甲后续", "甲后续"}));

    labels.clear();
    fixture.chat.reply(7, "在吗");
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
