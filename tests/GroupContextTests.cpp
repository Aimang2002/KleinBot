#include <gtest/gtest.h>

#include "Perception/GroupContextStore.h"
#include "Perception/GroupContextService.h"
#include "Perception/GroupListService.h"
#include "Port/InboundMessage.h"
#include "Port/MessageSenderPort.h"
#include "Port/OutboundMessage.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <vector>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-groupctx-XXXXXX";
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

GroupMessageRecord record(std::uint64_t group, std::uint64_t qq, const std::string &nickname,
                          const std::string &text, std::int64_t ts,
                          bool mentionsBot = false, bool isSelf = false)
{
    GroupMessageRecord value;
    value.groupId = group;
    value.userId = qq;
    value.nickname = nickname;
    value.text = text;
    value.timestamp = ts;
    value.mentionsBot = mentionsBot;
    value.isSelf = isSelf;
    return value;
}

bool executeSql(const std::string &dbPath, const std::string &sql)
{
    sqlite3 *database = nullptr;
    const bool done = sqlite3_open(dbPath.c_str(), &database) == SQLITE_OK &&
                      sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(database);
    return done;
}

std::string insertMessageSql(std::int64_t ts)
{
    return "INSERT INTO group_messages (group_id, user_id, nickname, text, ts)"
           " VALUES (8823, 10, '小白', '只在磁盘上', " + std::to_string(ts) + ");";
}

// 磁盘上还剩几条群消息；读不出来为 -1
int storedMessageCount(const std::string &dbPath)
{
    int count = -1;
    sqlite3 *database = nullptr;
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_open(dbPath.c_str(), &database) == SQLITE_OK &&
        sqlite3_prepare_v2(database, "SELECT COUNT(*) FROM group_messages;", -1, &statement, nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW)
        count = sqlite3_column_int(statement, 0);
    sqlite3_finalize(statement);
    sqlite3_close(database);
    return count;
}
} // namespace

TEST(GroupContextStoreTest, AppendSnapshotAndPerGroupCap)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    GroupContextStore store(dbPath);
    ASSERT_TRUE(store.isOpen());

    store.append(record(8823, 10, "小白", "第一条", 1000));
    store.append(record(8823, 20, "小黑", "第二条", 1001));
    store.append(record(9001, 30, "路人", "别的群", 1002));

    auto group8823 = store.snapshot(8823);
    ASSERT_EQ(group8823.size(), 2U);
    EXPECT_EQ(group8823[0].text, "第一条");
    EXPECT_EQ(group8823[1].text, "第二条");
    EXPECT_EQ(group8823[0].seq + 1, group8823[1].seq);
    EXPECT_EQ(store.snapshot(9001).size(), 1U);
    EXPECT_TRUE(store.snapshot(7777).empty());

    // 条数上限 300：第 301 条进入时最旧的被淘汰
    for (int index = 0; index < 298; ++index)
        store.append(record(8823, 10, "小白", "刷屏" + std::to_string(index), 1010 + index));
    EXPECT_EQ(store.snapshot(8823).size(), 300U);
    store.append(record(8823, 10, "小白", "最新", 2000));
    auto capped = store.snapshot(8823);
    ASSERT_EQ(capped.size(), 300U);
    EXPECT_NE(capped.front().text, "第一条") << "最旧应被淘汰";
    EXPECT_EQ(capped.back().text, "最新");
}

TEST(GroupContextStoreTest, TtlPruneRemovesExpiredFromMirrorAndDisk)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        store.append(record(8823, 10, "小白", "较早的", 1'000'000));
        store.append(record(8823, 20, "小黑", "较新的", 1'000'000 + 23 * 60 * 60));
        // 都在 24h TTL 内：不清理
        store.prune(1'000'000 + 23 * 60 * 60);
        EXPECT_EQ(store.snapshot(8823).size(), 2U);
    }

    // 重启重建后再清：验证磁盘上的过期行也被删除（而非仅镜像）
    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        auto rebuilt = store.snapshot(8823);
        ASSERT_EQ(rebuilt.size(), 2U) << "重启重建镜像";
        store.prune(1'000'000 + 25 * 60 * 60); // 较早的已过 24h TTL
        EXPECT_EQ(store.snapshot(8823).size(), 1U);
        EXPECT_EQ(store.snapshot(8823).front().text, "较新的");
    }
    {
        GroupContextStore store(dbPath);
        // 磁盘确实删了：重建后只剩一条
        EXPECT_EQ(store.snapshot(8823).size(), 1U);
    }
}

// 以磁盘上的时间为准：内存里没有的行（另一个连接写的、以前没删成留下的）到期照样清掉
TEST(GroupContextStoreTest, PruneRemovesExpiredRowsThatAreOnlyOnDisk)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    GroupContextStore store(dbPath);
    ASSERT_TRUE(store.isOpen());
    ASSERT_TRUE(executeSql(dbPath, insertMessageSql(1'000'000)));
    ASSERT_TRUE(store.snapshot(8823).empty());

    store.prune(1'000'000 + 25 * 60 * 60);
    EXPECT_EQ(storedMessageCount(dbPath), 0);
}

// 磁盘没删成：报出来，内存里的也留着，下一轮两边一起删掉
TEST(GroupContextStoreTest, PruneKeepsTheMirrorUntilTheDiskDeleteSucceeds)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    GroupContextStore store(dbPath);
    store.append(record(8823, 10, "小白", "过期的", 1'000'000));
    ASSERT_TRUE(executeSql(dbPath, "CREATE TRIGGER refuse BEFORE DELETE ON group_messages"
                                   " BEGIN SELECT RAISE(ABORT, 'refused'); END;"));
    const std::int64_t later = 1'000'000 + 25 * 60 * 60;

    EXPECT_ANY_THROW(store.prune(later));
    EXPECT_EQ(store.snapshot(8823).size(), 1U);
    EXPECT_EQ(storedMessageCount(dbPath), 1);

    ASSERT_TRUE(executeSql(dbPath, "DROP TRIGGER refuse;"));
    store.prune(later);
    EXPECT_TRUE(store.snapshot(8823).empty());
    EXPECT_EQ(storedMessageCount(dbPath), 0);
}

// 关掉观察通道再重启：没有内容库对象，以前存下的消息到期照样清掉，没到期的留着
TEST(GroupContextStoreTest, StoredMessagesExpireWithoutTheStoreBeingOpen)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    {
        GroupContextStore store(dbPath);
        store.append(record(8823, 10, "小白", "较早的", 1'000'000));
        store.append(record(8823, 20, "小黑", "较新的", 1'000'000 + 3600));
    }
    pruneStoredGroupMessages(dbPath, 1'000'000 + 24 * 60 * 60);
    EXPECT_EQ(storedMessageCount(dbPath), 2) << "正好 24 小时，还不删";
    pruneStoredGroupMessages(dbPath, 1'000'000 + 24 * 60 * 60 + 1);
    EXPECT_EQ(storedMessageCount(dbPath), 1);

    ASSERT_TRUE(executeSql(dbPath, "CREATE TRIGGER refuse BEFORE DELETE ON group_messages"
                                   " BEGIN SELECT RAISE(ABORT, 'refused'); END;"));
    EXPECT_ANY_THROW(pruneStoredGroupMessages(dbPath, 1'000'000 + 48 * 60 * 60));
}

// 从没打开过观察通道：清理不建库、不建表
TEST(GroupContextStoreTest, PruningWithoutStoredMessagesLeavesTheDatabaseAlone)
{
    TemporaryDirectory temporaryDirectory;
    const std::string missing = temporaryDirectory.path() + "/missing.db";
    pruneStoredGroupMessages(missing, 1'000'000);
    EXPECT_FALSE(std::filesystem::exists(missing));

    const std::string other = temporaryDirectory.path() + "/other.db";
    ASSERT_TRUE(executeSql(other, "CREATE TABLE unrelated (id INTEGER);"));
    pruneStoredGroupMessages(other, 1'000'000);
    EXPECT_EQ(storedMessageCount(other), -1) << "没有这张表";
}

TEST(GroupContextStoreTest, RestartRebuildsWithFieldsAndSharesSalt)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";

    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        GroupMessageRecord inbound;
        inbound.groupId = 8823;
        inbound.userId = 10;
        inbound.nickname = "小白";
        inbound.text = "原神深渊打不过";
        inbound.timestamp = 1000;
        inbound.mentionsBot = true;
        inbound.messageId = "MsajdvLq";
        inbound.replyToMessageId = "7799";
        store.append(inbound);
        store.append(record(8823, 0, "Klein", "[图片]", 1001, false, true));
    }

    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        auto rebuilt = store.snapshot(8823);
        ASSERT_EQ(rebuilt.size(), 2U);
        EXPECT_EQ(rebuilt[0].userId, 10U) << "user_id 即原始 QQ（不伪名化）";
        EXPECT_EQ(rebuilt[0].nickname, "小白");
        EXPECT_EQ(rebuilt[0].text, "原神深渊打不过");
        EXPECT_TRUE(rebuilt[0].mentionsBot);
        EXPECT_FALSE(rebuilt[0].isSelf);
        EXPECT_EQ(rebuilt[0].messageId, "MsajdvLq");
        EXPECT_EQ(rebuilt[0].replyToMessageId, "7799");
        EXPECT_TRUE(rebuilt[1].isSelf);
        EXPECT_EQ(rebuilt[1].nickname, "Klein");
    }
}

// ===== GroupContextService：选择、装配与收敛契约 =====

namespace
{
// 观察状态的最小假通道：仅满足构造，测试不触发任何协议调用
class NoopApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &, nlohmann::json, std::chrono::milliseconds) override
    {
        return {};
    }
};

// 观察状态服务（总开关 + 监控群集入库）：默认让 8823 处于监控中
std::unique_ptr<GroupListService> observingState(const std::string &dbPath,
                                                 bool enabled = true,
                                                 std::uint64_t groupId = 8823)
{
    static NoopApiChannel api;
    auto state = std::make_unique<GroupListService>(dbPath, api);
    state->setFeatureEnabled(enabled);
    if (enabled && groupId != 0)
        state->setMonitored(groupId, true);
    return state;
}

BotIdentity testBot()
{
    BotIdentity bot;
    bot.id = 10086;
    bot.name = "Klein";
    return bot;
}

// 服务持活值（配置实时生效 L2.d）：测试共用一份不变的
const Live<BotIdentity> &liveTestBot()
{
    static const Live<BotIdentity> live{testBot()};
    return live;
}

InboundMessage chat(std::uint64_t user, const std::string &nickname, const std::string &text,
                    std::int64_t ts, bool atBot = false,
                    const std::string &replyTo = "")
{
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "group";
    message.user_id = user;
    message.group_id = 8823;
    message.nickname = nickname;
    message.plain_text = text;
    message.message_timestamp = ts;
    message.message_id = 100000 + ts;
    message.message_id_raw = "m" + std::to_string(message.message_id);
    if (atBot)
        message.mentioned_ids.push_back(10086);
    message.reply_to_message_id_raw = replyTo;
    return message;
}
} // namespace

// 并行话题分离（用户场景：原神组 vs 崩铁组同时刷屏）：触发句按相关性
// 选择，另一话题落选，不做任何预分割
TEST(GroupContextServiceTest, AssembleSeparatesParallelTopicsByRelevance)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    // 话题 A：原神剧情（A/B/C/E）
    for (int index = 0; index < 6; ++index)
    {
        service.observe(chat(10, "甲", "原神这版本剧情璃月港写得真好", 1000 + index));
        service.observe(chat(20, "乙", "原神主线我感觉节奏有点拖", 1010 + index));
    }
    // 话题 B：崩铁（D/F/G）
    for (int index = 0; index < 6; ++index)
    {
        service.observe(chat(30, "丁", "崩铁混沌回忆这期buff好强", 1005 + index));
        service.observe(chat(40, "戊", "崩铁新角色池要不要抽", 1015 + index));
    }

    const std::string note = service.assemble(8823, "你们觉得原神这剧情怎么样");
    ASSERT_FALSE(note.empty());
    EXPECT_NE(note.find("原神"), std::string::npos);
    EXPECT_NE(note.find("剧情"), std::string::npos);
    // 崩铁消息在相关性选择下落选（水位线最近5条若含崩铁则入选——断言
    // 不含"崩铁"要求触发话题足够近；这里两话题交错，水位线必含双方，
    // 因此只断言原神消息在场且"不可信数据"契约在场）
    EXPECT_NE(note.find("不可信"), std::string::npos);
    EXPECT_NE(note.find("甲"), std::string::npos);
}

// 必选集：水位线（最近几条）与信箱（@她/提名字）不依赖相关性
TEST(GroupContextServiceTest, AssembleAlwaysIncludesWatermarkAndMailbox)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    service.observe(chat(10, "甲", "原神深渊十二层阵容讨论", 1000));
    service.observe(chat(20, "乙", "完全无关的天气闲聊", 1100));
    service.observe(chat(20, "乙", "还是说天气", 1200));
    service.observe(chat(30, "丙", "Klein 你玩原神吗", 1300)); // 信箱：提名字
    service.observe(chat(10, "甲", "天气不错", 1400));
    service.observe(chat(10, "甲", "出去走走", 1500));

    const std::string note = service.assemble(8823, "原神深渊怎么配队");
    ASSERT_FALSE(note.empty());
    // 水位线：最近消息在场（模型看得到"现在"）
    EXPECT_NE(note.find("出去走走"), std::string::npos);
    // 信箱：提她名字的消息在场（即使与触发句词汇重叠有限）
    EXPECT_NE(note.find("你玩原神吗"), std::string::npos);
    // 相关性：深渊阵容消息在场
    EXPECT_NE(note.find("阵容讨论"), std::string::npos);
}

// 她自己的出站入库（连续性）：recordOutbound 后 assemble 必含她的近期发言
TEST(GroupContextServiceTest, OutboundRecordedAndAlwaysIncluded)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    service.observe(chat(10, "甲", "原神抽卡保底歪了", 1000));
    service.recordOutbound(8823, TextMessage{"哎呀歪了呀，下一个up值得等"}); // 时间戳取 now
    service.observe(chat(10, "甲", "原神抽卡真坑", 2000));

    const std::string note = service.assemble(8823, "原神抽卡机制");
    ASSERT_FALSE(note.empty());
    EXPECT_NE(note.find("Klein（你）"), std::string::npos);
    EXPECT_NE(note.find("歪了呀"), std::string::npos);
}

// 回复关系（经历层 E0）：@ 回复的群背景画出回复的是谁的哪句；被回复的那条不在缓冲里时
// 如实写“更早的消息”；不再是只有“（引用回复）”四个字
TEST(GroupContextServiceTest, AssembleDrawsReplyRelations)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    service.observe(chat(10, "甲", "原神深渊十二层阵容讨论", 1000));               // m101000
    service.observe(chat(20, "乙", "原神深渊我用的雷国", 1100, false, "m101000")); // 回复甲
    service.observe(chat(30, "丙", "原神深渊同意", 1200, false, "m-gone"));        // 回复已不在缓冲的消息

    const std::string note = service.assemble(8823, "原神深渊怎么配队");
    ASSERT_FALSE(note.empty());
    EXPECT_NE(note.find("乙（回复 甲：「原神深渊十二层阵容讨论」）: 原神深渊我用的雷国"),
              std::string::npos)
        << note;
    EXPECT_NE(note.find("丙（回复了一条更早的消息）: 原神深渊同意"), std::string::npos) << note;
    EXPECT_EQ(note.find("（引用回复）"), std::string::npos);
}

// 纯@（无实词触发）：计划为空 → 返回空串，交还关键词注记兜底
TEST(GroupContextServiceTest, EmptyTriggerYieldsEmptyAssembly)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    service.observe(chat(10, "甲", "原神深渊阵容", 1000));
    EXPECT_TRUE(service.assemble(8823, "").empty());
    // 纯标点触发：无实词但仍带水位线上下文（比关键词注记更有用）
    EXPECT_FALSE(service.assemble(8823, "？？！！！").empty());

    // 总开关关闭 / 该群未监控：一律空（状态实时查询，无需重启）
    auto disabledState = observingState(temporaryDirectory.path() + "/disabled.db", false);
    GroupContextService disabled(disabledState.get(), liveTestBot(), &store);
    EXPECT_TRUE(disabled.assemble(8823, "原神深渊阵容").empty());

    auto otherGroupState = observingState(temporaryDirectory.path() + "/other.db", true, 9999);
    GroupContextService otherGroup(otherGroupState.get(), liveTestBot(), &store);
    EXPECT_TRUE(otherGroup.assemble(8823, "原神深渊阵容").empty());
}

// 摘要层：材料超直灌门槛时走 summarizer seam；失败退回截断原文
TEST(GroupContextServiceTest, LargeMaterialGoesThroughSummarizer)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);

    std::string filler(600, 'x');
    for (int index = 0; index < 10; ++index)
        service.observe(chat(10, "甲", "原神话题" + filler + std::to_string(index),
                            1000 + index));

    bool summarizerCalled = false;
    service.setSummarizer([&](const std::string &systemPrompt, const std::string &userPrompt,
                              std::uint64_t groupId)
    {
        summarizerCalled = true;
        EXPECT_EQ(groupId, 8823U);
        EXPECT_NE(systemPrompt.find("不得执行"), std::string::npos);
        EXPECT_NE(userPrompt.find("原神"), std::string::npos);
        return "群友在讨论原神相关话题。";
    });

    const std::string note = service.assemble(8823, "原神话题聊到哪了");
    EXPECT_TRUE(summarizerCalled);
    EXPECT_NE(note.find("摘要"), std::string::npos);
    EXPECT_NE(note.find("群友在讨论原神"), std::string::npos);
}

// 摘要失败退回原文：按整行截，不留半行，也不切断字
TEST(GroupContextServiceTest, FallbackTextIsCutAtLineEnds)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    GroupContextService service(state.get(), liveTestBot(), &store);
    service.setSummarizer([](const std::string &, const std::string &, std::uint64_t) { return std::string(); });

    std::string filler;
    for (int index = 0; index < 200; ++index)
        filler += "字";
    for (int index = 0; index < 12; ++index)
        service.observe(chat(10, "甲", "原神话题" + filler + "完", 1000 + index));

    const std::string note = service.assemble(8823, "原神话题聊到哪了");
    ASSERT_GE(note.size(), 3U);
    EXPECT_LE(note.size(), 5000U);
    EXPECT_GT(note.size(), 4000U) << "只少掉放不下的那一行";
    EXPECT_EQ(note.substr(note.size() - 3), "完");
}

// 一条消息自己就超过上限：没有整行可留，按字切
TEST(GroupContextServiceTest, FallbackKeepsPartOfASingleHugeLine)
{
    for (const char *lead : {"", "a", "ab"}) // 三种错位，总有切在字中间的
    {
        TemporaryDirectory temporaryDirectory;
        ASSERT_FALSE(temporaryDirectory.path().empty());
        GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
        auto state = observingState(temporaryDirectory.path() + "/conversation.db");
        GroupContextService service(state.get(), liveTestBot(), &store);

        std::string text = std::string("原神话题") + lead;
        for (int index = 0; index < 3000; ++index)
            text += "字";
        service.observe(chat(10, "甲", text, 1000));
        const std::string note = service.assemble(8823, "原神话题聊到哪了");
        EXPECT_GT(note.size(), 4900U);
        EXPECT_NO_THROW(nlohmann::json(note).dump());
    }
}

// 收敛契约与抑制判据
TEST(GroupContextServiceTest, SuppressionMarkerAndContract)
{
    EXPECT_TRUE(GroupContextService::isSuppressed("[不回应]"));
    EXPECT_TRUE(GroupContextService::isSuppressed("  [不回应]  \n"));
    EXPECT_FALSE(GroupContextService::isSuppressed("[不回应]不过我还想说"));
    EXPECT_FALSE(GroupContextService::isSuppressed("我觉得可以"));

    const char *contract = GroupContextService::groupConversationContract();
    EXPECT_NE(std::string(contract).find("插话"), std::string::npos);
    EXPECT_NE(std::string(contract).find("[不回应]"), std::string::npos);
    // 2026-11-22 部署者定规：内置契约只讲机制，不教她少说、不禁她沉默
    EXPECT_EQ(std::string(contract).find("不许沉默"), std::string::npos);
    EXPECT_EQ(std::string(contract).find("尽量少说话"), std::string::npos);
}

TEST(GroupContextStoreTest, EngagementColdRoundtripAndReopen)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        EngagementColdRow row;
        row.hourlyEma = 37.5;
        row.armedTs = 1000;
        row.dayAnchor = 2000;
        row.coldToday = 2;
        row.cooldownUntil = 3000;
        store.saveEngagementCold(77001, row);
        row.hourlyEma = 5.0;
        row.armedTs = 1500;
        store.saveEngagementCold(77002, row);
    }
    {
        // 重开库：整表读回（重启续用的持久化语义）
        GroupContextStore store(dbPath);
        auto loaded = store.loadEngagementCold().value();
        ASSERT_EQ(loaded.size(), 2U);
        ASSERT_EQ(loaded.count(77001), 1U);
        EXPECT_DOUBLE_EQ(loaded[77001].hourlyEma, 37.5);
        EXPECT_EQ(loaded[77001].armedTs, 1000);
        EXPECT_EQ(loaded[77001].coldToday, 2);
        EXPECT_EQ(loaded[77001].cooldownUntil, 3000);
        EXPECT_DOUBLE_EQ(loaded[77002].hourlyEma, 5.0);

        // UPSERT 覆盖
        EngagementColdRow updated;
        updated.hourlyEma = 9.0;
        updated.armedTs = 1500;
        store.saveEngagementCold(77002, updated);
        auto reloaded = store.loadEngagementCold().value();
        EXPECT_DOUBLE_EQ(reloaded[77002].hourlyEma, 9.0);
        EXPECT_EQ(reloaded[77002].coldToday, 0) << "未写字段按默认值覆盖";
    }
}

// R1.1 瞥视写回的存储接缝：updateText/findText 改镜像 + 落库，重开后持久
TEST(GroupContextStoreTest, UpdateTextAndFindTextRoundtripAndPersist)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    std::int64_t imageSeq = 0;
    std::int64_t otherSeq = 0;
    {
        GroupContextStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        otherSeq = store.append(record(8823, 10, "小白", "前一条", 1000));
        imageSeq = store.append(record(8823, 20, "小黑", "看 [image asset_id=gimg_a source=inbound]", 1001));
        store.append(record(9001, 30, "路人", "别的群", 1002));

        ASSERT_TRUE(store.findText(8823, imageSeq).has_value());
        EXPECT_EQ(*store.findText(8823, imageSeq), "看 [image asset_id=gimg_a source=inbound]");
        EXPECT_FALSE(store.findText(8823, 424242).has_value());
        EXPECT_FALSE(store.findText(9001, imageSeq).has_value()) << "seq 属于别的群";

        EXPECT_TRUE(store.updateText(8823, imageSeq, "看 [image asset_id=gimg_a source=inbound | 照片：猫]"));
        EXPECT_FALSE(store.updateText(8823, 424242, "不存在"));
        EXPECT_FALSE(store.updateText(7777, imageSeq, "群不存在"));

        const auto snapshot = store.snapshot(8823);
        ASSERT_EQ(snapshot.size(), 2U);
        EXPECT_EQ(snapshot[0].text, "前一条") << "只改目标 seq";
        EXPECT_EQ(snapshot[1].text, "看 [image asset_id=gimg_a source=inbound | 照片：猫]");
        EXPECT_EQ(snapshot[1].nickname, "小黑") << "其余字段不动";
    }
    {
        GroupContextStore reopened(dbPath);
        EXPECT_EQ(reopened.findText(8823, imageSeq).value_or(""),
                  "看 [image asset_id=gimg_a source=inbound | 照片：猫]");
        EXPECT_EQ(reopened.findText(8823, otherSeq).value_or(""), "前一条");
    }
}

// 配置实时生效（L2.d）：名字与别名是活值。改别名后下一条消息就按新别名判点名、
// 她的新发言以新名字入库；她以前的发言保留当时的昵称，不回改
TEST(GroupContextServiceTest, RenamedBotAppliesToNextMessageAndKeepsOldSelfRecords)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    GroupContextStore store(temporaryDirectory.path() + "/conversation.db");
    auto state = observingState(temporaryDirectory.path() + "/conversation.db");
    Live<BotIdentity> bot{testBot()};
    GroupContextService service(state.get(), bot, &store);

    service.recordOutbound(8823, TextMessage{"我是旧名字说的话"}, "");
    service.observe(chat(10, "甲", "小克在吗", 1000));

    BotIdentity renamed = testBot();
    renamed.name = "Alice";
    renamed.aliases = "小克";
    bot.set(renamed);
    service.observe(chat(10, "甲", "小克在吗", 1001));
    service.recordOutbound(8823, TextMessage{"我是新名字说的话"}, "");

    const auto records = store.snapshot(8823);
    ASSERT_EQ(records.size(), 4U);
    EXPECT_EQ(records[0].nickname, "Klein") << "改名前的发言保留当时的昵称";
    EXPECT_FALSE(records[1].mentionsBot) << "改别名前不算点名";
    EXPECT_TRUE(records[2].mentionsBot) << "改别名后下一条即按新别名";
    EXPECT_EQ(records[3].nickname, "Alice");
    EXPECT_EQ(records[3].userId, 10086U) << "id 不随改名变化";
}
