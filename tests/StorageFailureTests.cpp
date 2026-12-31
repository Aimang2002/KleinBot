// 数据库读不出、写不进时：没读成不当成“没有”，读到一半不当成读完，写没成要说出来。
// 坏法都从另一条连接造，不给产品代码开口子；每个用例最后把库恢复，看原来的内容还在
#include <gtest/gtest.h>

#include "Action/CancelReminderAction.h"
#include "Action/ListRemindersAction.h"
#include "Action/SetReminderAction.h"
#include "Asset/ImageAssetStore.h"
#include "GroupCardFixture.h"
#include "MessageFixture.h"
#include "Network/OneBotApiChannel.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContextStore.h"
#include "Perception/GroupListService.h"
#include "Perception/PerceptionStore.h"
#include "Persistence/LearningBacklog.h"
#include "Persistence/ModelUsageStore.h"
#include "Persistence/ReminderStore.h"
#include "Persistence/SqliteStatement.h"
#include "Reminder/ReminderService.h"
#include "SplitWorld.h"
#include "TestTempPath.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using split_tests::contains;
using split_tests::Lines;
using split_tests::runSql;

namespace
{
constexpr std::uint64_t kUser = 10;
constexpr std::uint64_t kSomeGroup = 8823;

class TemporaryDatabase
{
public:
    TemporaryDatabase() : directory(testTempPath("storage-failure"))
    {
        std::filesystem::remove_all(directory);
        std::filesystem::create_directories(directory);
    }
    ~TemporaryDatabase() { std::filesystem::remove_all(directory); }

    std::string path() const { return (directory / "conversation.db").string(); }
    std::string images() const { return (directory / "images").string(); }

private:
    const std::filesystem::path directory;
};

// 存在期间，读 table 读到符合 when 的那一行就出错（前面的行照常读得到），也写不进去；结束后恢复原样。
// 做法：把真表改名，原来的名字换成一个视图，那一行的 column 算出来会溢出
class Unreadable
{
public:
    Unreadable(std::string dbPath, std::string table, const std::string &column, const std::string &when = "1")
        : dbPath(std::move(dbPath)), table(std::move(table))
    {
        std::string columns;
        for (const std::string &name : runSql(this->dbPath, "SELECT name FROM pragma_table_info('" + this->table + "');"))
        {
            columns += columns.empty() ? "" : ", ";
            columns += name != column ? name
                                      : "CASE WHEN " + when + " THEN abs(-9223372036854775807 - (" + when + ")) ELSE " +
                                            name + " END AS " + name;
        }
        runSql(this->dbPath, "ALTER TABLE " + this->table + " RENAME TO " + this->table + "_real;"
                             "CREATE VIEW " + this->table + " AS SELECT " + columns + " FROM " + this->table + "_real;");
    }
    ~Unreadable()
    {
        runSql(dbPath, "DROP VIEW " + table + "; ALTER TABLE " + table + "_real RENAME TO " + table + ";");
    }
    Unreadable(const Unreadable &) = delete;
    Unreadable &operator=(const Unreadable &) = delete;

private:
    const std::string dbPath;
    const std::string table;
};

// 存在期间，对 table 的 operation（INSERT、UPDATE、DELETE）都写不进去；读不受影响
class Unwritable
{
public:
    Unwritable(std::string dbPath, const std::string &table, const std::string &operation)
        : dbPath(std::move(dbPath)), name("refuse_" + table + "_" + operation)
    {
        runSql(this->dbPath, "CREATE TRIGGER " + name + " BEFORE " + operation + " ON " + table +
                                 " BEGIN SELECT RAISE(ABORT, '测试：写不进去'); END;");
    }
    ~Unwritable() { runSql(dbPath, "DROP TRIGGER " + name + ";"); }
    Unwritable(const Unwritable &) = delete;
    Unwritable &operator=(const Unwritable &) = delete;

private:
    const std::string dbPath;
    const std::string name;
};

// 这段时间里写出的日志
std::string logOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

// 私聊的一整套，dataDirectory 相同 = 重启
struct Chat
{
    explicit Chat(const std::shared_ptr<CoalesceTemporaryDirectory> &directory)
        : bot(nullptr, nullptr, nullptr, nullptr, nullptr, {}, false, PrivateMessageFixture::messageOptions(), directory)
    {
    }
    // 说一句，返回这次发给模型的历史
    Lines say(const std::string &text)
    {
        bot.message.handleMessage(privateText(kUser, text));
        Lines contents;
        for (const ChatMessage &message : bot.captured.back().history)
            contents.push_back(message.content);
        return contents;
    }

    PrivateMessageFixture bot;
};
} // namespace

// ---------- 外壳 ----------

TEST(ReadWholeTest, AnErrorHalfwayIsNotTheEnd)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    executeSql(db, "CREATE TABLE numbers (value INTEGER); INSERT INTO numbers VALUES (1), (2), (-9223372036854775808), (4);");
    std::vector<std::int64_t> seen;
    const auto readAbsolutes = [&]
    {
        SqliteStatement rows(db, "SELECT abs(value) FROM numbers ORDER BY rowid;");
        while (rows.next())
            seen.push_back(rows.integer(0));
    };

    bool read = true;
    const std::string log = logOf([&] { read = readWhole("读几个数", readAbsolutes); });
    EXPECT_FALSE(read);
    EXPECT_EQ(seen, (std::vector<std::int64_t>{1, 2})) << "确实是读到一半才出错";
    EXPECT_TRUE(contains(log, "ERROR") && contains(log, "读几个数没成：integer overflow")) << log;

    executeSql(db, "DELETE FROM numbers WHERE value<0;");
    seen.clear();
    EXPECT_TRUE(readWhole("读几个数", readAbsolutes));
    EXPECT_EQ(seen, (std::vector<std::int64_t>{1, 2, 4}));
}

TEST(ReadWholeTest, AStatementThatCannotBePreparedIsAFailureToo)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    EXPECT_FALSE(readWhole("读没有的表", [&] { SqliteStatement(db, "SELECT * FROM missing;").next(); }));
}

TEST(SqliteStatementTest, InsertReturnsTheNewRowAndIntBinds)
{
    TemporaryDatabase database;
    const SqliteConnection db = SqliteConnection::openOrCreate(database.path());
    executeSql(db, "CREATE TABLE numbers (id INTEGER PRIMARY KEY, value INTEGER); INSERT INTO numbers VALUES (41, 0);");
    const int value = -7;
    EXPECT_EQ(SqliteStatement(db, "INSERT INTO numbers (value) VALUES (?);").bind(value).insert(), 42);
    EXPECT_EQ(runSql(database.path(), "SELECT value FROM numbers WHERE id=42;"), Lines{"-7"});
}

// ---------- 对话：重启时读不出来 ----------

// 重置之后重启，起点读不出来：不能把重置掉的旧对话又带上；库里不动，库好了重启就回到正常
TEST(UnreadConversationTest, AnUnknownStartBringsNothingBack)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    const std::string dbPath = directory->path() + "/conversation.db";
    {
        Chat before(directory);
        before.say("旧话题");
        before.bot.session.resetChat(kUser);
        before.say("新话题");
    }
    const Lines rows = runSql(dbPath, "SELECT * FROM conversations ORDER BY id;");
    const Lines start = runSql(dbPath, "SELECT * FROM context_state;");
    ASSERT_EQ(start.size(), 1U);
    {
        const Unreadable broken(dbPath, "context_state", "context_start_id");
        Chat restarted(directory);
        Lines history;
        const std::string log = logOf([&] { history = restarted.say("在吗"); });
        EXPECT_EQ(history, Lines{"在吗"});
        EXPECT_TRUE(contains(log, "读上下文起点没成")) << log;
        EXPECT_EQ(restarted.say("还在吗").size(), 3U) << "之后照常说话";
    }
    EXPECT_EQ(runSql(dbPath, "SELECT * FROM context_state;"), start);
    Lines kept = runSql(dbPath, "SELECT * FROM conversations ORDER BY id;");
    ASSERT_EQ(kept.size(), rows.size() + 4);
    kept.resize(rows.size());
    EXPECT_EQ(kept, rows);

    Chat recovered(directory);
    const Lines history = recovered.say("好了吗");
    ASSERT_EQ(history.size(), 7U) << "起点之后的都回来了";
    EXPECT_EQ(history.front(), "新话题");
}

// 起点读得出、对话读到一半出错：半截也不带
TEST(UnreadConversationTest, HalfAConversationIsNotUsed)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    const std::string dbPath = directory->path() + "/conversation.db";
    {
        Chat before(directory);
        before.say("第一句");
        before.say("第二句");
    }
    {
        const Unreadable broken(dbPath, "conversations", "content", "id=3");
        Chat restarted(directory);
        EXPECT_EQ(restarted.bot.store.contextStartId(kUser), 0);
        EXPECT_FALSE(restarted.bot.store.loadFrom(kUser, 0));
        EXPECT_EQ(restarted.say("在吗"), Lines{"在吗"});
        EXPECT_EQ(restarted.say("还在吗").size(), 3U) << "写不进库也照常说话";
    }
    Chat recovered(directory);
    EXPECT_EQ(recovered.say("好了吗").size(), 5U) << "库里原来的四句都在";
}

// 没读出来的时候又重置一次：起点要越过没读出来的那些，不然库好了它们又冒出来
TEST(UnreadConversationTest, ResettingWhileUnreadStillPutsTheOldOnesBehind)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    const std::string dbPath = directory->path() + "/conversation.db";
    {
        Chat before(directory);
        before.say("更早的话题");
        before.bot.session.resetChat(kUser);
        before.say("旧话题");
    }
    {
        Chat restarted(directory);
        {
            const Unreadable broken(dbPath, "context_state", "context_start_id");
            restarted.bot.session.ensureUserExists(kUser);
        }
        restarted.bot.session.resetChat(kUser);
        EXPECT_EQ(restarted.bot.store.contextStartId(kUser), 5);
    }
    Chat recovered(directory);
    EXPECT_EQ(recovered.say("在吗"), Lines{"在吗"});
    EXPECT_EQ(recovered.bot.store.loadAll(kUser).size(), 6U) << "旧的留在库里供召回";
}

// 彻底重置时对话没删成：起点不能归零，不然重启后连更早重置掉的也读回来
TEST(UnreadConversationTest, AFailedFullResetKeepsTheStart)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    const std::string dbPath = directory->path() + "/conversation.db";
    Chat chat(directory);
    chat.say("旧话题");
    chat.bot.session.resetChat(kUser);
    const std::optional<std::int64_t> start = chat.bot.store.contextStartId(kUser);
    {
        const Unwritable broken(dbPath, "conversations", "DELETE");
        EXPECT_FALSE(chat.bot.session.resetContext(kUser));
    }
    EXPECT_EQ(chat.bot.store.contextStartId(kUser), start);
    chat.bot.session.resetContext(kUser);
    EXPECT_EQ(chat.bot.store.contextStartId(kUser), 0);
}

// 人格读不出来：正在用的不换掉；重启时只能先用默认的，库里那份不动
TEST(UnreadConversationTest, AnUnreadPersonaIsNotReplaced)
{
    const auto directory = std::make_shared<CoalesceTemporaryDirectory>();
    const std::string dbPath = directory->path() + "/conversation.db";
    Chat chat(directory);
    chat.bot.session.setPersonality(kUser, "说话像船长");
    {
        const Unreadable broken(dbPath, "user_persona", "prompt");
        EXPECT_FALSE(chat.bot.store.loadPersona(kUser));
        chat.bot.session.resetContext(kUser);
        EXPECT_EQ(chat.bot.session.getUserConfig(kUser).system_prompt, "说话像船长");
        Chat restarted(directory);
        EXPECT_NE(restarted.bot.session.getUserConfig(kUser).system_prompt, "说话像船长");
    }
    Chat recovered(directory);
    EXPECT_EQ(recovered.bot.session.getUserConfig(kUser).system_prompt, "说话像船长");
}

// ---------- 召回 ----------

// 原始对话、开放记忆、事实，哪一样没读成都不能说“没有找到”；读得成时还是原来那句
TEST(UnreadRecallTest, NothingReadIsNotNothingFound)
{
    CoalesceTemporaryDirectory directory;
    const std::string dbPath = directory.path() + "/conversation.db";
    ConversationStore conversations(dbPath);
    conversations.append(kUser, "user", "周末去爬山", 1000);
    const Live<DockOptions> dockOptions{DockOptions{}};
    Dock dock(dockOptions);
    std::ofstream(directory.path() + "/models.json") << R"({"Models":[]})";
    ModelRegistry registry(directory.path() + "/models.json");
    MemoryOptions options;
    options.enabled = true;
    const Live<MemoryOptions> live(options);
    MemoryService memory(dbPath, conversations, dock, registry, live);
    {
        MemoryStore seed(dbPath);
        SubjectSlotWrite fact;
        fact.subjectKey = fact.subjectName = "user:self";
        fact.predicate = fact.memoryKey = "city";
        fact.value = "甲城";
        fact.canonicalText = "用户住在甲城";
        ASSERT_TRUE(seed.setSubjectSlot(kUser, fact));
        MemoryItem item;
        item.user_id = kUser;
        item.memory_key = "event.trip";
        item.canonical_text = item.search_text = "用户周末去爬山";
        ASSERT_EQ(seed.upsert(item), MemoryWriteResult::Written);
    }
    const auto recall = [&](const std::string &word)
    { return memory.recall(kUser, {word}, 5, {{"user:self", word, "current"}}); };
    const std::string nothing = recall("量子");
    EXPECT_EQ(nothing, "没有找到与这些检索词相关的长期记忆或原始对话。");
    ASSERT_TRUE(contains(recall("爬山"), "周末去爬山"));

    for (const std::string table : {"conversations", "memories", "memory_current_facts"})
    {
        runSql(dbPath, "ALTER TABLE " + table + " RENAME TO " + table + "_real;");
        EXPECT_EQ(recall("量子"), "记忆与原始对话这次没能读全，没找到不等于没有，请稍后再试。") << table;
        runSql(dbPath, "ALTER TABLE " + table + "_real RENAME TO " + table + ";");
    }
    EXPECT_EQ(recall("量子"), nothing);
    memory.shutdown();
}

// ---------- 提醒 ----------

struct ReminderWorld
{
    TemporaryDatabase database;
    ReminderStore store{database.path()};
    ReminderService service{store};
    ActionContext context;
    const std::int64_t later = nowSeconds() + 3600;

    ReminderWorld() { context.user_id = kUser; }
};

TEST(UnreadReminderTest, TheToolsSayTheyCouldNotRead)
{
    ReminderWorld world;
    const std::int64_t id = world.service.add(kUser, "喝水", world.later, "none");
    ListRemindersAction list(world.service);
    SetReminderAction set(world.service);
    CancelReminderAction cancel(world.service);
    const nlohmann::json newOne = {{"content", "吃药"}, {"time", "2099-01-01T09:00"}};
    {
        const Unreadable broken(world.database.path(), "reminders", "user_id");
        EXPECT_FALSE(world.service.list(kUser));
        EXPECT_FALSE(world.service.pendingCount(kUser));
        EXPECT_EQ(list.execute({}, world.context).content, "错误：提醒读取失败，不知道有没有，请稍后重试。");
        EXPECT_EQ(set.execute(newOne, world.context).content, "错误：提醒读取失败，这条没有设上，请稍后重试。");
        EXPECT_EQ(cancel.execute({{"id", id}}, world.context).content,
                  "错误：编号 " + std::to_string(id) + " 的提醒没有取消成，它还在，请稍后重试。");
    }
    EXPECT_EQ(world.service.list(kUser).value().size(), 1U);
    EXPECT_EQ(world.service.popDue(world.later).size(), 1U) << "没取消成的到点照样响";
}

TEST(UnreadReminderTest, ACancelThatWasNotStoredChangesNothing)
{
    ReminderWorld world;
    const std::int64_t id = world.service.add(kUser, "喝水", world.later, "none");
    {
        const Unwritable broken(world.database.path(), "reminders", "DELETE");
        EXPECT_EQ(world.service.cancel(kUser, id), ReminderService::CancelResult::Failed);
    }
    const std::vector<DueEvent> due = world.service.popDue(world.later);
    ASSERT_EQ(due.size(), 1U) << "说了没取消成，到点就要照样响";
    EXPECT_EQ(due[0].id, id);

    const std::int64_t another = world.service.add(kUser, "吃药", world.later, "none");
    EXPECT_EQ(world.service.cancel(kUser, another), ReminderService::CancelResult::Cancelled);
    EXPECT_TRUE(world.service.popDue(world.later).empty());
}

// 启动时没读出来：说清楚这次不会响，半截也不排；库里不动，下次启动补上
TEST(UnreadReminderTest, RemindersThatCouldNotBeLoadedWaitForTheNextStart)
{
    ReminderWorld world;
    world.service.add(kUser, "第一条", world.later, "none");
    world.service.add(kUser, "第二条", world.later + 1, "none");
    {
        const Unreadable broken(world.database.path(), "reminders", "content", "id=2");
        ASSERT_FALSE(world.store.loadPending());
        std::optional<ReminderService> restarted;
        const std::string log = logOf([&] { restarted.emplace(world.store); });
        EXPECT_TRUE(contains(log, "没读出来的这次运行不会响")) << log;
        EXPECT_TRUE(restarted->popDue(world.later + 1).empty());
    }
    ReminderService recovered(world.store);
    EXPECT_EQ(recovered.popDue(world.later + 1).size(), 2U);
}

// ---------- 卡片 ----------

struct PersonCardWorld
{
    explicit PersonCardWorld(const std::string &dbPath) : store(dbPath)
    {
        backend.enabled = [] { return true; };
        backend.slots = [this](std::uint64_t user) { return store.cardSlots(user); };
        backend.set = [this](std::uint64_t user, const std::string &predicate, const std::string &value,
                             const std::string &canonical, std::int64_t source, const std::string &origin, bool hasRows)
        { return store.setCardSlot(user, predicate, value, canonical, source, origin, hasRows); };
        cards = std::make_unique<PersonCards>(backend, identity);
    }

    MemoryStore store;
    Live<BotIdentity> identity{BotIdentity{}};
    PersonCardBackend backend;
    std::unique_ptr<PersonCards> cards;
};

// 卡没读成当成空卡，会把“初次记下”盖成今天、把新备注放进已经写了的第一格
TEST(UnreadCardTest, AnUnreadPersonCardIsNeverWrittenOver)
{
    TemporaryDatabase database;
    PersonCardWorld world(database.path());
    world.cards->ensure(kUser, 1000);
    ASSERT_TRUE(world.cards->write(kUser, "note", "爱钓鱼", 0).ok);
    const Lines facts = runSql(database.path(), "SELECT predicate, value_text FROM memory_current_facts ORDER BY 1;");

    PersonCards fresh(world.backend, world.identity); // 缓存是空的，等于刚启动
    {
        // 读坏、写不坏：只有读出来的那一列出错，所以要靠程序自己不写
        const Unreadable broken(database.path(), "memory_current_facts", "origin");
        EXPECT_FALSE(fresh.read(kUser));
        fresh.ensure(kUser, 1000 + 86400 * 30);
        EXPECT_EQ(fresh.write(kUser, "note", "爱下棋", 0).error, "卡片没读出来，请稍后再试");
        ReadPersonCardTool tool(fresh);
        ToolContext context{kUser, 0, "", 0};
        context.readable_cards = {kUser};
        EXPECT_EQ(tool.execute("{}", context).model_content, "这张卡片没读出来，不知道上面有什么，请稍后再试。");
    }
    EXPECT_EQ(runSql(database.path(), "SELECT predicate, value_text FROM memory_current_facts ORDER BY 1;"), facts);
    ASSERT_TRUE(fresh.read(kUser)) << "没读成的不进缓存";
    EXPECT_EQ(fresh.read(kUser)->notes[0].text, "爱钓鱼");
}

// 真的只坏读：后端说没读成时，一次写都不能发生
TEST(UnreadCardTest, NothingIsWrittenWhileTheCardIsUnknown)
{
    int writes = 0;
    PersonCardBackend backend;
    backend.enabled = [] { return true; };
    backend.slots = [](std::uint64_t) { return std::nullopt; };
    backend.set = [&writes](std::uint64_t, const std::string &, const std::string &, const std::string &, std::int64_t,
                            const std::string &, bool) { return ++writes > 0; };
    const Live<BotIdentity> identity{BotIdentity{}};
    PersonCards cards(backend, identity);
    cards.ensure(kUser, 1000);
    EXPECT_FALSE(cards.write(kUser, "note", "爱下棋", 0).ok);
    EXPECT_EQ(writes, 0);
    // 清一格要连标注一起清：不知道有没有标注，就当有
    EXPECT_TRUE(cards.write(kUser, "my_name", "", 0).ok);
    EXPECT_EQ(writes, 2);
}

TEST(UnreadCardTest, AnUnreadGroupCardIsAStorageFailure)
{
    TemporaryDatabase database;
    GroupCardFixture fixture(database.path());
    ASSERT_TRUE(fixture.cards.write(kSomeGroup, "常玩的游戏", "原神").ok);
    ++fixture.generation; // 让缓存失效
    const int writes = fixture.writes;
    {
        const Unreadable broken(database.path(), "memory_current_facts", "origin");
        for (const std::string value : {"崩坏三", ""}) // 改一项、清一项
        {
            const GroupCards::WriteResult result = fixture.cards.write(kSomeGroup, "常玩的游戏", value);
            EXPECT_FALSE(result.ok);
            EXPECT_TRUE(result.storageFailed) << "值得再写";
        }
    }
    EXPECT_EQ(fixture.writes, writes);
    EXPECT_EQ(fixture.cards.load(kSomeGroup).size(), 1U);
}

// 会话拆分打开后，在群里见过的人第一次来私聊：卡没读成就不说“以前没有聊过”
TEST(UnreadCardTest, AnUnreadCardDoesNotMakeAStranger)
{
    for (const bool readable : {true, false})
    {
        PersonCardBackend backend;
        backend.enabled = [] { return true; };
        backend.slots = [readable](std::uint64_t)
        { return readable ? std::optional<std::vector<SubjectSlot>>(std::vector<SubjectSlot>{}) : std::nullopt; };
        backend.set = [](std::uint64_t, const std::string &, const std::string &, const std::string &, std::int64_t,
                         const std::string &, bool) { return true; };
        const Live<BotIdentity> identity{BotIdentity{}};
        PersonCards cards(backend, identity);
        PrivateMessageFixture bot(nullptr, nullptr, nullptr, nullptr, nullptr, {}, true);
        bot.message.setPersonCards(&cards);
        bot.message.handleMessage(privateText(kUser, "在吗"));
        ASSERT_FALSE(bot.captured.empty());
        EXPECT_EQ(contains(bot.captured.back().system_prompt, "以前没有聊过"), readable);
    }
}

// ---------- 群 ----------

namespace
{
GroupMessageRecord groupMessage(const std::string &text, std::int64_t at)
{
    GroupMessageRecord record;
    record.groupId = kSomeGroup;
    record.userId = kUser;
    record.nickname = "小白";
    record.text = text;
    record.timestamp = at;
    return record;
}

class NoApi final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &, nlohmann::json, std::chrono::milliseconds) override { return result; }
    OneBotApiResult result;
};
} // namespace

// 不知道编号用到了哪里：接着写会撞上旧的行，按编号改写会改到别人的话。这次只存内存，过期的照样清
TEST(UnreadGroupTest, UnreadMessagesAreNeitherOverwrittenNorKeptForever)
{
    TemporaryDatabase database;
    const std::string all = "SELECT seq, text FROM group_messages ORDER BY seq;";
    {
        GroupContextStore store(database.path());
        store.append(groupMessage("旧的一", 1000));
        store.append(groupMessage("旧的二", 200000));
    }
    std::unique_ptr<GroupContextStore> store;
    {
        const Unreadable broken(database.path(), "group_messages", "text", "seq=2");
        const std::string log = logOf([&] { store = std::make_unique<GroupContextStore>(database.path()); });
        EXPECT_TRUE(contains(log, "只存内存")) << log;
    }
    EXPECT_TRUE(store->snapshot(kSomeGroup).empty()) << "半截也不用";
    ASSERT_TRUE(store->loadEngagementCold()) << "库已经好了";
    const std::int64_t seq = store->append(groupMessage("新的", 200001));
    EXPECT_TRUE(store->updateText(kSomeGroup, seq, "新的，改过"));
    EXPECT_EQ(store->snapshot(kSomeGroup).at(0).text, "新的，改过");
    EXPECT_EQ(runSql(database.path(), all), (Lines{"1|旧的一", "2|旧的二"}));

    store->prune(200002);
    EXPECT_EQ(runSql(database.path(), all), Lines{"2|旧的二"});
    EXPECT_EQ(store->snapshot(kSomeGroup).size(), 1U);
}

// 冷启动的基线没读出来：从头学的那份不能盖掉库里学了很久的
TEST(UnreadGroupTest, AnUnreadBaselineIsNotOverwritten)
{
    TemporaryDatabase database;
    GroupContextStore store(database.path());
    EngagementColdRow learned;
    learned.hourlyEma = 37.5;
    learned.armedTs = 1000;
    store.saveEngagementCold(kSomeGroup, learned);
    const Live<BotIdentity> identity{BotIdentity{}};
    const Live<AffectOptions> affect{AffectOptions{}};
    std::unique_ptr<EngagementService> service;
    {
        const Unreadable broken(database.path(), "engagement_cold", "hourly_ema");
        ASSERT_FALSE(store.loadEngagementCold());
        service = std::make_unique<EngagementService>(identity, &store, affect);
    }
    ASSERT_TRUE(store.loadEngagementCold()) << "库已经好了，写得进去";
    service->onGroupMessage(groupMessage("早", 500000), false); // 没有基线的群，第一条消息就会存一次
    EXPECT_DOUBLE_EQ(store.loadEngagementCold().value().at(kSomeGroup).hourlyEma, 37.5);
    EXPECT_EQ(store.loadEngagementCold().value().at(kSomeGroup).armedTs, 1000);
}

// 开关或监控群没读全：整个不可用，什么都不写回去；库好了重启都还在
TEST(UnreadGroupTest, AnUnreadGroupListTouchesNothing)
{
    TemporaryDatabase database;
    NoApi api;
    api.result.data = nlohmann::json::array({{{"group_id", 9001}, {"group_name", "闲聊群"}, {"member_count", 88}}});
    {
        GroupListService service(database.path(), api);
        service.setFeatureEnabled(true);
        service.setMonitored(kSomeGroup, true);
        service.setMonitored(9001, true);
    }
    const Lines cached = runSql(database.path(), "SELECT group_id, monitored FROM group_cache ORDER BY 1;");
    {
        const Unreadable broken(database.path(), "perception_meta", "value");
        GroupListService service(database.path(), api);
        EXPECT_FALSE(service.isOpen());
        EXPECT_FALSE(service.setMonitored(kSomeGroup, false));
        service.poll(1000);
    }
    EXPECT_EQ(runSql(database.path(), "SELECT group_id, monitored FROM group_cache ORDER BY 1;"), cached);
    GroupListService recovered(database.path(), api);
    EXPECT_TRUE(recovered.featureEnabled());
    EXPECT_EQ(recovered.monitoredCount(), 2U);
}

// ---------- 图片 ----------

// 行和文件要么都删、要么都留：先删了文件，或者没查全就删行，剩下的那一半再也没人管
TEST(ImageDeleteFailureTest, FilesStayWithTheirRows)
{
    TemporaryDatabase database;
    ImageAssetStore images(database.path(), database.images());
    const auto files = [&]
    {
        return std::distance(std::filesystem::directory_iterator(database.images()), std::filesystem::directory_iterator{});
    };
    for (const std::int64_t message : {1, 2})
        ASSERT_TRUE(images.saveBase64(kUser, "aGVsbG8=", "inbound", "", message));
    const auto tryEverything = [&]
    {
        EXPECT_FALSE(images.clearUser(kUser));
        images.removeByConversationFrom(kUser, 1);
        EXPECT_EQ(images.prune(4000000000, 1, 300), 0U);
        EXPECT_EQ(files(), 2);
    };
    {
        const Unwritable broken(database.path(), "image_assets", "DELETE");
        tryEverything();
    }
    {
        const Unreadable broken(database.path(), "image_assets", "mime_type", "source_message_id=2");
        tryEverything();
    }
    EXPECT_EQ(images.list(kUser, "inbound", 10).size(), 2U);
    images.removeByConversationFrom(kUser, 2);
    EXPECT_EQ(files(), 1);
    EXPECT_EQ(images.prune(4000000000, 1, 300), 1U);
    EXPECT_EQ(files(), 0);
}

// ---------- 每类写入没成都说出来 ----------

TEST(WriteFailureTest, EveryStoreReportsAWriteThatFailed)
{
    TemporaryDatabase database;
    const std::string path = database.path();
    ConversationStore conversations(path);
    LearningBacklog backlog(path);
    ReminderStore reminders(path);
    ModelUsageStore usage(path);
    ImageAssetStore images(path, database.images());
    PerceptionStore perception(path);
    GroupContextStore groups(path);
    NoApi api;
    GroupListService groupList(path, api);
    conversations.append(kUser, "user", "一句", 1);
    conversations.savePersona(kUser, "人格");
    const std::int64_t stored = backlog.store("memory", kUser, "系统", "用户", "{}");
    const std::int64_t reminder = reminders.insert(kUser, "喝水", 1, "none");
    ModelUsage call;
    call.model = "m";
    call.label = "回复";
    usage.report(call);
    const std::string image = images.saveBase64(kUser, "aGVsbG8=", "inbound", "", 1).value().asset_id;
    const std::int64_t seq = groups.append(groupMessage("一句", 1));

    struct Case
    {
        std::string table;
        std::string operation;
        std::string logged;
        std::function<void()> write;
    };
    const std::vector<Case> cases = {
        {"conversations", "INSERT", "存一句对话", [&] { EXPECT_EQ(conversations.append(kUser, "user", "二", 2), 0); }},
        {"conversations", "DELETE", "撤回对话", [&] { EXPECT_FALSE(conversations.removeFrom(kUser, 1)); }},
        {"conversations", "DELETE", "清除一个人的对话", [&] { EXPECT_FALSE(conversations.clearUser(kUser)); }},
        {"context_state", "INSERT", "写上下文起点", [&] { conversations.setContextStartId(kUser, 5); }},
        {"user_persona", "INSERT", "存一个人设置的人格", [&] { conversations.savePersona(kUser, "另一个"); }},
        {"user_persona", "DELETE", "清掉一个人设置的人格", [&] { conversations.clearPersona(kUser); }},
        {"learning_backlog", "INSERT", "存一条学习积压",
         [&] { EXPECT_EQ(backlog.store("memory", kUser, "系统", "用户", "{}"), 0); }},
        {"learning_backlog", "UPDATE", "换学习积压的上下文", [&] { EXPECT_FALSE(backlog.updateContext(stored, "{}")); }},
        {"learning_backlog", "UPDATE", "给学习积压排下一次重试", [&] { EXPECT_EQ(backlog.failedAgain(stored).id, 0); }},
        {"learning_backlog", "UPDATE", "把学习积压重新排上", [&] { EXPECT_EQ(backlog.recovered(), 0U); }},
        {"learning_backlog", "DELETE", "删一条学习积压", [&] { EXPECT_FALSE(backlog.done(stored)); }},
        {"learning_backlog", "DELETE", "按属主清除学习积压", [&] { EXPECT_FALSE(backlog.clearOwner("memory", kUser)); }},
        {"reminders", "INSERT", "存一条提醒", [&] { EXPECT_EQ(reminders.insert(kUser, "吃药", 1, "none"), 0); }},
        {"reminders", "UPDATE", "把提醒标成发送中", [&] { EXPECT_FALSE(reminders.markSending(reminder, 1, 1, 1)); }},
        {"reminders", "DELETE", "删一条提醒", [&] { EXPECT_FALSE(reminders.deleteById(reminder)); }},
        {"model_calls", "INSERT", "记模型用量", [&] { usage.report(call); }},
        {"image_assets", "INSERT", "登记一张图片",
         [&] { EXPECT_FALSE(images.saveBase64(kUser, "aGVsbG8=", "inbound", "", 2)); }},
        {"image_assets", "UPDATE", "把图片挂到会话消息上", [&] { images.attachToConversation(kUser, image, 9); }},
        {"affinity", "INSERT", "观察通道亲密度写入", [&] { perception.upsertBatch({{kUser, kSomeGroup, 1, 0, 1}}); }},
        {"group_messages", "INSERT", "群内容写入", [&] { groups.append(groupMessage("二", 2)); }},
        {"group_messages", "UPDATE", "改写群消息文本", [&] { groups.updateText(kSomeGroup, seq, "改"); }},
        {"engagement_cold", "INSERT", "冷启动状态落库", [&] { groups.saveEngagementCold(kSomeGroup, {}); }},
        {"perception_meta", "INSERT", "观察状态写入", [&] { EXPECT_FALSE(groupList.setFeatureEnabled(true)); }},
        {"group_cache", "INSERT", "切换监控", [&] { EXPECT_FALSE(groupList.setMonitored(kSomeGroup, true)); }},
    };
    for (const Case &one : cases)
    {
        const Lines before = runSql(path, "SELECT * FROM " + one.table + ";");
        {
            const Unwritable broken(path, one.table, one.operation);
            const std::string log = logOf(one.write);
            EXPECT_TRUE(contains(log, "ERROR") && contains(log, one.logged)) << one.logged << "\n" << log;
            EXPECT_TRUE(contains(log, "测试：写不进去")) << "带上原因：" << one.logged;
        }
        EXPECT_EQ(runSql(path, "SELECT * FROM " + one.table + ";"), before) << one.logged;
    }
    EXPECT_EQ(runSql(path, "SELECT calls FROM model_usage;"), Lines{"1"}) << "用量两张表一起记，一起不记";
    EXPECT_TRUE(runSql(path, "SELECT * FROM monitored_groups;").empty()) << "监控与缓存一起写";
}
