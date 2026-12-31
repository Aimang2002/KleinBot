#include <gtest/gtest.h>

#include "Action/CancelReminderAction.h"
#include "Action/ListRemindersAction.h"
#include "Action/SetReminderAction.h"
#include "Application/DeliveryReceiptFanout.h"
#include "Network/DeliveryReceiptRegistry.h"
#include "Persistence/ReminderStore.h"
#include "Reminder/ReminderService.h"
#include "Reminder/ReminderTime.h"
#include "utils/StepGuard.h"

#include <cstdlib>
#include <filesystem>
#include <sqlite3.h>
#include <stdexcept>
#include <string>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-reminder-tests-XXXXXX";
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

// 未来一小时的本地 ISO 时间，保证 set 校验稳定通过
std::string futureIsoTime()
{
    return formatLocal(nowSeconds() + 3600);
}

DeliveryReceipt receiptFor(const DueEvent &event, const std::string &status)
{
    DeliveryReceipt receipt;
    receipt.correlation_id = event.correlation_id;
    receipt.status = status;
    return receipt;
}

// 重试的时间按真实时钟排，这里往后拨到它一定到期
std::vector<DueEvent> popRetry(ReminderService &service)
{
    return service.popDue(nowSeconds() + ReminderService::kRetryDelaySeconds);
}

bool executeSql(const std::string &dbPath, const std::string &sql)
{
    sqlite3 *database = nullptr;
    const bool done = sqlite3_open(dbPath.c_str(), &database) == SQLITE_OK &&
                      sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(database);
    return done;
}
}

TEST(ReminderTimeTest, ParsesIsoLocalWithTSeparatorAndSpaceSeparator)
{
    const auto withT = parseIsoLocal("2026-08-20T09:30");
    const auto withSpace = parseIsoLocal("2026-08-20 09:30");
    ASSERT_TRUE(withT.has_value());
    ASSERT_TRUE(withSpace.has_value());
    EXPECT_EQ(*withT, *withSpace);
    EXPECT_EQ(formatLocal(*withT), "2026-08-20 09:30");
}

TEST(ReminderTimeTest, RejectsInvalidDatesAndFormats)
{
    EXPECT_FALSE(parseIsoLocal("2026-02-30T09:30").has_value()); // 2 月 30 日
    EXPECT_FALSE(parseIsoLocal("2026-13-01T09:30").has_value()); // 月越界
    EXPECT_FALSE(parseIsoLocal("2026-08-20T24:00").has_value()); // 时越界
    EXPECT_FALSE(parseIsoLocal("2026-08-20T9:30").has_value());  // 长度不符
    EXPECT_FALSE(parseIsoLocal("2026/08/20 09:30").has_value()); // 分隔符不符
    EXPECT_FALSE(parseIsoLocal("").has_value());
}

TEST(ReminderTimeTest, RollsRecurringOccurrenceStrictlyAfterNow)
{
    constexpr int64_t daily = 86400;
    const int64_t scheduledAt = 1000;
    // 未到期：保持原时间
    EXPECT_EQ(nextOccurrenceAfter(scheduledAt, "daily", 900), scheduledAt);
    // 已过期 10 小时：滚动一天
    EXPECT_EQ(nextOccurrenceAfter(scheduledAt, "daily", scheduledAt + 36000),
              scheduledAt + daily);
    // 已过期一天多：滚动两天
    EXPECT_EQ(nextOccurrenceAfter(scheduledAt, "daily", scheduledAt + daily + 1),
              scheduledAt + 2 * daily);
    EXPECT_EQ(nextOccurrenceAfter(scheduledAt, "weekly", scheduledAt + 1),
              scheduledAt + 604800);
    EXPECT_EQ(nextOccurrenceAfter(scheduledAt, "none", scheduledAt + 1), 0);
}

TEST(ReminderStoreIntegrationTest, InsertsListsCountsDeletesAndUpdates)
{
    TemporaryDirectory temporaryDirectory;
    ASSERT_FALSE(temporaryDirectory.path().empty());
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");

    const int64_t first = store.insert(10, "first", 2000, "none");
    const int64_t second = store.insert(10, "second", 1000, "daily");
    const int64_t other = store.insert(20, "other", 1500, "none");
    EXPECT_GT(first, 0);
    EXPECT_GT(second, 0);
    EXPECT_GT(other, 0);

    // listForUser 按 trigger_at 升序，用户隔离
    const auto userTen = store.listForUser(10).value();
    ASSERT_EQ(userTen.size(), 2U);
    EXPECT_EQ(userTen[0].content, "second");
    EXPECT_EQ(userTen[0].repeat_rule, "daily");
    EXPECT_EQ(userTen[1].content, "first");
    EXPECT_EQ(store.listForUser(20).value().size(), 1U);
    EXPECT_EQ(store.countForUser(10), 2U);

    EXPECT_TRUE(store.updateTrigger(second, 3000));
    const auto updated = store.listForUser(10).value();
    EXPECT_EQ(updated[1].trigger_at, 3000);

    EXPECT_TRUE(store.deleteById(first));
    EXPECT_FALSE(store.deleteById(first));
    EXPECT_EQ(store.countForUser(10), 1U);

    // loadPending 返回全部用户，按 trigger_at 升序
    const auto pending = store.loadPending().value();
    ASSERT_EQ(pending.size(), 2U);
    EXPECT_LE(pending[0].trigger_at, pending[1].trigger_at);
}

TEST(ReminderServiceTest, FiresOneShotOnceAndRollsDailyForward)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);

    const int64_t now = nowSeconds();
    const int64_t oneShotAt = now + 60;
    const int64_t dailyAt = now + 120;
    const int64_t oneShotId = service.add(10, "one-shot", oneShotAt, "none");
    const int64_t dailyId = service.add(10, "daily-item", dailyAt, "daily");
    EXPECT_GT(oneShotId, 0);
    EXPECT_GT(dailyId, 0);

    // 未到期不出队
    EXPECT_TRUE(service.popDue(now).empty());

    // 到期：一次性删除，每日滚动到下一天
    const auto due = service.popDue(oneShotAt + 1);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0].id, oneShotId);
    EXPECT_EQ(due[0].content, "one-shot");
    EXPECT_FALSE(due[0].late);
    const auto second = service.popDue(dailyAt + 1);
    ASSERT_EQ(second.size(), 1U);
    EXPECT_EQ(second[0].id, dailyId);
    // 返回的是刚触发的事件，scheduled_at 为本次原定时间；下一次由 list 断言覆盖
    EXPECT_EQ(second[0].scheduled_at, dailyAt);

    // 一次性已删行，每日仍在队列且滚动后不会再触发
    const auto remaining = service.list(10).value();
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_EQ(remaining[0].id, dailyId);
    EXPECT_EQ(remaining[0].trigger_at, dailyAt + 86400);
    EXPECT_TRUE(service.popDue(dailyAt + 1).empty());
    EXPECT_EQ(service.cancel(10, oneShotId), ReminderService::CancelResult::NotFound);
}

TEST(ReminderServiceTest, SameSecondEventsBothFire)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);

    const int64_t now = nowSeconds();
    const int64_t trigger = now + 60;
    service.add(10, "first-at-same-second", trigger, "none");
    service.add(20, "second-at-same-second", trigger, "none");

    const auto due = service.popDue(trigger);
    ASSERT_EQ(due.size(), 2U);
    EXPECT_EQ(due[0].content, "first-at-same-second");
    EXPECT_EQ(due[1].content, "second-at-same-second");
    EXPECT_TRUE(service.popDue(trigger).empty());
}

TEST(ReminderServiceTest, CancelValidatesOwnership)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);

    const int64_t id = service.add(10, "mine", nowSeconds() + 600, "none");
    EXPECT_GT(id, 0);
    EXPECT_EQ(service.cancel(20, id), ReminderService::CancelResult::NotFound);
    EXPECT_EQ(service.cancel(10, id), ReminderService::CancelResult::Cancelled);
    EXPECT_TRUE(service.list(10).value().empty());
}

TEST(ReminderServiceTest, RecoversMissedOneShotWithinWindowAndDropsBeyond)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const int64_t now = nowSeconds();
    {
        // 直接写库模拟重启前的存量数据
        ReminderStore store(dbPath);
        store.insert(10, "missed-recently", now - 3600, "none");
        store.insert(20, "missed-too-late", now - 90000, "none");
    }
    ReminderStore store(dbPath);
    ReminderService service(store);

    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0].content, "missed-recently");
    EXPECT_TRUE(due[0].late);
    // 超窗事件被丢弃，两条都不再存在
    EXPECT_TRUE(store.loadPending().value().empty());
}

TEST(ReminderServiceTest, RecoversMissedDailyByFiringOnceThenRolling)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const int64_t now = nowSeconds();
    const int64_t missedAt = now - 3600;
    {
        ReminderStore store(dbPath);
        store.insert(10, "daily-missed", missedAt, "daily");
    }
    ReminderStore store(dbPath);
    ReminderService service(store);

    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0].content, "daily-missed");
    EXPECT_TRUE(due[0].late);
    EXPECT_EQ(due[0].scheduled_at, missedAt);

    // 补发一次后滚动到下一次（严格晚于 now），不再立即触发
    EXPECT_TRUE(service.popDue(now).empty());
    const auto remaining = service.list(10).value();
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_GT(remaining[0].trigger_at, now);
    EXPECT_EQ(remaining[0].repeat_rule, "daily");
}

// Issue #27：取出时只标“发送中”，确认送达才删
TEST(ReminderDeliveryTest, OneShotIsDeletedOnlyAfterItWasDelivered)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    const int64_t now = nowSeconds();
    const int64_t id = service.add(10, "喝水", now, "none");

    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_FALSE(due[0].correlation_id.empty());
    ASSERT_EQ(store.loadSending().value().size(), 1U) << "还没有送达结果：库里要留着";
    // 已经响了、收不回来：不列出，也不能取消
    EXPECT_TRUE(service.list(10).value().empty());
    EXPECT_EQ(service.cancel(10, id), ReminderService::CancelResult::NotFound);
    EXPECT_EQ(service.pendingCount(10), 0U);

    DeliveryReceipt someoneElse;
    someoneElse.correlation_id = "outreach-1-1";
    someoneElse.status = "sent";
    service.onReceipt(someoneElse);
    EXPECT_EQ(store.loadSending().value().size(), 1U) << "别人的回执不算";

    service.onReceipt(receiptFor(due[0], "sent"));
    EXPECT_TRUE(store.loadSending().value().empty());
    EXPECT_TRUE(store.loadPending().value().empty());
}

// Issue #27：渲染途中或还在发送队列里时进程退出，下次启动补发
TEST(ReminderDeliveryTest, RestartWhileSendingSendsItAgain)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const int64_t now = nowSeconds();
    std::string firstCorrelation;
    {
        ReminderStore store(dbPath);
        ReminderService service(store);
        service.add(10, "喝水", now, "none");
        const auto due = service.popDue(now);
        ASSERT_EQ(due.size(), 1U);
        firstCorrelation = due[0].correlation_id;
    }
    {
        ReminderStore store(dbPath);
        ReminderService service(store);
        const auto due = service.popDue(nowSeconds());
        ASSERT_EQ(due.size(), 1U);
        EXPECT_EQ(due[0].content, "喝水");
        EXPECT_EQ(due[0].scheduled_at, now);
        EXPECT_TRUE(due[0].late);
        EXPECT_NE(due[0].correlation_id, firstCorrelation);
        EXPECT_TRUE(service.popDue(nowSeconds()).empty()) << "只补发一次";
        service.onReceipt(receiptFor(due[0], "sent"));
    }
    ReminderStore store(dbPath);
    ReminderService service(store);
    EXPECT_TRUE(service.popDue(nowSeconds()).empty());
}

// Issue #27：明确失败隔一分钟再送，一共三次；用完留在库里标成失败，重启也不再自动发
TEST(ReminderDeliveryTest, RejectedReminderIsRetriedThenKeptAsFailed)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const int64_t now = nowSeconds();
    int64_t id = 0;
    {
        ReminderStore store(dbPath);
        ReminderService service(store);
        // 回执走真实的登记表与扇出
        DeliveryReceiptFanout fanout;
        fanout.addSink(&service);
        DeliveryReceiptRegistry registry(&fanout);
        const auto reject = [&registry](const DueEvent &event)
        {
            OneBotApiResult result;
            result.echo = registry.track(event.correlation_id);
            result.status = "failed";
            result.retcode = 1200;
            EXPECT_TRUE(registry.resolve(result));
        };

        id = service.add(10, "喝水", now, "none");
        auto due = service.popDue(now);
        ASSERT_EQ(due.size(), 1U);
        for (int attempt = 1; attempt < ReminderService::kMaxAttempts; ++attempt)
        {
            reject(due[0]);
            EXPECT_TRUE(service.popDue(now + ReminderService::kRetryDelaySeconds - 1).empty())
                << "不到一分钟不重试";
            EXPECT_EQ(service.list(10).value().size(), 1U) << "等着重试时看得到";
            due = popRetry(service);
            ASSERT_EQ(due.size(), 1U);
            EXPECT_EQ(due[0].scheduled_at, now) << "说给用户的仍是原定时间";
        }
        reject(due[0]);
        EXPECT_TRUE(service.popDue(now + 86400).empty());
    }

    ReminderStore store(dbPath);
    ReminderService service(store);
    EXPECT_TRUE(service.popDue(nowSeconds() + 86400).empty()) << "重启后也不再自动发";
    const auto kept = service.list(10).value();
    ASSERT_EQ(kept.size(), 1U);
    EXPECT_EQ(kept[0].state, reminder_state::kFailed);
    EXPECT_EQ(service.pendingCount(10), 0U) << "不占待触发名额";
    ListRemindersAction listAction(service);
    EXPECT_NE(listAction.execute({}, {10, 0, ""}).content.find("没能送达"), std::string::npos);
    EXPECT_EQ(service.cancel(10, id), ReminderService::CancelResult::Cancelled);
    EXPECT_TRUE(service.list(10).value().empty());
}

// 超时、断连时可能已经送到：按送达处理，不重发
TEST(ReminderDeliveryTest, UnknownReceiptCountsAsDelivered)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    const int64_t now = nowSeconds();
    service.add(10, "喝水", now, "none");
    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);

    service.onReceipt(receiptFor(due[0], "unknown"));
    EXPECT_TRUE(store.loadSending().value().empty());
    EXPECT_TRUE(popRetry(service).empty());
}

// 渲染或投递途中抛异常：不会有回执，由定时线程说明没送到；上一次尝试迟到的回执不影响这一次
TEST(ReminderDeliveryTest, ExceptionWhileSendingIsRetried)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    const int64_t now = nowSeconds();
    service.add(10, "喝水", now, "none");
    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);

    StepGuard guard("测试线程", {}, [](StepGuard::Severity, const std::string &) {});
    if (!guard.run("送达提醒", [] { throw std::runtime_error("渲染出错"); }))
        service.reportFailure(due[0]);

    const auto retried = popRetry(service);
    ASSERT_EQ(retried.size(), 1U);
    EXPECT_EQ(retried[0].content, "喝水");
    service.onReceipt(receiptFor(due[0], "sent"));
    EXPECT_EQ(store.loadSending().value().size(), 1U);
}

// 重复提醒：这一次没送到只重试这一次，不影响下一次，也不会排成两份
TEST(ReminderDeliveryTest, DailyReminderRetriesThisOccurrenceAndKeepsTheNext)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    const int64_t now = nowSeconds();
    const int64_t tomorrow = now + 86400;
    service.add(10, "吃药", now, "daily");

    auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 1U);
    service.onReceipt(receiptFor(due[0], "failed"));
    due = popRetry(service);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0].scheduled_at, now);
    service.onReceipt(receiptFor(due[0], "sent"));
    ASSERT_EQ(service.list(10).value().size(), 1U);
    EXPECT_EQ(service.list(10).value()[0].trigger_at, tomorrow);
    EXPECT_EQ(service.popDue(tomorrow).size(), 1U);
}

// 重复提醒三次都没送到：只放弃这一次，不标成失败，下一次照常、次数重新数
TEST(ReminderDeliveryTest, DailyReminderGivesUpOnlyThisOccurrence)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    const int64_t now = nowSeconds();
    service.add(10, "吃药", now, "daily");

    auto due = service.popDue(now);
    for (int attempt = 1; attempt < ReminderService::kMaxAttempts; ++attempt)
    {
        ASSERT_EQ(due.size(), 1U);
        service.onReceipt(receiptFor(due[0], "failed"));
        due = popRetry(service);
    }
    ASSERT_EQ(due.size(), 1U);
    service.onReceipt(receiptFor(due[0], "failed"));
    EXPECT_TRUE(popRetry(service).empty());

    const auto kept = service.list(10).value();
    ASSERT_EQ(kept.size(), 1U);
    EXPECT_EQ(kept[0].state, reminder_state::kWaiting);
    EXPECT_EQ(kept[0].trigger_at, now + 86400);
    due = service.popDue(kept[0].trigger_at);
    ASSERT_EQ(due.size(), 1U);
    EXPECT_EQ(due[0].attempts, 1);
}

// 重复提醒停在“发送中”时重启：补发这一次，之后仍按原来的钟点；停机跨过了下一次时只补最近的
TEST(ReminderDeliveryTest, RestartWhileSendingDailyKeepsItsSchedule)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const int64_t now = nowSeconds();
    const int64_t today = now - 3600;
    const int64_t yesterday = today - 86400;
    {
        ReminderStore store(dbPath);
        const int64_t recent = store.insert(10, "今天的没送到", today, "daily");
        store.markSending(recent, today, 1, today + 86400);
        const int64_t old = store.insert(20, "昨天的没送到", yesterday, "daily");
        store.markSending(old, yesterday, 1, today);
    }
    ReminderStore store(dbPath);
    ReminderService service(store);
    const auto due = service.popDue(now);
    ASSERT_EQ(due.size(), 2U);
    for (const DueEvent &event : due)
    {
        EXPECT_EQ(event.scheduled_at, today) << event.content;
        EXPECT_TRUE(event.late) << event.content;
        service.onReceipt(receiptFor(event, "sent"));
    }
    for (const uint64_t user : {10, 20})
    {
        ASSERT_EQ(service.list(user).value().size(), 1U);
        EXPECT_EQ(service.list(user).value()[0].trigger_at, today + 86400);
    }
}

// 旧程序建的表没有送达状态的三列：打开时补上，旧行照常触发；旧程序的语句在补过列的表上照常可用
TEST(ReminderStoreIntegrationTest, AddsDeliveryColumnsToAnOldTable)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    const std::string now = std::to_string(nowSeconds());
    const std::string oldInsert =
        "INSERT INTO reminders (user_id, content, trigger_at, repeat_rule, created_at) VALUES (10, ";
    ASSERT_TRUE(executeSql(dbPath, "CREATE TABLE reminders ("
                                   " id INTEGER PRIMARY KEY AUTOINCREMENT,"
                                   " user_id INTEGER NOT NULL,"
                                   " content TEXT NOT NULL,"
                                   " trigger_at INTEGER NOT NULL,"
                                   " repeat_rule TEXT NOT NULL DEFAULT 'none',"
                                   " created_at INTEGER NOT NULL);" +
                                       oldInsert + "'旧提醒', " + now + ", 'none', " + now + ");"));
    {
        ReminderStore store(dbPath);
        ASSERT_TRUE(store.isOpen());
        ReminderService service(store);
        const auto due = service.popDue(nowSeconds());
        ASSERT_EQ(due.size(), 1U);
        EXPECT_EQ(due[0].content, "旧提醒");
        service.onReceipt(receiptFor(due[0], "sent"));
    }
    ASSERT_TRUE(executeSql(dbPath, oldInsert + "'换回旧程序时设的', " + now + ", 'none', " + now + ");"));
    ReminderStore store(dbPath);
    ReminderService service(store);
    ASSERT_EQ(service.list(10).value().size(), 1U);
    EXPECT_EQ(service.popDue(nowSeconds()).size(), 1U);
}

// 旧表没有“在哪设的”这一列：打开时补上，旧行不知道来源，新设的记下来
TEST(ReminderOriginTest, AddsTheColumnToAnOldTableAndRecordsNewOnes)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    { ReminderStore store(dbPath); }
    ASSERT_TRUE(executeSql(dbPath, "ALTER TABLE reminders DROP COLUMN origin;"
                                   "INSERT INTO reminders (user_id, content, trigger_at, created_at)"
                                   " VALUES (10, '以前的', " +
                                       std::to_string(nowSeconds()) + ", 1);"));
    ReminderStore store(dbPath);
    ReminderService service(store);
    SetReminderAction action(service);
    ActionContext context{10, 0, ""};
    context.conversation_id = "会话甲";
    action.execute({{"content", "喝水"}, {"time", futureIsoTime()}}, context);

    const auto reminders = service.list(10).value();
    ASSERT_EQ(reminders.size(), 2U);
    EXPECT_EQ(reminders[0].content, "以前的");
    EXPECT_EQ(reminders[0].origin, "");
    EXPECT_EQ(reminders[1].origin, "会话甲");
}

// 补不上这一列（表已经有 2000 列，是 SQLite 的上限）：照常设、列、触发，只是不知道在哪设的
TEST(ReminderOriginTest, RemindersKeepWorkingWhenTheColumnCannotBeAdded)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/reminders.db";
    std::string ddl = "CREATE TABLE reminders (id INTEGER PRIMARY KEY AUTOINCREMENT, user_id INTEGER, content TEXT,"
                      " trigger_at INTEGER, repeat_rule TEXT, created_at INTEGER,"
                      " state TEXT NOT NULL DEFAULT 'waiting', occurrence_at INTEGER NOT NULL DEFAULT 0,"
                      " attempts INTEGER NOT NULL DEFAULT 0";
    for (int column = 10; column <= 2000; ++column)
        ddl += ", filler" + std::to_string(column) + " INTEGER";
    ASSERT_TRUE(executeSql(dbPath, ddl + ");"));

    ReminderStore store(dbPath);
    ASSERT_TRUE(store.isOpen());
    ReminderService service(store);
    EXPECT_GT(service.add(10, "喝水", nowSeconds(), "none", "会话甲"), 0);
    ASSERT_EQ(service.list(10).value().size(), 1U);
    EXPECT_EQ(service.list(10).value()[0].content, "喝水");
    EXPECT_EQ(service.list(10).value()[0].origin, "");
    EXPECT_EQ(service.popDue(nowSeconds()).size(), 1U);
}

TEST(ReminderOriginTest, TheListSaysWhereOnlyWhenAsked)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    ListRemindersAction action(service);
    const int64_t at = nowSeconds() + 600;
    service.add(10, "喝水", at, "daily", "会话甲");
    ActionContext context{10, 0, ""};
    const std::string head = "当前共有 1 条提醒：\n编号 1：" + formatLocal(at) + "，每天重复：";
    EXPECT_EQ(action.execute(nlohmann::json::object(), context).content, head + "喝水");
    context.reminder_place_of = [](const std::string &origin) { return "在" + origin; };
    EXPECT_EQ(action.execute(nlohmann::json::object(), context).content, head + "[在会话甲] 喝水");
}

TEST(SetReminderActionTest, RegistersValidReminderAndReportsId)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    SetReminderAction action(service);

    const std::string iso = futureIsoTime();
    const ActionResult result = action.execute(
        {{"content", "喝水"}, {"time", iso}, {"repeat", "daily"}},
        {10, 0, "每天早上提醒我喝水"});
    EXPECT_NE(result.content.find("提醒已设置"), std::string::npos);
    EXPECT_NE(result.content.find("每天重复"), std::string::npos);
    ASSERT_EQ(service.list(10).value().size(), 1U);
    EXPECT_EQ(service.list(10).value()[0].content, "喝水");
    EXPECT_EQ(service.list(10).value()[0].repeat_rule, "daily");
}

TEST(SetReminderActionTest, RejectsInvalidTimeContentAndRepeat)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    SetReminderAction action(service);
    const ActionContext context{10, 0, ""};

    EXPECT_NE(action.execute({{"content", "x"}, {"time", "not-a-time"}}, context)
                  .content.find("错误"),
              std::string::npos);
    EXPECT_NE(action.execute({{"content", "x"},
                              {"time", formatLocal(nowSeconds() - 3600)}},
                             context)
                  .content.find("错误"),
              std::string::npos);
    EXPECT_NE(action.execute({{"content", "   "}, {"time", futureIsoTime()}}, context)
                  .content.find("错误"),
              std::string::npos);
    EXPECT_NE(action.execute({{"content", "x"},
                              {"time", futureIsoTime()},
                              {"repeat", "monthly"}},
                             context)
                  .content.find("错误"),
              std::string::npos);
    EXPECT_TRUE(service.list(10).value().empty());
}

TEST(SetReminderActionTest, EnforcesPerUserPendingCap)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    SetReminderAction action(service);

    for (std::size_t index = 0; index < ReminderService::kMaxPendingPerUser; ++index)
    {
        // 同一用户不同触发时间各注册一条
        const ActionResult result = action.execute(
            {{"content", "item"}, {"time", formatLocal(nowSeconds() + 3600 + index)}},
            {10, 0, ""});
        EXPECT_NE(result.content.find("提醒已设置"), std::string::npos);
    }
    const ActionResult rejected = action.execute(
        {{"content", "overflow"}, {"time", futureIsoTime()}}, {10, 0, ""});
    EXPECT_NE(rejected.content.find("上限"), std::string::npos);
    EXPECT_EQ(service.pendingCount(10), ReminderService::kMaxPendingPerUser);

    // 其他用户不受影响
    const ActionResult otherUser = action.execute(
        {{"content", "other"}, {"time", futureIsoTime()}}, {20, 0, ""});
    EXPECT_NE(otherUser.content.find("提醒已设置"), std::string::npos);
}

TEST(ListAndCancelReminderActionTest, RoundTripsReminderLifecycle)
{
    TemporaryDirectory temporaryDirectory;
    ReminderStore store(temporaryDirectory.path() + "/reminders.db");
    ReminderService service(store);
    ListRemindersAction listAction(service);
    CancelReminderAction cancelAction(service);

    EXPECT_NE(listAction.execute({}, {10, 0, ""}).content.find("没有待触发"),
              std::string::npos);

    SetReminderAction setAction(service);
    const std::string iso = futureIsoTime();
    setAction.execute({{"content", "开会"}, {"time", iso}}, {10, 0, ""});
    const auto listed = listAction.execute({}, {10, 0, ""});
    EXPECT_NE(listed.content.find("开会"), std::string::npos);
    EXPECT_NE(listed.content.find("编号 1"), std::string::npos);

    // 其他用户看不到，也不能取消
    EXPECT_NE(listAction.execute({}, {20, 0, ""}).content.find("没有待触发"),
              std::string::npos);
    EXPECT_NE(cancelAction.execute({{"id", 1}}, {20, 0, ""}).content.find("未找到"),
              std::string::npos);
    EXPECT_NE(cancelAction.execute({{"id", 1}}, {10, 0, ""}).content.find("已取消"),
              std::string::npos);
    EXPECT_TRUE(service.list(10).value().empty());
    EXPECT_NE(cancelAction.execute({{"id", 1}}, {10, 0, ""}).content.find("未找到"),
              std::string::npos);
    EXPECT_NE(cancelAction.execute({}, {10, 0, ""}).content.find("错误"),
              std::string::npos);
}
