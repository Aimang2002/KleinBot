#include <gtest/gtest.h>

#include "MessageSender/ReceiptHealthSink.h"
#include "Port/DeliveryReceipt.h"
#include "Port/HealthReporter.h"

#include <string>
#include <utility>
#include <vector>

namespace
{
class RecordingReporter final : public HealthReporter
{
public:
    void report(HealthSignal signal) override { signals.push_back(std::move(signal)); }

    std::vector<HealthSignal> signals;
};

DeliveryReceipt receipt(const std::string &status, std::int64_t retcode = 0,
                        const std::string &detail = {})
{
    DeliveryReceipt value;
    value.correlation_id = "outreach-1";
    value.status = status;
    value.retcode = retcode;
    value.detail = detail;
    value.message_id_raw = status == "sent" ? "123" : "";
    return value;
}
} // namespace

TEST(ReceiptHealthSinkTest, SentIsHealthy)
{
    RecordingReporter reporter;
    ReceiptHealthSink sink(reporter);
    sink.onReceipt(receipt("sent"));

    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].sourceId, ReceiptHealthSink::kSourceId);
    EXPECT_EQ(reporter.signals[0].subject, "消息发送");
    EXPECT_TRUE(reporter.signals[0].ok);
}

TEST(ReceiptHealthSinkTest, FailedIsTransientWithRetcodeAndDetail)
{
    RecordingReporter reporter;
    ReceiptHealthSink sink(reporter);
    sink.onReceipt(receipt("failed", 1200, "被协议端拒绝"));

    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_FALSE(reporter.signals[0].ok);
    EXPECT_EQ(reporter.signals[0].severity, HealthSeverity::Transient);
    EXPECT_EQ(reporter.signals[0].code, 1200);
    EXPECT_EQ(reporter.signals[0].detail, "被协议端拒绝");
}

// unknown：拿不到回执不等于失败，不上报（上报会误报）
TEST(ReceiptHealthSinkTest, UnknownIsNotReported)
{
    RecordingReporter reporter;
    ReceiptHealthSink sink(reporter);
    sink.onReceipt(receipt("unknown"));
    EXPECT_TRUE(reporter.signals.empty());
}

TEST(ReceiptHealthSinkTest, SubjectAndSourceAreConfigurable)
{
    RecordingReporter reporter;
    ReceiptHealthSink sink(reporter, "outbound", "私聊");
    sink.onReceipt(receipt("sent"));

    ASSERT_EQ(reporter.signals.size(), 1U);
    EXPECT_EQ(reporter.signals[0].sourceId, "outbound");
    EXPECT_EQ(reporter.signals[0].subject, "私聊");
}
