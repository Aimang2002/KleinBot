// 到期提醒交给执行器渲染并送出（Reminder/ReminderCourier）。模型用一道由测试开关的门代替
#include <gtest/gtest.h>

#include "Persistence/ReminderStore.h"
#include "Port/MessageSenderPort.h"
#include "Reminder/ReminderCourier.h"
#include "Reminder/ReminderService.h"
#include "utils/KeyedTaskScheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <variant>
#include <vector>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-courier-tests-XXXXXX";
        if (mkdtemp(pattern.data()) != nullptr)
            directory = pattern;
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

bool waitUntil(const std::function<bool()> &condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!condition() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return condition();
}

class RecordingSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery delivery) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        deliveries.push_back(std::move(delivery));
    }
    std::vector<std::string> texts() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        std::vector<std::string> result;
        for (const OutboundDelivery &delivery : deliveries)
            result.push_back(std::get<TextMessage>(delivery.message).content);
        return result;
    }
    OutboundDelivery last() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return deliveries.back();
    }

private:
    mutable std::mutex mutex;
    std::vector<OutboundDelivery> deliveries;
};

// 关着时，走到这里的线程都等着
class Gate
{
public:
    void open()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            opened = true;
        }
        changed.notify_all();
    }
    void pass()
    {
        std::unique_lock<std::mutex> lock(mutex);
        ++arrivals;
        changed.wait(lock, [this] { return opened; });
    }
    int arrived() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return arrivals;
    }

private:
    mutable std::mutex mutex;
    std::condition_variable changed;
    bool opened = false;
    int arrivals = 0;
};

MessageExecutionOptions executorOf(std::size_t threads, std::size_t capacity)
{
    MessageExecutionOptions options;
    options.initialWorkerThreads = threads;
    options.maxWorkerThreads = threads;
    options.maxPendingMessages = capacity;
    return options;
}

// 渲染结果就是提示词里那句委托，方便按内容核对
std::string contentIn(const std::string &prompt)
{
    const std::string before = "委托：";
    const std::size_t begin = prompt.find(before) + before.size();
    return prompt.substr(begin, prompt.find("。请把") - begin);
}

struct CourierFixture
{
    explicit CourierFixture(std::size_t threads = 2, std::size_t capacity = 8)
        : workers(executorOf(threads, capacity)) {}

    TemporaryDirectory directory;
    ReminderStore store{directory.path() + "/reminders.db"};
    ReminderService reminders{store};
    RecordingSender sender;
    std::atomic<bool> running{true};
    Gate gate;
    std::function<std::string(const std::string &)> answer = contentIn;
    const std::int64_t now = nowSeconds();
    // 声明在被任务引用的对象之后，先析构
    KeyedTaskScheduler workers;
    ReminderCourier courier{reminders, workers, sender,
                            [this](std::uint64_t, const std::string &prompt)
                            {
                                gate.pass();
                                return answer(prompt);
                            },
                            running};

    ~CourierFixture()
    {
        gate.open();
        workers.shutdown();
    }
    bool drained() { return waitUntil([this] { return workers.pendingCount() == 0; }); }
};
}

// 模型一直不答：派发立即返回，提醒算在途，下一轮不会再取出来；答了之后只送一次
TEST(ReminderCourierTest, DispatchDoesNotWaitForTheModelAndNeverSendsTwice)
{
    CourierFixture fixture;
    fixture.reminders.add(10, "喝水", fixture.now, "none");

    fixture.courier.dispatchDue(fixture.now);
    ASSERT_TRUE(waitUntil([&] { return fixture.gate.arrived() == 1; }));
    EXPECT_TRUE(fixture.sender.texts().empty());
    fixture.courier.dispatchDue(fixture.now + 3);
    EXPECT_EQ(fixture.store.loadSending().value().size(), 1U);

    fixture.gate.open();
    ASSERT_TRUE(fixture.drained());
    EXPECT_EQ(fixture.sender.texts(), (std::vector<std::string>{"喝水"}));

    const OutboundDelivery delivery = fixture.sender.last();
    EXPECT_EQ(std::get<DirectMessageTarget>(delivery.target).user_id, "10");
    EXPECT_EQ(fixture.store.loadSending().value().size(), 1U) << "交出去不算完，等回执";
    DeliveryReceipt receipt;
    receipt.correlation_id = delivery.correlation_id;
    receipt.status = "sent";
    fixture.reminders.onReceipt(receipt);
    EXPECT_TRUE(fixture.store.loadSending().value().empty());
}

TEST(ReminderCourierTest, SamePersonInOrderDifferentPeopleAtTheSameTime)
{
    CourierFixture fixture(3);
    fixture.reminders.add(10, "第二", fixture.now - 1, "none");
    fixture.reminders.add(10, "第一", fixture.now - 2, "none");
    fixture.reminders.add(10, "第三", fixture.now, "none");
    fixture.reminders.add(20, "别人的", fixture.now, "none");

    fixture.courier.dispatchDue(fixture.now);
    ASSERT_TRUE(waitUntil([&] { return fixture.gate.arrived() == 2; })) << "两个人各一条在写";
    fixture.gate.open();
    ASSERT_TRUE(fixture.drained());

    std::vector<std::string> texts = fixture.sender.texts();
    ASSERT_EQ(texts.size(), 4U);
    texts.erase(std::remove(texts.begin(), texts.end(), "别人的"), texts.end());
    EXPECT_EQ(texts, (std::vector<std::string>{"第一", "第二", "第三"}));
}

// 执行器满了：取不下的留在队列里，不算送过一次；空出来以后按先后接着送，一条不丢
TEST(ReminderCourierTest, WhatDoesNotFitStaysInTheQueueUntouched)
{
    CourierFixture fixture(1, 2);
    for (int index = 1; index <= 5; ++index)
        fixture.reminders.add(10, std::to_string(index), fixture.now, "none");

    // 满着的时候反复来取，次数多过一条提醒的重试上限
    for (int round = 0; round < 10; ++round)
        fixture.courier.dispatchDue(fixture.now + round);
    const auto waiting = fixture.store.loadPending().value();
    ASSERT_EQ(waiting.size(), 3U);
    for (const ReminderRecord &record : waiting)
        EXPECT_EQ(record.attempts, 0);

    fixture.gate.open();
    ASSERT_TRUE(waitUntil([&]
        {
            fixture.courier.dispatchDue(fixture.now + 10);
            return fixture.sender.texts().size() == 5;
        }));
    EXPECT_EQ(fixture.sender.texts(), (std::vector<std::string>{"1", "2", "3", "4", "5"}));
}

TEST(ReminderCourierTest, SendsTheOriginalTextWhenTheModelGivesNothing)
{
    CourierFixture fixture;
    fixture.answer = [](const std::string &) { return std::string(); };
    fixture.gate.open();
    fixture.reminders.add(10, "喝水", fixture.now, "none");
    fixture.courier.dispatchDue(fixture.now);
    ASSERT_TRUE(fixture.drained());
    EXPECT_EQ(fixture.sender.texts(),
              (std::vector<std::string>{"提醒（原定 " + formatLocal(fixture.now) + "）：喝水"}));
}

TEST(ReminderCourierTest, AnExceptionPutsTheReminderBackForRetry)
{
    CourierFixture fixture;
    fixture.answer = [](const std::string &) -> std::string { throw std::runtime_error("渲染出错"); };
    fixture.gate.open();
    fixture.reminders.add(10, "喝水", fixture.now, "none");
    fixture.courier.dispatchDue(fixture.now);
    ASSERT_TRUE(fixture.drained());
    EXPECT_TRUE(fixture.sender.texts().empty());

    fixture.answer = contentIn;
    fixture.courier.dispatchDue(nowSeconds() + ReminderService::kRetryDelaySeconds);
    ASSERT_TRUE(fixture.drained());
    EXPECT_EQ(fixture.sender.texts(), (std::vector<std::string>{"喝水"}));
}

// 退出：正在写的那条请求被取消（返回空），排队的没轮到。两条都不发，下次启动各补发一次
TEST(ReminderCourierTest, StoppingSendsNothingAndTheNextStartResendsAll)
{
    CourierFixture fixture(1);
    fixture.answer = [](const std::string &) { return std::string(); };
    fixture.reminders.add(10, "正在写", fixture.now, "none");
    fixture.reminders.add(10, "在排队", fixture.now, "none");
    fixture.courier.dispatchDue(fixture.now);
    ASSERT_TRUE(waitUntil([&] { return fixture.gate.arrived() == 1; }));

    fixture.running = false;
    fixture.gate.open();
    fixture.workers.shutdown();
    // 收尾期间定时线程还可能再来一轮
    fixture.reminders.add(10, "刚到期", fixture.now, "none");
    fixture.courier.dispatchDue(fixture.now);
    EXPECT_TRUE(fixture.sender.texts().empty());

    ReminderStore reopened(fixture.directory.path() + "/reminders.db");
    ReminderService restarted(reopened);
    std::vector<std::string> contents;
    for (const DueEvent &due : restarted.popDue(nowSeconds()))
        contents.push_back(due.content);
    EXPECT_EQ(contents, (std::vector<std::string>{"正在写", "在排队", "刚到期"}));
}
