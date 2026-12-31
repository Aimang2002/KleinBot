#include <gtest/gtest.h>

#include "MessageFixture.h"

#include "Application/EventRouter.h"
#include "Message/InboundHandler.h"
#include "Message/InboundLoop.h"
#include "MessageQueue/InboundMessageQueue.h"
#include "utils/KeyedTaskScheduler.h"

#include <atomic>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// 入站消息从主循环到执行器的异常边界（Issue #22）：任何一步抛异常都只跳过那一步，
// 观察出错不耽误回应，一条出错不耽误同一批后面的，一批没交出去不耽误别的批次

namespace
{
using Texts = std::vector<std::string>;

const std::string kBusy = "系统繁忙，请稍后重试。";

[[noreturn]] void breakDown() { throw std::runtime_error("坏了"); }

InboundMessage groupChatter(std::uint64_t user, const std::string &text)
{
    InboundMessage message = groupAt(text);
    message.user_id = user;
    message.mentioned_ids.clear();
    return message;
}

class QuietCommand final : public Command
{
public:
    bool canHandle(const std::string &message) override { return message == "#命令"; }
    CommandResult execute(const CommandContext &) override { return {TextMessage{"命令结果"}}; }
    std::string help() const override { return {}; }
};

class BrokenEventHandler final : public EventHandler
{
public:
    void handle(const InboundMessage &) override { breakDown(); }
};

// 按顺序记下看过什么；broken 为真时记完就抛
struct HandlerWorld
{
    std::function<void(const InboundMessage &)> observer(const std::string &name)
    {
        return [this, name](const InboundMessage &data) {
            seen.push_back(name + "：" + data.plain_text);
            if (broken)
                breakDown();
        };
    }

    PrivateMessageFixture fixture;
    EventRouter router;
    Texts seen;
    bool broken = false;
    const InboundHandler handler{fixture.message, router,
                                 {observer("入库"), observer("计数"), observer("互动")}, fixture.liveChat};
};
} // namespace

TEST(InboundHandlerTest, ObserversThatThrowDoNotStopTheReply)
{
    for (const bool broken : {false, true})
    {
        SCOPED_TRACE(broken);
        HandlerWorld world;
        world.broken = broken;
        world.handler.handle({7, {groupAt("在吗")}});
        EXPECT_EQ(world.seen, (Texts{"入库：在吗", "互动：在吗"}));
        EXPECT_EQ(world.fixture.sender.texts, Texts{"回复1"});
    }
}

TEST(InboundHandlerTest, UnaddressedGroupMessageIsOnlyObservedEvenWhenThatFails)
{
    for (const bool broken : {false, true})
    {
        SCOPED_TRACE(broken);
        HandlerWorld world;
        world.broken = broken;
        world.handler.handle({7, {groupChatter(7, "随便聊聊")}});
        EXPECT_EQ(world.seen, (Texts{"入库：随便聊聊", "计数：随便聊聊"}));
        EXPECT_TRUE(world.fixture.sender.texts.empty());
        EXPECT_TRUE(world.fixture.captured.empty());
    }
}

TEST(InboundHandlerTest, CommandsAreNotGroupContent)
{
    HandlerWorld world;
    world.fixture.commands.registryCommand(std::make_unique<QuietCommand>());
    world.handler.handle({7, {groupAt("#命令")}});
    EXPECT_EQ(world.seen, Texts{"互动：#命令"});
    EXPECT_EQ(world.fixture.sender.texts, Texts{"命令结果"});
}

// 同一批里坏一条：过长的那条连提示都发不出去，事件处理器也坏了，后面的照常回应
TEST(InboundHandlerTest, OneFailingMessageDoesNotStopTheRestOfTheBurst)
{
    HandlerWorld world;
    BrokenEventHandler brokenHandler;
    world.router.subscribe("request.friend", brokenHandler);
    InboundMessage event;
    event.post_type = "request";
    event.request_type = "friend";
    InboundMessage tooLong = privateText(7, "很长");
    tooLong.payload_size_bytes = world.fixture.liveChat.get()->maxMessageTokens * 3 + 1;

    int deliveries = 0;
    world.fixture.sender.beforeDeliver = [&deliveries] {
        if (++deliveries == 2)
            breakDown();
    };
    world.handler.handle({7, {event, privateText(7, "第一句"), tooLong, privateText(7, "第三句")}});
    EXPECT_EQ(world.fixture.sender.texts, (Texts{"回复1", "回复2"}));
    EXPECT_EQ(deliveries, 3);
}

namespace
{
// 时钟与执行器都换成假的：交出去的任务先攒着，由用例决定什么时候跑、哪一批交不出去
struct LoopWorld : HandlerWorld
{
    TaskSubmitResult submit(std::uint64_t lane, std::function<void()> task)
    {
        if (lane == brokenLane && !queuedBeforeBreaking)
            breakDown();
        if (full)
            return TaskSubmitResult::Full;
        tasks.push_back(std::move(task));
        if (lane == brokenLane)
            breakDown();
        return TaskSubmitResult::Accepted;
    }
    void runTasks()
    {
        for (const std::function<void()> &task : tasks)
            task();
        tasks.clear();
    }
    // 收下已经排队的几条，再等到连发桶放行
    void receiveAndRelease()
    {
        while (loop.runOnce())
        {
        }
        nowMs += InboundCoalescer::kSilenceMs;
        loop.runOnce();
    }

    InboundMessageQueue queue;
    std::vector<std::function<void()>> tasks;
    std::int64_t nowMs = 0;
    bool brokenClock = false;
    std::uint64_t brokenLane = 0;
    bool queuedBeforeBreaking = false; // 先排进去再抛，像起新线程失败那样
    bool full = false;
    InboundLoop loop{queue, fixture.message, handler,
                     [this](std::uint64_t lane, std::function<void()> task) { return submit(lane, std::move(task)); },
                     [this] {
                         if (brokenClock)
                             breakDown();
                         return nowMs;
                     }};
};
} // namespace

TEST(InboundLoopTest, AsksForARestWhenIdleOrWhenAStepFails)
{
    LoopWorld world;
    EXPECT_FALSE(world.loop.runOnce()) << "没有消息";
    world.queue.push(groupAt("在吗"));
    EXPECT_TRUE(world.loop.runOnce()) << "有消息，马上看下一条";

    world.brokenClock = true;
    for (int round = 0; round < 3; ++round)
    {
        world.queue.push(groupAt("坏的时候来的"));
        EXPECT_FALSE(world.loop.runOnce()) << "有消息但出了异常，也要歇一会儿";
    }
    world.brokenClock = false;
    world.queue.push(groupAt("好了之后来的"));
    EXPECT_TRUE(world.loop.runOnce());
    world.runTasks();
    EXPECT_EQ(world.fixture.sender.texts, (Texts{"回复1", "回复2"}));
}

TEST(InboundLoopTest, BurstThatCannotBeSubmittedGetsBusyAndTheNextOneIsStillSubmitted)
{
    LoopWorld world;
    world.brokenLane = 7;
    world.queue.push(privateText(7, "一"));
    world.queue.push(privateText(7, "二"));
    world.queue.push(privateText(8, "别人"));
    world.receiveAndRelease();

    EXPECT_EQ(world.fixture.sender.texts, (Texts{kBusy, kBusy})) << "没交出去的两条各回一句";
    world.runTasks();
    ASSERT_EQ(world.fixture.captured.size(), 1U);
    EXPECT_EQ(world.fixture.sender.texts.back(), "回复1") << "同一圈里放行的另一批照常";
}

TEST(InboundLoopTest, BusyReplyThatThrowsDoesNotEscape)
{
    LoopWorld world;
    world.brokenLane = 7;
    int deliveries = 0;
    world.fixture.sender.beforeDeliver = [&deliveries] {
        if (++deliveries == 1)
            breakDown();
    };
    world.queue.push(privateText(7, "一"));
    world.queue.push(privateText(7, "二"));
    world.queue.push(privateText(8, "别人"));
    EXPECT_NO_THROW(world.receiveAndRelease());
    EXPECT_EQ(world.fixture.sender.texts, Texts{kBusy}) << "第一条没回成，第二条照回";
    EXPECT_EQ(world.tasks.size(), 1U);
}

// 执行器抛异常时那一批可能已经排进去了：回过繁忙就不再处理
TEST(InboundLoopTest, BurstQueuedBeforeTheFailureIsNotBothRefusedAndHandled)
{
    LoopWorld world;
    world.brokenLane = 7;
    world.queuedBeforeBreaking = true;
    world.queue.push(groupAt("在吗"));
    EXPECT_FALSE(world.loop.runOnce());
    world.runTasks();
    EXPECT_EQ(world.fixture.sender.texts, Texts{kBusy});
    EXPECT_TRUE(world.fixture.captured.empty());
}

TEST(InboundLoopTest, FullQueueOnlyAnswersMessagesMeantForHer)
{
    LoopWorld world;
    world.full = true;
    world.queue.push(groupChatter(7, "随便聊聊"));
    world.queue.push(groupAt("在吗"));
    EXPECT_TRUE(world.loop.runOnce());
    EXPECT_TRUE(world.loop.runOnce());
    EXPECT_EQ(world.fixture.sender.texts, Texts{kBusy});
}

TEST(InboundLoopTest, PendingMessagesAreCountedWhenDiscarded)
{
    LoopWorld world;
    world.queue.push(privateText(7, "一"));
    world.queue.push(privateText(8, "二"));
    while (world.loop.runOnce())
    {
    }
    EXPECT_EQ(world.loop.discardPending(), 2U);
    EXPECT_EQ(world.loop.discardPending(), 0U);
    EXPECT_TRUE(world.tasks.empty());
}

// 真的执行器、几条线程同时处理，每处观察都抛：一条不少，没有一个异常走到执行器
TEST(InboundLoopTest, FailuresOnSeveralWorkersAtOnceLoseNothing)
{
    constexpr int kMessages = 200;
    PrivateMessageFixture fixture;
    EventRouter router;
    std::atomic<int> observed{0};
    std::atomic<int> escaped{0};
    const auto countThenThrow = [&observed](const InboundMessage &) {
        ++observed;
        breakDown();
    };
    const InboundHandler handler(fixture.message, router, {countThenThrow, countThenThrow, countThenThrow},
                                 fixture.liveChat);
    MessageExecutionOptions options;
    options.initialWorkerThreads = 4;
    options.maxWorkerThreads = 4;
    options.maxPendingMessages = kMessages;
    InboundMessageQueue queue;
    KeyedTaskScheduler workers(options, [&escaped](std::exception_ptr) { ++escaped; });
    InboundLoop loop(queue, fixture.message, handler, [&workers](std::uint64_t lane, std::function<void()> task) {
        return workers.submit(lane, std::move(task));
    });

    for (int index = 0; index < kMessages; ++index)
        queue.push(groupChatter(static_cast<std::uint64_t>(index % 8 + 1), "随便聊聊"));
    while (loop.runOnce())
    {
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (workers.pendingCount() > 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    workers.shutdown();
    EXPECT_EQ(observed.load(), kMessages * 2) << "入库与计数各看一遍";
    EXPECT_EQ(escaped.load(), 0);
}
