#include "Network/HostResolver.h"
#include "Network/TransportRetry.h"

#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace std::chrono_literals;

namespace
{
using Level = RetryLog::Level;
using Lines = std::vector<std::pair<Level, std::string>>;

RetryLog recordingInto(Lines &lines)
{
    return RetryLog([&lines](Level level, const std::string &text) { lines.emplace_back(level, text); });
}

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// 一直查不完的域名解析，直到 finish()。查询线程可能活得比测试久，状态用 shared_ptr 共享
struct StuckLookUp
{
    std::atomic<int> started{0};
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();

    void finish() { release.set_value(); }

    static HostResolver::LookUp of(const std::shared_ptr<StuckLookUp> &state)
    {
        return [state](const std::string &, const std::string &) {
            ++state->started;
            state->released.wait();
            return HostResolver::systemLookUp("127.0.0.1", "1");
        };
    }
};

// 解析失败时的错误码；没失败返回空的错误码
boost::system::error_code resolveError(HostResolver &resolver, std::chrono::milliseconds timeout,
                                       const std::atomic<bool> &running)
{
    try
    {
        resolver.resolve("example.invalid", "1", timeout, running);
        return {};
    }
    catch (const boost::system::system_error &error)
    {
        return error.code();
    }
}
}

TEST(RetryLogTest, WritesTheSameReasonOncePerInterval)
{
    Lines lines;
    RetryLog log = recordingInto(lines);
    const RetryLog::Clock::time_point start{};

    for (int second = 0; second < 600; second += 5)
        log.failed("端口被占用", start + std::chrono::seconds(second));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_EQ(lines[0].first, Level::Failure);
    EXPECT_TRUE(contains(lines[0].second, "端口被占用")) << lines[0].second;

    log.failed("端口被占用", start + RetryLog::kRepeatInterval);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_TRUE(contains(lines[1].second, "已持续 10 分钟，连续失败 121 次")) << lines[1].second;
}

TEST(RetryLogTest, WritesEachNewReasonOnceEvenWhenTheyAlternate)
{
    Lines lines;
    RetryLog log = recordingInto(lines);
    const RetryLog::Clock::time_point start{};
    for (int second = 0; second < 60; ++second)
        log.failed(second % 2 == 0 ? "连接被拒" : "超时", start + std::chrono::seconds(second));
    EXPECT_EQ(lines.size(), 2u);
}

TEST(RetryLogTest, FirstSuccessIsPlainAndRecoveryTellsTheOutage)
{
    Lines lines;
    RetryLog log = recordingInto(lines);
    const RetryLog::Clock::time_point start{};
    log.succeeded("连接成功", start);
    log.failed("断开", start + 1h);
    log.failed("连不上", start + 1h + 5s);
    log.succeeded("连接成功", start + 1h + 3min);

    ASSERT_EQ(lines.size(), 4u);
    EXPECT_EQ(lines[0], std::make_pair(Level::Info, std::string("连接成功")));
    EXPECT_EQ(lines[3].first, Level::Recovered);
    EXPECT_TRUE(contains(lines[3].second, "已恢复（中断 3 分钟，失败 2 次）")) << lines[3].second;
}

TEST(RetryLogTest, FlappingStaysQuietButALaterOutageIsReported)
{
    Lines lines;
    RetryLog log = recordingInto(lines);
    RetryLog::Clock::time_point now{};
    // 连上就断，反复一分多钟：只有第一轮的“断开”和“恢复”
    for (int round = 0; round < 20; ++round, now += 5s)
    {
        log.failed("对方关闭了连接", now);
        log.succeeded("连接成功", now + 1s);
    }
    EXPECT_EQ(lines.size(), 2u);

    // 稳定了一阵再断，是新的一次故障，不能因为原因相同就不说
    log.failed("对方关闭了连接", now + RetryLog::kStableAfter);
    EXPECT_EQ(lines.size(), 3u);
}

TEST(WaitBeforeRetryTest, StopSignalEndsTheWait)
{
    std::atomic<bool> running{true};
    auto waiting = std::async(std::launch::async, [&] { waitBeforeRetry(running, 1h); });
    EXPECT_EQ(waiting.wait_for(50ms), std::future_status::timeout);
    running.store(false);
    EXPECT_EQ(waiting.wait_for(2s), std::future_status::ready);
}

TEST(WaitBeforeRetryTest, WaitsForTheWholeDuration)
{
    const std::atomic<bool> running{true};
    const auto started = std::chrono::steady_clock::now();
    waitBeforeRetry(running, 150ms);
    EXPECT_GE(std::chrono::steady_clock::now() - started, 150ms);
}

TEST(HostResolverTest, ResolvesAndReportsLookUpErrors)
{
    const std::atomic<bool> running{true};
    HostResolver working;
    EXPECT_EQ(working.resolve("127.0.0.1", "80", 10s, running).begin()->endpoint().port(), 80);

    HostResolver failing([](const std::string &, const std::string &) -> HostResolver::Addresses {
        throw boost::system::system_error(boost::asio::error::host_not_found);
    });
    EXPECT_EQ(resolveError(failing, 10s, running), boost::asio::error::host_not_found);
}

TEST(HostResolverTest, TimesOutAndKeepsWaitingForTheSameLookUp)
{
    const auto state = std::make_shared<StuckLookUp>();
    HostResolver resolver(StuckLookUp::of(state));
    const std::atomic<bool> running{true};

    EXPECT_EQ(resolveError(resolver, 50ms, running), boost::asio::error::timed_out);
    EXPECT_EQ(resolveError(resolver, 50ms, running), boost::asio::error::timed_out);
    state->finish();
    EXPECT_FALSE(resolveError(resolver, 10s, running));
    EXPECT_EQ(state->started, 1); // 卡住期间没有越开越多的线程
}

TEST(HostResolverTest, StopSignalEndsTheWaitAndTheResolverCanBeDestroyed)
{
    const auto state = std::make_shared<StuckLookUp>();
    std::atomic<bool> running{true};
    auto stopped = std::async(std::launch::async, [&] {
        HostResolver resolver(StuckLookUp::of(state));
        return resolveError(resolver, 1h, running);
    });
    while (state->started == 0)
        std::this_thread::yield();
    running.store(false);
    const bool quick = stopped.wait_for(2s) == std::future_status::ready;
    state->finish(); // 没通过时也放行，测试才结束得了
    ASSERT_TRUE(quick);
    EXPECT_EQ(stopped.get(), boost::asio::error::operation_aborted);
}
