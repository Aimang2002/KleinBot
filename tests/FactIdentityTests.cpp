// 一项事实的身份与先后（ADR-054）：不管模型怎么称呼它，忘掉、改掉的都是同一项；早说的话晚写进来，不盖掉现在的值，
// 也写不回忘掉的事；没写进库的结果留着再写。会话标识、对话内容都是编的

#include <gtest/gtest.h>

#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "MessageFixture.h"
#include "Persistence/LearningBacklog.h"

#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
constexpr std::uint64_t kUser = 10;
const std::string kHere = "chat-here";

using Lines = std::vector<std::string>;

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// 直接执行一句 SQL；查询的每一行把各列用“|”连起来
Lines runSql(const std::string &dbPath, const std::string &sql)
{
    Lines lines;
    sqlite3 *db = nullptr;
    EXPECT_EQ(sqlite3_open(dbPath.c_str(), &db), SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    const auto collect = [](void *into, int count, char **values, char **) -> int
    {
        std::string line;
        for (int index = 0; index < count; ++index)
            line += (index == 0 ? "" : "|") + std::string(values[index] != nullptr ? values[index] : "NULL");
        static_cast<Lines *>(into)->push_back(line);
        return 0;
    };
    char *error = nullptr;
    EXPECT_EQ(sqlite3_exec(db, sql.c_str(), collect, &lines, &error), SQLITE_OK) << (error ? error : "");
    sqlite3_free(error);
    sqlite3_close(db);
    return lines;
}

// 期间对某张表的某种写入都失败，像磁盘满了一样
class Blocked
{
public:
    Blocked(std::string dbPath, const std::string &operation, const std::string &table)
        : dbPath(std::move(dbPath)), name("blocked_" + table)
    {
        runSql(this->dbPath, "CREATE TRIGGER " + name + " BEFORE " + operation + " ON " + table +
                                 " BEGIN SELECT RAISE(ABORT, '测试：库写不进去'); END;");
    }
    ~Blocked() { runSql(dbPath, "DROP TRIGGER " + name + ";"); }

private:
    const std::string dbPath;
    const std::string name;
};

// 上限正常远用不到，只防止出错时一直卡住
bool waitUntil(const std::function<bool()> &done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

ChatResponse serviceDown()
{
    ChatResponse response;
    response.code = 500;
    return response;
}

// 被截断的回答
ChatResponse unreadable()
{
    ChatResponse response;
    response.code = 200;
    response.content = R"({"memories":[{"memory_key":"profile.ho)";
    response.finish_reason = "length";
    return response;
}

ChatResponse answerWith(const std::string &entries)
{
    ChatResponse response;
    response.code = 200;
    response.content = R"({"memories":[)" + entries + "]}";
    response.finish_reason = "stop";
    return response;
}

// 模型写下“住在哪”；key 为空 = 它没给 memory_key
std::string livesIn(const std::string &city, const std::string &key)
{
    return std::string("{") + (key.empty() ? "" : R"("memory_key":")" + key + R"(",)") +
           R"("canonical_text":"用户住在)" + city + R"(","search_text":"住址 城市","subject_key":"user:self",)" +
           R"("predicate":"city","value_text":")" + city + R"("})";
}

std::string forget(const std::string &fields)
{
    return R"({"action":"delete",)" + fields + "}";
}

// 回什么由用例定的假提取模型（后台线程调用；回答时不持锁，用例可以让它停住）
class ExtractionPort final : public LLMPort
{
public:
    using Answer = std::function<ChatResponse(const std::string &prompt)>;
    ExtractionPort(std::atomic<int> &calls, Answer &answer) : calls(calls), answer(answer) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        ++calls;
        return answer(request.history.back().content);
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    std::atomic<int> &calls;
    Answer &answer;
};

// 积压也看得很勤：用例里把钟拨到点，马上就会补
const MemoryPacing kEagerBacklog{kQuickMemoryPacing.wakeEvery, std::chrono::milliseconds(0)};
// 不看积压：模型一答上来，积压就全部到点，会抢在用例说“补”之前补掉
const MemoryPacing kNoBacklog{kQuickMemoryPacing.wakeEvery, std::chrono::hours(24 * 365 * 10)};

// 会话库、长期记忆、学习积压装在一起，一轮一批。每一步起一次服务、做完就关：关的时候后台线程已经把手上的写完
struct LearningWorld
{
    LearningWorld()
    {
        dock.registerStandard("Fake", std::make_unique<ExtractionPort>(calls, answer));
        MemoryOptions options;
        options.enabled = true;
        options.model = "test-model";
        options.batchTurns = 1;
        options.idleMinutes = 60;
        live.set(options);
    }

    void withService(const std::function<void(MemoryService &)> &step, const MemoryPacing &pacing = kQuickMemoryPacing)
    {
        MemoryService service(dbPath, conversations, dock, registry, live, EndpointChainProvider{}, &backlog,
                              noConversationId, WallClock{}, MemoryHandling{}, pacing);
        step(service);
        service.shutdown();
    }
    // 说完一轮，模型这样整理它
    void say(const std::string &text, const ChatResponse &extracted)
    {
        say(text, [extracted](const std::string &) { return extracted; });
    }
    void say(const std::string &text, ExtractionPort::Answer extracted)
    {
        const std::int64_t asked = conversations.append(kUser, "user", text, 1000, kHere);
        const std::int64_t answered = conversations.append(kUser, "assistant", "好的", 1000, kHere);
        answer = std::move(extracted);
        const int before = calls;
        withService([&](MemoryService &service)
        {
            service.enqueueTurn(kUser, text, "好的", asked, answered, kHere);
            EXPECT_TRUE(waitUntil([&] { return calls > before; }));
        }, kNoBacklog);
    }
    // 到点重发积压，模型这样整理它
    void replay(const ChatResponse &extracted)
    {
        now += LearningBacklogRules::kRetryIntervalSeconds;
        answer = [extracted](const std::string &) { return extracted; };
        const int before = calls;
        withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return calls > before; })); });
    }

    // 等后台线程从现在起又把积压整个看过几遍。看一遍读两次钟（丢过期的、找到点的），
    // 读过 10 次，中间几遍就都是从头到尾做完的
    bool waitForMoreBacklogChecks()
    {
        const int before = clockReads;
        return waitUntil([&] { return clockReads >= before + 10; });
    }

    std::vector<LearningBacklogEntry> stored() { return backlog.list(MemoryService::kBacklogKind).value(); }
    Lines memories()
    {
        return runSql(dbPath, "SELECT canonical_text FROM memories WHERE active=1 ORDER BY id;");
    }
    Lines facts()
    {
        return runSql(dbPath, "SELECT value_text FROM memory_current_facts WHERE active=1 ORDER BY predicate;");
    }
    std::string recalled()
    {
        std::string text;
        withService([&](MemoryService &service)
                    { text = service.recall(kUser, {"住址 城市"}, 0, {{"user:self", "city", "timeline"}}); });
        return text;
    }

    std::string writeRegistry()
    {
        const std::string path = directory.path() + "/models.json";
        std::ofstream(path) << R"({"Models":[{"ModelName":["test-model"],"api_key":"k",)"
                               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        return path;
    }

    CoalesceTemporaryDirectory directory;
    const std::string dbPath = directory.path() + "/conversation.db";
    std::atomic<int> calls{0};
    ExtractionPort::Answer answer;
    ConversationStore conversations{dbPath};
    ModelRegistry registry{writeRegistry()};
    Live<DockOptions> network{DockOptions{}};
    Dock dock{network};
    std::atomic<std::int64_t> now{1000}; // 有的用例在服务跑着时拨
    std::atomic<int> clockReads{0};
    LearningBacklog backlog{dbPath, [this]
                            {
                                ++clockReads;
                                return now.load();
                            }};
    Live<MemoryOptions> live{MemoryOptions{}};
};
} // namespace

// ---------- 从提取到入库：模型怎么称呼它都认得出 ----------

// 列给模型的已有事实只有“主体 · 谓词”；它可能照抄、改写成带点的，也可能给真正的 memory_key，或者只给结构化字段
TEST(FactIdentityTest, ForgettingWorksHoweverTheModelNamesTheFact)
{
    for (const std::string named : {R"("memory_key":"user:self · city")", R"("memory_key":"user:self.city")",
                                    R"("memory_key":"profile.home")", R"("subject_key":"user:self","predicate":"city")",
                                    R"("memory_key":"猜错的名字","subject_key":"user:self","predicate":"city")"})
    {
        LearningWorld world;
        world.say("我住在甲城", answerWith(livesIn("甲城", "profile.home")));
        ASSERT_EQ(world.facts(), Lines{"甲城"});
        world.say("忘掉我住哪", answerWith(forget(named)));

        EXPECT_TRUE(world.memories().empty()) << named;
        EXPECT_TRUE(world.facts().empty()) << named;
        EXPECT_FALSE(contains(world.recalled(), "[结构化事实")) << named;
        EXPECT_FALSE(contains(world.recalled(), "[长期记忆")) << named;
    }
}

TEST(FactIdentityTest, ANewValueReplacesTheOldOneWhateverKeyTheModelGives)
{
    for (const std::string key : {"", "user:self.city", "user:self · city", "profile.city", "profile.home"})
    {
        LearningWorld world;
        world.say("我住在甲城", answerWith(livesIn("甲城", "profile.home")));
        world.say("我搬到乙城了", answerWith(livesIn("乙城", key)));

        EXPECT_EQ(world.memories(), Lines{"用户住在乙城"}) << key;
        EXPECT_EQ(world.facts(), Lines{"乙城"}) << key;
    }
}

// ---------- 补学习积压 ----------

TEST(FactOrderTest, LateBacklogDoesNotReplaceANewerValue)
{
    for (const std::string key : {"profile.home", "profile.city"})
    {
        LearningWorld world;
        world.say("我住在甲城", serviceDown());
        ASSERT_EQ(world.stored().size(), 1U);
        world.say("我搬到乙城了", answerWith(livesIn("乙城", "profile.home")));
        world.replay(answerWith(livesIn("甲城", key)));

        EXPECT_EQ(world.memories(), Lines{"用户住在乙城"}) << key;
        EXPECT_EQ(world.facts(), Lines{"乙城"}) << key;
        EXPECT_TRUE(world.stored().empty());
    }
}

// 忘掉之后，更早的话补进来写不回去；忘掉时本来就没有这条也一样。之后重新说起照常记
TEST(FactOrderTest, LateBacklogDoesNotBringBackWhatWasForgotten)
{
    for (const bool knownBefore : {true, false})
    {
        LearningWorld world;
        if (knownBefore)
            world.say("我住在甲城", answerWith(livesIn("甲城", "profile.home")));
        world.say("我还是住在甲城", serviceDown());
        world.say("忘掉我住哪", answerWith(forget(R"("subject_key":"user:self","predicate":"city")")));
        world.replay(answerWith(livesIn("甲城", "profile.home")));
        EXPECT_TRUE(world.memories().empty()) << knownBefore;
        EXPECT_TRUE(world.facts().empty()) << knownBefore;

        world.say("我住在丙城", answerWith(livesIn("丙城", "profile.home")));
        EXPECT_EQ(world.memories(), Lines{"用户住在丙城"}) << knownBefore;
        EXPECT_EQ(world.facts(), Lines{"丙城"}) << knownBefore;
    }
}

TEST(FactOrderTest, StoredRequestStaysUntilItsResultIsWritten)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    {
        const Blocked blocked(world.dbPath, "INSERT", "memories");
        world.replay(answerWith(livesIn("甲城", "profile.home")));
    }
    ASSERT_EQ(world.stored().size(), 1U) << "没写进去就不能删原件";
    EXPECT_TRUE(world.memories().empty());

    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    const int before = world.calls;
    world.withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); })); });
    EXPECT_EQ(world.memories(), Lines{"用户住在甲城"});
    EXPECT_EQ(world.calls, before) << "模型已经回过，只补写";
}

// 次数用完就停，不会一直试；期间一次都不多问模型
TEST(FactOrderTest, RewritingStopsAfterTheUsualNumberOfRetries)
{
    LearningWorld world;
    world.withService([](MemoryService &) {}); // 先把表建出来
    const Blocked blocked(world.dbPath, "INSERT", "memory_current_facts");
    world.say("我住在甲城", answerWith(livesIn("甲城", "profile.home")));
    ASSERT_EQ(world.stored().size(), 1U) << "正常的一批没写进去，存进积压";
    EXPECT_TRUE(world.memories().empty()) << "一批要么都写要么都不写";
    for (int retry = 1; retry <= LearningBacklogRules::kMaxRetries; ++retry)
    {
        const int failures = world.stored().front().failures;
        world.now += LearningBacklogRules::kRetryIntervalSeconds;
        world.withService([&](MemoryService &)
                          { EXPECT_TRUE(waitUntil([&] { return world.stored().front().failures > failures; })); });
    }
    EXPECT_EQ(world.stored().front().retryAfter, 0) << "次数用完，等模型恢复";
    EXPECT_EQ(world.calls, 1);
}

// ---------- 回答整份读不出 ----------

TEST(UnreadableAnswerTest, SecondReadableAnswerIsRemembered)
{
    LearningWorld world;
    world.say("我住在甲城", [&world](const std::string &)
              { return world.calls == 1 ? unreadable() : answerWith(livesIn("甲城", "profile.home")); });
    EXPECT_EQ(world.calls, 2);
    EXPECT_EQ(world.facts(), Lines{"甲城"});
    EXPECT_TRUE(world.stored().empty());
}

// 两次都读不出就放弃：不进积压，也不算模型恢复，等着的积压不会因此提前重发
TEST(UnreadableAnswerTest, GivesUpAfterTwoAndLeavesTheBacklogAlone)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    ASSERT_EQ(world.stored().size(), 1U);
    const std::int64_t retryAfter = world.stored().front().retryAfter;
    const int before = world.calls;
    world.say("我养了一只猫", unreadable());
    EXPECT_EQ(world.calls, before + 2);
    ASSERT_EQ(world.stored().size(), 1U);
    EXPECT_EQ(world.stored().front().retryAfter, retryAfter);
}

TEST(UnreadableAnswerTest, BacklogEntryIsAskedTwiceThenRemoved)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    world.say("我养了一只猫", serviceDown());
    ASSERT_EQ(world.stored().size(), 2U);
    const std::int64_t other = world.stored().back().id;
    const int before = world.calls;
    world.replay(unreadable());
    EXPECT_EQ(world.calls, before + 2);
    ASSERT_EQ(world.stored().size(), 1U) << "只删补过的那一条，另一条不跟着一口气耗掉";
    EXPECT_EQ(world.stored().front().id, other);
    EXPECT_TRUE(world.memories().empty());
}

TEST(UnreadableAnswerTest, BacklogEntryIsRememberedWhenTheSecondAnswerIsReadable)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    const int before = world.calls;
    world.answer = [&world, before](const std::string &)
    { return world.calls == before + 1 ? unreadable() : answerWith(livesIn("甲城", "profile.home")); };
    world.withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); })); });
    EXPECT_EQ(world.calls, before + 2);
    EXPECT_EQ(world.facts(), Lines{"甲城"});
}

// 积压里存着的回答读不出：不问模型，直接删；删不掉时也不会再问
TEST(UnreadableAnswerTest, StoredAnswerThatIsUnreadableIsRemovedWithoutAsking)
{
    LearningWorld world;
    ASSERT_NE(world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "用户", R"({"answer":"读不出"})"), 0);
    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    world.withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); })); });
    EXPECT_EQ(world.calls, 0);
}

TEST(UnreadableAnswerTest, EntryThatCouldNotBeRemovedIsNotAskedAgain)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    {
        const Blocked blocked(world.dbPath, "DELETE", "learning_backlog");
        world.replay(unreadable());
    }
    ASSERT_EQ(world.stored().size(), 1U);
    const int before = world.calls;
    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    world.withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); })); });
    EXPECT_EQ(world.calls, before);
}

// 写进去了、原件却没删成：留着的那份是空的，之后只补删，不会再写一遍
TEST(FactOrderTest, WrittenResultIsNotWrittenAgainWhenTheOriginalCouldNotBeRemoved)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    {
        const Blocked blocked(world.dbPath, "DELETE", "learning_backlog");
        world.replay(answerWith(livesIn("甲城", "profile.home") + "," +
                                forget(R"("subject_key":"user:self","predicate":"job")")));
    }
    ASSERT_EQ(world.stored().size(), 1U);
    EXPECT_EQ(world.facts(), Lines{"甲城"});
    // 值写两遍看不出来，忘掉写两遍会多留墓碑
    const std::string historySize = "SELECT COUNT(*) FROM memory_fact_history;";
    const Lines writtenOnce = runSql(world.dbPath, historySize);
    world.now += LearningBacklogRules::kRetryIntervalSeconds;
    const int before = world.calls;
    world.withService([&](MemoryService &) { EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); })); });
    EXPECT_EQ(world.calls, before);
    EXPECT_EQ(runSql(world.dbPath, historySize), writtenOnce);
}

// 撤回时含有那句话的积压没删成：不能到点又把它写回来
TEST(FactOrderTest, WithdrawnBacklogThatCouldNotBeDeletedIsNeverReplayed)
{
    LearningWorld world;
    world.say("我住在甲城", serviceDown());
    world.answer = [](const std::string &) { return answerWith(livesIn("甲城", "profile.home")); };
    const int before = world.calls;
    {
        const Blocked blocked(world.dbPath, "DELETE", "learning_backlog");
        world.withService([&](MemoryService &service)
        {
            service.removeBySourceFrom(kUser, 1);
            world.now += LearningBacklogRules::kRetryIntervalSeconds; // 撤回之后才到点
            EXPECT_TRUE(world.waitForMoreBacklogChecks());
        }, kEagerBacklog);
        EXPECT_EQ(world.stored().size(), 1U);
    }
    EXPECT_EQ(world.calls, before);
    EXPECT_TRUE(world.facts().empty());
}

// 撤回时积压没读出来：分不出哪条含有那句话，重发之前再核对；没被撤回的、撤回之后才说的照常补
TEST(FactOrderTest, BacklogThatCouldNotBeReadIsCheckedBeforeItIsReplayed)
{
    LearningWorld world;
    world.say("我养了一只猫", serviceDown());
    world.say("我住在甲城", serviceDown());
    std::mutex mutex;
    std::string replayed;
    world.answer = [&](const std::string &prompt)
    {
        std::lock_guard<std::mutex> lock(mutex);
        replayed += prompt;
        return answerWith("");
    };
    world.withService([&](MemoryService &service)
    {
        runSql(world.dbPath, "ALTER TABLE learning_backlog RENAME TO learning_backlog_real;");
        service.removeBySourceFrom(kUser, 3); // 第二轮是第 3、4 行
        runSql(world.dbPath, "ALTER TABLE learning_backlog_real RENAME TO learning_backlog;");
        ASSERT_EQ(world.stored().size(), 2U);
        ASSERT_TRUE(world.conversations.removeFrom(kUser, 3));
        world.backlog.store(MemoryService::kBacklogKind, kUser, "系统", "后来说的",
                            R"({"source_start_id":5,"source_end_id":6})");
        world.now += LearningBacklogRules::kRetryIntervalSeconds;
        EXPECT_TRUE(waitUntil([&] { return world.stored().empty(); }));
    }, kEagerBacklog);
    EXPECT_TRUE(contains(replayed, "我养了一只猫"));
    EXPECT_TRUE(contains(replayed, "后来说的"));
    EXPECT_FALSE(contains(replayed, "我住在甲城"));
}

// 正在提取的那一批参考了刚被撤回的记忆：结果作废、重新提取，免得模型把它又写进来
TEST(FactOrderTest, ExtractionThatWasShownAWithdrawnMemoryStartsOver)
{
    LearningWorld world;
    for (int line = 1; line <= 4; ++line)
        world.conversations.append(kUser, line % 2 == 1 ? "user" : "assistant", "第" + std::to_string(line) + "行", 1000, kHere);
    {
        MemoryStore seed(world.dbPath);
        MemoryItem later;
        later.user_id = kUser;
        later.memory_key = "event.trip";
        later.canonical_text = "用户要去乙城旅行";
        later.search_text = "旅行 乙城";
        later.source_start_id = 3;
        later.source_end_id = 4;
        seed.upsert(later);
    }
    std::mutex mutex;
    Lines prompts;
    std::atomic<bool> released{false};
    world.answer = [&](const std::string &prompt)
    {
        std::size_t number = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            prompts.push_back(prompt);
            number = prompts.size();
        }
        if (number > 1)
            return answerWith("");
        waitUntil([&] { return released.load(); });
        return answerWith(R"({"memory_key":"event.copied","canonical_text":"用户要去乙城旅行"})");
    };
    world.withService([&](MemoryService &service)
    {
        service.enqueueTurn(kUser, "旅行真好", "好的", 1, 2, kHere); // 说得早、提取得晚
        ASSERT_TRUE(waitUntil([&] { return world.calls == 1; }));
        service.removeBySourceFrom(kUser, 3);
        released = true;
        EXPECT_TRUE(waitUntil([&] { return world.calls == 2; })) << "其余轮次重新提取";
    });
    ASSERT_EQ(prompts.size(), 2U);
    EXPECT_TRUE(contains(prompts[0], "用户要去乙城旅行"));
    EXPECT_FALSE(contains(prompts[1], "用户要去乙城旅行"));
    EXPECT_TRUE(world.memories().empty());
}

// ---------- 记忆库：身份 ----------

namespace
{
// 一句话整理出的一项事实；行号 line 到 line+1
MemoryItem statement(const std::string &key, const std::string &predicate, const std::string &value, std::int64_t line,
                     bool borrowed = false)
{
    MemoryItem item;
    item.user_id = kUser;
    item.memory_key = key;
    item.memory_type = "profile";
    item.canonical_text = predicate + " 是 " + value;
    item.search_text = value;
    item.subject_key = "user:self";
    item.predicate = predicate;
    item.value_text = value;
    item.source_start_id = line;
    item.source_end_id = line == 0 ? 0 : line + 1;
    item.has_source_rows = !borrowed;
    return item;
}

// 没有结构化字段的一条
MemoryItem openText(const std::string &key, const std::string &text, std::int64_t line)
{
    MemoryItem item = statement(key, "", "", line);
    item.canonical_text = text;
    item.subject_key.clear();
    return item;
}

struct StoreWorld
{
    CoalesceTemporaryDirectory directory;
    const std::string path = directory.path() + "/memory.db";
    MemoryStore store{path};

    // 还在用的：memories 的“key=文字”
    Lines memories()
    {
        return runSql(path, "SELECT memory_key||'='||canonical_text FROM memories WHERE active=1 ORDER BY memory_key;");
    }
    Lines facts()
    {
        return runSql(path, "SELECT predicate||'='||value_text FROM memory_current_facts WHERE active=1 ORDER BY 1;");
    }
    // 召回看得到的历史，按先后
    Lines timeline(const std::string &predicate)
    {
        Lines values;
        const auto facts = store.searchFacts(kUser, {{"user:self", predicate, "timeline"}}, 10).value();
        for (const StructuredFactResult &fact : facts)
            values.push_back(fact.value_text);
        return values;
    }
};
} // namespace

// 旧库里已经有两条：以前改值时换了 memory_key，旧的那条一直没停用
TEST(FactIdentityTest, OldDuplicatesGoAwayTogether)
{
    const std::string seed =
        "INSERT INTO memories (user_id, memory_key, memory_type, canonical_text, search_text, source_start_id,"
        " source_end_id, created_at, updated_at) VALUES (10,'profile.home','profile','city 是 甲城','甲城',1,2,1,1),"
        " (10,'user:self.city','profile','city 是 乙城','乙城',5,6,1,1);"
        "INSERT INTO memory_current_facts (user_id, memory_key, subject_key, predicate, value_text, memory_type,"
        " canonical_text, search_text, source_start_id, source_end_id, updated_at)"
        " VALUES (10,'user:self.city','user:self','city','乙城','profile','city 是 乙城','乙城',5,6,1);"
        "INSERT INTO memory_fact_history (user_id, memory_key, subject_key, predicate, value_text, memory_type,"
        " canonical_text, search_text, source_start_id, source_end_id, valid_from_source_id, valid_to_source_id, status,"
        " created_at) VALUES (10,'profile.home','user:self','city','甲城','profile','city 是 甲城','甲城',1,2,1,5,"
        "'superseded',1), (10,'user:self.city','user:self','city','乙城','profile','city 是 乙城','乙城',5,6,5,NULL,"
        "'active',1);";
    {
        StoreWorld world;
        runSql(world.path, seed);
        EXPECT_EQ(world.store.forget(statement("user:self · city", "", "", 9)), MemoryWriteResult::Forgotten);
        EXPECT_TRUE(world.memories().empty());
        EXPECT_TRUE(world.facts().empty());
        EXPECT_TRUE(world.timeline("city").empty());
    }
    {
        // 只给了以前用过的 memory_key：说的还是这一项，不是只忘掉旧的那条
        StoreWorld world;
        runSql(world.path, seed);
        EXPECT_EQ(world.store.forget(openText("profile.home", "", 9)), MemoryWriteResult::Forgotten);
        EXPECT_TRUE(world.memories().empty());
        EXPECT_TRUE(world.facts().empty());
    }
    {
        StoreWorld world;
        runSql(world.path, seed);
        EXPECT_EQ(world.store.upsert(statement("profile.address", "city", "丙城", 9)), MemoryWriteResult::Written);
        EXPECT_EQ(world.memories(), Lines{"user:self.city=city 是 丙城"});
        EXPECT_EQ(world.facts(), Lines{"city=丙城"});
        EXPECT_EQ(world.timeline("city"), (Lines{"甲城", "乙城", "丙城"}));
    }
}

// 两项事实碰巧用同一个 memory_key：忘掉一项，另一项还在
TEST(FactIdentityTest, FactsSharingAKeyAreForgottenOneAtATime)
{
    for (const std::string named : {"city", "job"})
    {
        const std::string other = named == "city" ? "job" : "city";
        StoreWorld world;
        world.store.upsert(statement("profile.me", "city", "甲城", 1));
        world.store.upsert(statement("profile.me", "job", "木匠", 3)); // memories 里那一行现在写的是它
        MemoryItem request = statement("profile.me", named, "", 5);
        EXPECT_EQ(world.store.forget(request), MemoryWriteResult::Forgotten);
        EXPECT_EQ(world.facts(), Lines{other + (other == "job" ? "=木匠" : "=甲城")}) << named;
        EXPECT_EQ(world.memories().size(), named == "city" ? 1U : 0U);
        // 墓碑也只压着忘掉的那一项
        world.store.upsert(statement("profile.me", other, "补来的", 2, true));
        EXPECT_EQ(world.timeline(other).size(), 2U) << named;
        EXPECT_TRUE(world.timeline(named).empty()) << named;
    }
}

// 只给了共用的 memory_key：memories 里那一行现在写的是哪一项，说的就是哪一项
TEST(FactIdentityTest, ASharedKeyAloneMeansTheFactItsTextIsAbout)
{
    StoreWorld world;
    world.store.upsert(statement("profile.me", "city", "甲城", 1));
    world.store.upsert(statement("profile.me", "job", "木匠", 3));
    EXPECT_EQ(world.store.forget(statement("profile.me", "", "", 5)), MemoryWriteResult::Forgotten);
    EXPECT_EQ(world.facts(), Lines{"city=甲城"});
}

// 没给 memory_key、主体与谓词又对不上：不能因为墓碑的 memory_key 也是空的就认成那一项
TEST(FactIdentityTest, AMissingKeyDoesNotMatchATombstone)
{
    StoreWorld world;
    world.store.forget(statement("profile.home", "city", "", 5));
    world.store.upsert(statement("profile.home", "city", "甲城", 7));
    EXPECT_EQ(world.store.forget(statement("", "job", "", 9)), MemoryWriteResult::NotFound);
    EXPECT_EQ(world.facts(), Lines{"city=甲城"});
}

// 改一项的值也不能停用另一项写着的那一行
TEST(FactIdentityTest, UpdatingAFactLeavesTheRowOfAnotherFactAlone)
{
    StoreWorld world;
    world.store.upsert(statement("profile.me", "city", "甲城", 1));
    world.store.upsert(statement("user:self.city", "city", "乙城", 3));
    ASSERT_EQ(world.memories(), Lines{"profile.me=city 是 乙城"});
    world.store.upsert(statement("profile.job", "job", "木匠", 5));
    world.store.upsert(statement("profile.job", "city", "丙城", 7));
    EXPECT_EQ(world.memories(), (Lines{"profile.job=job 是 木匠", "profile.me=city 是 丙城"}));
}

// 说的是已有的一项事实，却只给了一句话：不留着旧值
TEST(FactIdentityTest, ASentenceAboutAKnownFactBecomesItsNewValue)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 1));
    world.store.upsert(openText("user:self · city", "city 是 甲城", 3));
    EXPECT_EQ(world.facts(), Lines{"city=甲城"}) << "同一句话又说一次，值不变";
    world.store.upsert(openText("user:self · city", "用户搬到乙城", 5));
    EXPECT_EQ(world.facts(), Lines{"city=用户搬到乙城"});
    EXPECT_EQ(world.memories(), Lines{"profile.home=用户搬到乙城"});
}

// 没有结构化字段的记忆照旧只按 memory_key
TEST(FactIdentityTest, OpenMemoriesGoByTheirKeyOnly)
{
    StoreWorld world;
    world.store.upsert(openText("event.trip", "去钓鱼", 1));
    world.store.upsert(openText("event.match", "去下棋", 3));
    EXPECT_EQ(world.store.forget(openText("event.trip", "", 5)), MemoryWriteResult::Forgotten);
    EXPECT_EQ(world.memories(), Lines{"event.match=去下棋"});
    world.store.upsert(openText("event.match", "更早说的", 2));
    EXPECT_EQ(world.memories(), Lines{"event.match=去下棋"});
    world.store.upsert(openText("event.trip", "更早说的", 2));
    EXPECT_EQ(world.memories(), Lines{"event.match=去下棋"});
}

TEST(FactIdentityTest, CountsSayWhatReallyHappened)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 9));
    EXPECT_EQ(world.store.forget(openText("event.unknown", "", 11)), MemoryWriteResult::NotFound);
    EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "早说的", 3)), MemoryWriteResult::Unchanged);
    const std::optional<MemoryWriteCounts> counts = world.store.apply({{"upsert", statement("k", "job", "木匠", 13)},
                                                                       {"delete", statement("", "city", "", 13)},
                                                                       {"delete", openText("event.none", "", 13)}});
    ASSERT_TRUE(counts.has_value());
    EXPECT_EQ(counts->written, 1U);
    EXPECT_EQ(counts->forgotten, 1U);
    EXPECT_EQ(counts->notFound, 1U);
    EXPECT_EQ(counts->unchanged, 0U);
}

// 人物卡只由当场写的路径动：换个叫法也碰不到它
TEST(FactIdentityTest, ExtractionCannotReachCardSlotsByAnyName)
{
    StoreWorld world;
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "爱钓鱼", "备注：爱钓鱼", 1));
    for (const std::string name : {"user:self · card.note1", "user:self.card.note1", "card.note1"})
        EXPECT_EQ(world.store.forget(openText(name, "", 5)), MemoryWriteResult::NotFound) << name;
    EXPECT_EQ(world.store.cardSlots(kUser).value().size(), 1U);
}

// ---------- 记忆库：先后与墓碑 ----------

// 认出来的、只给了名字的，都挡得住更早的说法；挡不住之后说的
TEST(ForgottenFactTest, EarlierStatementsStayOutAndLaterOnesComeIn)
{
    for (const MemoryItem &request : {statement("", "city", "", 10), openText("profile.home", "", 10),
                                      openText("user:self · city", "", 10), openText("user:self.city", "", 10)})
        for (const bool known : {true, false})
        {
            StoreWorld world;
            if (known)
                world.store.upsert(statement("profile.home", "city", "甲城", 1));
            EXPECT_EQ(world.store.forget(request),
                      known ? MemoryWriteResult::Forgotten : MemoryWriteResult::NotFound);
            EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "补来的", 5)), MemoryWriteResult::Unchanged);
            EXPECT_TRUE(world.facts().empty());
            EXPECT_TRUE(world.memories().empty());
            EXPECT_TRUE(world.timeline("city").empty()) << "历史里也不能露出来";
            EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "又说起", 12)), MemoryWriteResult::Written);
            EXPECT_EQ(world.facts(), Lines{"city=又说起"});
            EXPECT_EQ(world.timeline("city"), Lines{"又说起"});
        }
}

// “忘掉”本身补得晚：它之后说的留下，之前说的从历史里去掉
TEST(ForgottenFactTest, ALateForgetRequestOnlyRemovesWhatCameBeforeIt)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 1));
    world.store.upsert(statement("profile.home", "city", "乙城", 20));
    EXPECT_EQ(world.store.forget(statement("", "city", "", 10)), MemoryWriteResult::Forgotten);
    EXPECT_EQ(world.facts(), Lines{"city=乙城"});
    EXPECT_EQ(world.memories(), Lines{"profile.home=city 是 乙城"});
    EXPECT_EQ(world.timeline("city"), Lines{"乙城"});
}

// 行号是借来的、和忘掉那句相同时，后写的算新
TEST(ForgottenFactTest, EqualNumbersFallBackToWritingOrder)
{
    StoreWorld world;
    world.store.forget(statement("", "city", "", 10, true));
    EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "甲城", 10, true)), MemoryWriteResult::Written);
}

// 被撤回的不是墓碑：重新提取出来的照样写得进去
TEST(ForgottenFactTest, WithdrawnRowsDoNotBlockReextraction)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 5));
    world.store.upsert(openText("event.trip", "去钓鱼", 5));
    world.store.deactivateBySourceFrom(kUser, 5);
    ASSERT_TRUE(world.facts().empty());
    EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "甲城", 3)), MemoryWriteResult::Written);
    EXPECT_EQ(world.store.upsert(openText("event.trip", "去钓鱼", 3)), MemoryWriteResult::Written);
}

// 撤回“忘掉”那一轮：忘掉作废，原来记着的回来，更早的说法也不再被挡
TEST(ForgottenFactTest, UndoingTheForgetRequestUndoesTheForgetting)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 1));
    world.store.upsert(statement("profile.home", "city", "乙城", 3));
    world.store.upsert(openText("event.trip", "去钓鱼", 5));
    world.store.forget(statement("", "city", "", 10));
    world.store.forget(openText("event.trip", "", 10));
    world.store.forget(statement("", "job", "", 10));
    EXPECT_EQ(world.store.spansAcross(kUser, 11).size(), 1U) << "跨过撤回点的那一批要重新提取";

    world.store.deactivateBySourceFrom(kUser, 10);
    EXPECT_EQ(world.facts(), Lines{"city=乙城"});
    EXPECT_EQ(world.timeline("city"), (Lines{"甲城", "乙城"}));
    EXPECT_EQ(world.memories(), Lines{"event.trip=去钓鱼"});
    EXPECT_EQ(runSql(world.path, "SELECT value_text, valid_from_source_id, valid_to_source_id, status "
                                 "FROM memory_fact_history WHERE value_text<>'' ORDER BY id;"),
              (Lines{"甲城|1|3|superseded", "乙城|3|NULL|active"}));
    EXPECT_EQ(world.store.upsert(statement("profile.job", "job", "木匠", 2)), MemoryWriteResult::Written);
}

// 忘掉又重新说起：撤回重新说起的那句，忘掉照旧；连忘掉一起撤回，才回到最初
TEST(ForgottenFactTest, UndoStopsAtTheForgetRequestUnlessItIsUndoneToo)
{
    for (const std::int64_t firstUndone : {20, 10})
    {
        StoreWorld world;
        world.store.upsert(statement("profile.home", "city", "甲城", 1));
        world.store.forget(statement("", "city", "", 10));
        world.store.upsert(statement("profile.home", "city", "丙城", 20));
        world.store.deactivateBySourceFrom(kUser, firstUndone);
        EXPECT_EQ(world.facts(), firstUndone == 20 ? Lines{} : Lines{"city=甲城"});
        EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "早说的", 5)),
                  firstUndone == 20 ? MemoryWriteResult::Unchanged : MemoryWriteResult::Written);
    }
}

// 忘过两次，只撤回后一次：前一次照旧；行号借来的“忘掉”撤回带不走
TEST(ForgottenFactTest, OtherForgetRequestsStillStand)
{
    {
        StoreWorld world;
        world.store.upsert(statement("profile.home", "city", "甲城", 1));
        world.store.upsert(openText("event.trip", "去钓鱼", 1));
        for (const std::int64_t line : {10, 20})
        {
            world.store.forget(statement("", "city", "", line));
            world.store.forget(openText("event.trip", "", line));
        }
        world.store.deactivateBySourceFrom(kUser, 20);
        EXPECT_TRUE(world.facts().empty());
        EXPECT_TRUE(world.memories().empty());
    }
    {
        StoreWorld world;
        world.store.upsert(statement("profile.home", "city", "甲城", 1));
        world.store.upsert(openText("event.trip", "去钓鱼", 1));
        world.store.forget(statement("", "city", "", 10));
        world.store.forget(openText("event.trip", "", 10));
        world.store.forget(statement("", "city", "", 12, true));
        MemoryItem borrowed = openText("event.trip", "", 12);
        borrowed.has_source_rows = false;
        world.store.forget(borrowed);
        world.store.deactivateBySourceFrom(kUser, 10);
        EXPECT_TRUE(world.facts().empty());
        EXPECT_TRUE(world.memories().empty());
    }
}

// 当场直接写的路径（人物卡、群卡）：来源号再小也马上生效，清掉再写也不受墓碑影响
TEST(ForgottenFactTest, SlotsWrittenOnTheSpotIgnoreOrder)
{
    StoreWorld world;
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "爱钓鱼", "备注：爱钓鱼", 100));
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "爱下棋", "备注：爱下棋", 0));
    ASSERT_EQ(world.store.cardSlots(kUser).value().size(), 1U);
    EXPECT_EQ(world.store.cardSlots(kUser).value()[0].value, "爱下棋");
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "", "", 100));
    EXPECT_TRUE(world.store.cardSlots(kUser).value().empty());
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "爱爬山", "备注：爱爬山", 5, kHere, false));
    EXPECT_EQ(world.store.cardSlots(kUser).value()[0].value, "爱爬山");
}

// 清除之后是干净的：墓碑一起删，更早的行号也写得进去
TEST(ForgottenFactTest, ClearingAPersonAlsoClearsTombstones)
{
    StoreWorld world;
    world.store.forget(statement("", "city", "", 10));
    ASSERT_TRUE(world.store.clearUser(kUser));
    EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "甲城", 1)), MemoryWriteResult::Written);
}

// ---------- 没写成要照实说 ----------

TEST(MemoryWriteFailureTest, FailedWritesAreReportedAndLeaveNothingHalfDone)
{
    StoreWorld world;
    world.store.upsert(statement("profile.home", "city", "甲城", 1));
    ASSERT_TRUE(world.store.setCardSlot(kUser, "card.note1", "爱钓鱼", "备注：爱钓鱼", 0));
    {
        const Blocked blocked(world.path, "INSERT", "memory_fact_history");
        EXPECT_EQ(world.store.upsert(statement("profile.home", "city", "乙城", 3)), MemoryWriteResult::Failed);
        EXPECT_EQ(world.store.forget(statement("", "city", "", 3)), MemoryWriteResult::Failed);
        EXPECT_FALSE(world.store.setCardSlot(kUser, "card.note1", "爱下棋", "备注：爱下棋", 0));
    }
    {
        const Blocked blocked(world.path, "DELETE", "memory_fact_history");
        EXPECT_FALSE(world.store.clearUser(kUser));
        EXPECT_FALSE(world.store.clearSubject(kUser, "user:self").has_value());
    }
    {
        const Blocked blocked(world.path, "UPDATE", "memory_current_facts");
        EXPECT_FALSE(world.store.setCardSlot(kUser, "card.note1", "", "", 0)) << "没清掉";
    }
    EXPECT_EQ(world.memories(), Lines{"profile.home=city 是 甲城"});
    EXPECT_EQ(world.facts(), (Lines{"card.note1=爱钓鱼", "city=甲城"}));
    EXPECT_EQ(world.store.clearSubject(kUser, "user:self"), 2U);
    EXPECT_EQ(world.store.clearSubject(kUser, "user:self"), 0U) << "本来就没有，不是没删成";
}
