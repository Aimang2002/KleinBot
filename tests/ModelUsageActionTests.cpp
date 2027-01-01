// 在管理员私聊里查模型用量（query_model_usage，#62）：谁能用、看得到哪些会话、各部分的数算得对不对。
// 号码与对话都是编的；时间全部注入

#include <gtest/gtest.h>

#include "Action/ModelUsageAction.h"
#include "Application/ToolLoop.h"
#include "MessageFixture.h"
#include "Persistence/ModelUsageStore.h"
#include "Port/ToolNames.h"
#include "Tool/ActionTool.h"
#include "utils/LocalDate.h"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

namespace
{
constexpr std::uint64_t kManager = 1; // PrivateMessageFixture 里的管理员
constexpr std::uint64_t kFriend = 7;
constexpr std::uint64_t kGroup = 8823;
constexpr std::int64_t kDay = 24 * 3600;

const std::string kManagerChat = testConversationIdOf(ConversationKind::Direct, kManager);
const std::string kFriendChat = testConversationIdOf(ConversationKind::Direct, kFriend);
const std::string kGroupChat = testConversationIdOf(ConversationKind::Multi, kGroup);

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// 2027-01-14 12:00，运行机器的本地时间
std::int64_t noon()
{
    std::tm local{};
    local.tm_year = 2027 - 1900;
    local.tm_mday = 14;
    local.tm_hour = 12;
    local.tm_isdst = -1;
    return static_cast<std::int64_t>(std::mktime(&local));
}

std::string dateOf(std::int64_t at)
{
    return localDateIsoOf(static_cast<std::time_t>(at));
}

// 从别的连接删掉一张表，之后读它就会出错
void dropTable(const std::string &path, const std::string &table)
{
    sqlite3 *db = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(db, ("DROP TABLE " + table + ";").c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
}

class ModelUsageActionTest : public ::testing::Test
{
protected:
    ModelUsageActionTest() { chat.tools.registerTool(std::make_unique<ActionTool>(action)); }

    void record(const std::string &conversation, const std::string &label, int input, int cached, int output,
                bool ok = true)
    {
        ModelUsage call;
        call.model = "m";
        call.label = label;
        call.conversation_id = conversation;
        call.ok = ok;
        call.input_tokens = input;
        call.cached_input_tokens = cached;
        call.output_tokens = output;
        usage.report(call);
    }
    void recordAt(std::int64_t at, const std::string &label, int input)
    {
        const std::int64_t before = std::exchange(now, at);
        record(kFriendChat, label, input, 0, 1);
        now = before;
    }
    void managerSays(const std::string &text) { chat.session.appendMessage(kManager, "user", text, kManagerChat); }

    std::string query(const nlohmann::json &arguments = nlohmann::json::object())
    {
        return queryWith(action, arguments);
    }
    static std::string queryWith(ModelUsageAction &action, const nlohmann::json &arguments)
    {
        ActionContext context;
        context.user_id = kManager;
        context.conversation_id = kManagerChat;
        const ActionResult result = action.execute(arguments, context);
        EXPECT_FALSE(result.terminal) << "要由她自己转述，不能原样发出去";
        return result.content;
    }
    // 结果的第几行：0 = 当前这段私聊，2 = 私聊合计，3 = 群聊合计
    static std::string lineOf(const std::string &text, int index)
    {
        std::size_t start = 0;
        for (; index > 0; --index)
            start = text.find('\n', start) + 1;
        return text.substr(start, text.find('\n', start) - start);
    }

    std::int64_t now = noon();
    const WallClock clock = [this] { return now; };
    PrivateMessageFixture chat{nullptr, nullptr, nullptr, nullptr, nullptr, clock, true};
    const std::string path = chat.directory.path() + "/usage.db";
    ModelUsageStore usage{path, clock};
    ModelUsageAction action{chat.session, &usage, clock};
};

// 第一次请求就点名要这个工具，拿到结果后说一句话。每次请求都报用量
class AsksForUsagePort final : public LLMPort
{
public:
    explicit AsksForUsagePort(std::vector<ChatRequest> &captured) : captured(captured) {}

    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        captured.push_back(request);
        ChatResponse response;
        response.code = 200;
        response.input_tokens = 1000;
        response.cached_input_tokens = 750;
        response.output_tokens = 20;
        if (request.history.back().role == "tool")
        {
            response.content = "好";
            response.finish_reason = "stop";
            return response;
        }
        response.finish_reason = "tool_calls";
        response.tool_calls = {{"c1", KleinQueryModelUsageToolName, "{}"}};
        return response;
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    std::vector<ChatRequest> &captured;
};

// 一条消息从进来到回复：给模型的工具表里有没有它，以及模型点了它之后拿到什么
struct AskedOnce
{
    bool offered = false;
    std::string toolResult;
};

AskedOnce askOnce(PrivateMessageFixture &chat, const InboundMessage &message)
{
    chat.captured.clear();
    chat.message.handleMessage(message);
    AskedOnce asked;
    if (chat.captured.size() != 2)
    {
        ADD_FAILURE() << "应当请求两次，实际 " << chat.captured.size();
        return asked;
    }
    const std::vector<std::string> &tools = chat.captured[0].tools;
    asked.offered = std::any_of(tools.begin(), tools.end(), [](const std::string &schema)
                                { return contains(schema, KleinQueryModelUsageToolName); });
    asked.toolResult = chat.captured[1].history.back().content;
    return asked;
}
} // namespace

// ---------- 谁能用 ----------

TEST_F(ModelUsageActionTest, OfferedOnlyInTheManagersPrivateChat)
{
    EXPECT_EQ(chat.tools.namesIn(ToolVenue::ManagerPrivate), std::vector<std::string>{KleinQueryModelUsageToolName});
    EXPECT_TRUE(chat.tools.namesIn(ToolVenue::Private).empty());
    EXPECT_TRUE(chat.tools.namesIn(ToolVenue::Group).empty());
    EXPECT_TRUE(action.usageGuidance(GuidanceScene::Conversation, {}).empty()) << "不往系统提示里加规则";

    ModelUsageAction notWired(chat.session, nullptr, clock);
    EXPECT_FALSE(ActionTool(notWired).available());
}

// 整条回复路径走一遍：别人的私聊、群里（管理员自己 @ 也一样）硬点它也不执行
TEST_F(ModelUsageActionTest, CallingItAnywhereElseIsRefused)
{
    chat.dock.registerStandard("Fake", std::make_unique<AsksForUsagePort>(chat.captured));
    chat.dock.setUsageReporter(&usage);

    const AskedOnce manager = askOnce(chat, privateText(kManager, "今天命中率多少"));
    EXPECT_TRUE(manager.offered);
    EXPECT_TRUE(contains(manager.toolResult, "请求 1 次，输入 1000 token，其中命中缓存 750 token，输出 20 token，命中率 75.0%"))
        << manager.toolResult;

    InboundMessage managerInGroup = groupAt("今天命中率多少");
    managerInGroup.user_id = kManager;
    for (const InboundMessage &message :
         {privateText(kFriend, "今天命中率多少"), groupAt("今天命中率多少"), managerInGroup})
    {
        const AskedOnce other = askOnce(chat, message);
        EXPECT_FALSE(other.offered);
        EXPECT_EQ(other.toolResult, std::string("错误：未知工具 ") + KleinQueryModelUsageToolName);
    }
    chat.dock.setUsageReporter(nullptr);
}

// 就算工具表给错了，工具循环按调用者再挡一道
TEST_F(ModelUsageActionTest, NonManagersLackPermissionEvenIfOffered)
{
    ChatResponse wantsTool;
    wantsTool.code = 200;
    wantsTool.finish_reason = "tool_calls";
    wantsTool.tool_calls = {{"c1", KleinQueryModelUsageToolName, "{}"}};
    ToolContext context;
    context.user_id = kFriend;
    ToolLoopHooks hooks;
    hooks.request = [](const std::vector<ChatMessage> &) { return ChatResponse{}; };
    hooks.permitted = [&context](const Tool &tool) { return !tool.requiresAdmin() || context.user_id == kManager; };
    std::vector<ChatMessage> history;

    const ToolLoopResult result = runToolLoop(history, wantsTool, &chat.tools, context, hooks);
    EXPECT_EQ(result.terminal_content, "权限不足：该操作仅限管理员。");
}

// ---------- 返回什么 ----------

TEST_F(ModelUsageActionTest, WholeTextForAnOrdinaryDay)
{
    now -= 3600;
    managerSays("早");
    record(kManagerChat, "私聊回复", 3000, 2000, 50);
    record(kManagerChat, "私聊回复后续", 1000, 900, 30);
    record(kFriendChat, "私聊回复", 4000, 100, 20);
    record(kGroupChat, "群聊回复", 500, 0, 5);
    record(kGroupChat, "话题会话", 1500, 500, 5);
    now += 3600;

    EXPECT_EQ(query(), "当前这段私聊，从 2027-01-14 11:00 开始：请求 2 次，输入 4000 token，其中命中缓存 2900 token，"
                       "输出 80 token，命中率 72.5%。\n"
                       "全部会话，今天（2027-01-14）：\n"
                       "私聊合计：请求 3 次，输入 8000 token，其中命中缓存 3000 token，输出 100 token，命中率 37.5%。\n"
                       "群聊合计：请求 2 次，输入 2000 token，其中命中缓存 500 token，输出 10 token，命中率 25.0%。\n"
                       "以上只算对话，记忆提取、判定这类后台调用没算在内。");
}

// 别的会话、这段私聊里的后台工作都不算；刚好在这一秒记下的算
TEST_F(ModelUsageActionTest, CurrentChatCountsOnlyItsOwnConversation)
{
    managerSays("在吗");
    record(kManagerChat, "私聊回复", 100, 50, 1);
    const std::string before = lineOf(query(), 0);
    EXPECT_TRUE(contains(before, "请求 1 次，输入 100 token")) << before;

    record(kFriendChat, "私聊回复", 7000, 0, 1);
    record(kGroupChat, "群聊回复", 7000, 0, 1);
    record("", "私聊回复", 7000, 0, 1);
    for (const char *background : {"长期记忆提取", "看图", "判定器", ""})
        record(kManagerChat, background, 7000, 0, 1);
    EXPECT_EQ(lineOf(query(), 0), before);
}

TEST_F(ModelUsageActionTest, BackgroundWorkIsInNeitherTotal)
{
    record(kFriendChat, "私聊回复", 100, 50, 1);
    record(kGroupChat, "话题会话", 200, 20, 2);
    const std::string before = query();
    for (const char *background : {"长期记忆提取", "话题会话杂务", "判定器", "回想", "后续", ""})
        record(kGroupChat, background, 90000, 80000, 9);
    EXPECT_EQ(query(), before);
}

// ---------- 当前这段从哪算起 ----------

TEST_F(ModelUsageActionTest, ResettingTheChatStartsOver)
{
    managerSays("旧话题");
    record(kManagerChat, "私聊回复", 9000, 0, 9);
    now += 600;
    chat.session.resetChat(kManager);
    EXPECT_FALSE(chat.session.contextStartTime(kManager));
    now += 60;
    managerSays("新话题");
    now += 60;
    record(kManagerChat, "私聊回复", 100, 50, 1);

    EXPECT_EQ(lineOf(query(), 0), "当前这段私聊，从 2027-01-14 12:11 开始：请求 1 次，输入 100 token，"
                                  "其中命中缓存 50 token，输出 1 token，命中率 50.0%。");
}

TEST_F(ModelUsageActionTest, StartIsTheEarliestLineOfTheContext)
{
    EXPECT_FALSE(chat.session.contextStartTime(kManager)) << "一句都没有";
    managerSays("一");
    now -= 300; // 系统时间被往回调过
    managerSays("二");
    now += 900;
    managerSays("三");
    EXPECT_EQ(chat.session.contextStartTime(kManager), static_cast<time_t>(noon() - 300));
    EXPECT_FALSE(chat.session.contextStartTime(kFriend));
}

TEST_F(ModelUsageActionTest, UnreadHistoryMeansTheStartIsUnknown)
{
    dropTable(chat.directory.path() + "/conversation.db", "conversations");
    managerSays("在吗");
    record(kManagerChat, "私聊回复", 100, 50, 1);
    EXPECT_EQ(lineOf(query(), 0), "当前这段私聊：不知道从什么时候开始的，没法统计。");
}

// 起点比保留期还早：只算留着的那些天，并且说出来。定时清理还没跑到的旧行也不算
TEST_F(ModelUsageActionTest, SaysSoWhenTheChatIsOlderThanTheRecords)
{
    const std::int64_t started = now;
    managerSays("很久以前");
    record(kManagerChat, "私聊回复", 9000, 0, 9);

    now = started + ModelUsageStore::kCallKeepSeconds;
    EXPECT_EQ(lineOf(query(), 0), "当前这段私聊，从 2027-01-14 12:00 开始：请求 1 次，输入 9000 token，"
                                  "其中命中缓存 0 token，输出 9 token，命中率 0.0%。")
        << "正好满期的还在";

    now += 1;
    record(kManagerChat, "私聊回复", 100, 50, 1);
    const std::string days = std::to_string(ModelUsageStore::kCallKeepSeconds / kDay);
    EXPECT_EQ(lineOf(query(), 0), "当前这段私聊，从 2027-01-14 12:00 开始，但逐次记录只留 " + days +
                                      " 天，更早的不在内，只统计了最近这些天：请求 1 次，输入 100 token，"
                                      "其中命中缓存 50 token，输出 1 token，命中率 50.0%。");
}

// ---------- 时间范围 ----------

TEST_F(ModelUsageActionTest, RangesIncludeTodayAndStopAtMidnight)
{
    const std::int64_t today = static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(now)));
    const auto startOf = [today](int daysAgo)
    { return static_cast<std::int64_t>(localDayStart(static_cast<std::time_t>(today + kDay / 2 - daysAgo * kDay))); };
    recordAt(startOf(0), "私聊回复", 1);
    recordAt(startOf(0) - 1, "私聊回复", 10);
    recordAt(startOf(6), "私聊回复", 100);
    recordAt(startOf(6) - 1, "私聊回复", 1000);
    recordAt(startOf(29), "私聊回复", 10000);
    recordAt(startOf(29) - 1, "私聊回复", 100000);

    const auto check = [this](const nlohmann::json &arguments, const std::string &heading, const std::string &total)
    {
        const std::string text = query(arguments);
        EXPECT_EQ(lineOf(text, 1), "全部会话，" + heading + "：");
        EXPECT_TRUE(contains(lineOf(text, 2), total)) << text;
    };
    const std::string last = dateOf(now);
    check({{"range", "today"}}, "今天（" + last + "）", "请求 1 次，输入 1 token");
    check({{"range", "last_7_days"}}, "最近 7 天（" + dateOf(startOf(6)) + " 至 " + last + "）", "请求 3 次，输入 111 token");
    check({{"range", "last_30_days"}}, "最近 30 天（" + dateOf(startOf(29)) + " 至 " + last + "）",
          "请求 5 次，输入 11111 token");
    EXPECT_EQ(query(), query({{"range", "today"}})) << "不填就是今天";
    EXPECT_EQ(query({{"range", nullptr}}), query());
}

TEST_F(ModelUsageActionTest, WrongArgumentsAreExplained)
{
    for (const nlohmann::json &range : std::vector<nlohmann::json>{"yesterday", "", 7, nlohmann::json::array()})
        EXPECT_EQ(query({{"range", range}}), "错误：range 只能是 today、last_7_days 或 last_30_days。") << range;
    EXPECT_EQ(query(nlohmann::json::array()), "错误：参数必须是对象。");
}

// 参数表里只有时间范围；模型自己多写的会话、号码一概不看
TEST_F(ModelUsageActionTest, ArgumentsCannotPointAtAnotherConversation)
{
    managerSays("在吗");
    record(kManagerChat, "私聊回复", 100, 50, 1);
    record(kFriendChat, "私聊回复", 7000, 0, 1);

    const nlohmann::json &properties = action.descriptor().parameters_schema["properties"];
    ASSERT_EQ(properties.size(), 1U);
    EXPECT_TRUE(properties.contains("range"));
    EXPECT_EQ(query({{"conversation_id", kFriendChat}, {"user_id", kFriend}, {"group_id", kGroup}}), query());
    EXPECT_TRUE(contains(lineOf(query({{"conversation_id", kFriendChat}}), 0), "输入 100 token"));
}

// ---------- 没有记录与读不出 ----------

TEST_F(ModelUsageActionTest, NoRecordsIsNotZeroPercent)
{
    managerSays("在吗");
    const std::string empty = query();
    EXPECT_EQ(lineOf(empty, 0), "当前这段私聊，从 2027-01-14 12:00 开始：没有记录。");
    EXPECT_EQ(lineOf(empty, 2), "私聊合计：没有记录。");
    EXPECT_EQ(lineOf(empty, 3), "群聊合计：没有记录。");

    record(kManagerChat, "私聊回复", 0, 0, 0, false); // 调用失败，没有用量
    EXPECT_EQ(lineOf(query(), 2), "私聊合计：请求 1 次，输入 0 token，其中命中缓存 0 token，输出 0 token，命中率 没有记录。");
}

TEST_F(ModelUsageActionTest, UnreadableIsNotTheSameAsNoRecords)
{
    managerSays("在吗");
    record(kManagerChat, "私聊回复", 100, 50, 1);
    dropTable(path, "model_calls");
    const std::string partly = query();
    EXPECT_EQ(lineOf(partly, 0), "当前这段私聊，从 2027-01-14 12:00 开始：读不出来。");
    EXPECT_TRUE(contains(lineOf(partly, 2), "输入 100 token")) << "另一张表还读得出，照常给";

    dropTable(path, "model_usage");
    EXPECT_EQ(lineOf(query(), 2), "私聊合计：读不出来。");
    EXPECT_EQ(lineOf(query(), 3), "群聊合计：读不出来。");

    ModelUsageStore unopened(chat.directory.path()); // 是个目录，打不开
    ASSERT_FALSE(unopened.isOpen());
    ModelUsageAction overUnopened(chat.session, &unopened, clock);
    EXPECT_TRUE(overUnopened.available()) << "接上了但坏了：让她说得出原因，而不是装作没有这个功能";
    const std::string closed = queryWith(overUnopened, nlohmann::json::object());
    for (const int line : {0, 2, 3})
        EXPECT_TRUE(contains(lineOf(closed, line), "读不出来")) << closed;
}
