#ifndef RECEIPT_HEALTH_SINK_H
#define RECEIPT_HEALTH_SINK_H

#include "../Port/DeliveryReceipt.h"
#include "../Port/HealthReporter.h"

#include <string>

// 出站回执的健康上报（边缘）：挂进回执扇出，把“发出去的消息到底有没有送到”变成
// 一条可报警的健康信号。它只做翻译，不判断阈值（阈值在组合根注册的档案里）。
//
// 映射（协议端答复的语义见 Port/DeliveryReceipt.h）：
//   sent     → ok
//   failed   → Transient 失败（重发可能就好了；失败详情与 retcode 原样带上）
//   unknown  → 不上报（超时、断连——是否送达无法判断，不当作故障）
//
// subject：回执里没有投递目标，取不到类别时统一用一个 subject（组合根注入）；
// 以后回执带上目标类别时，再由调用方按类别给出。线程安全、不阻塞（传输线程调用）。
class ReceiptHealthSink final : public DeliveryReceiptSink
{
public:
    // 健康档案的 id（组合根注册档案与这里上报必须用同一个）
    static constexpr const char *kSourceId = "outbound";

    // sourceId 是健康档案的 id，默认就是本边缘的常量；subject 是对象名
    explicit ReceiptHealthSink(HealthReporter &reporter, std::string sourceId = kSourceId,
                               std::string subject = "消息发送");

    void onReceipt(DeliveryReceipt receipt) override;

private:
    HealthReporter &reporter;
    const std::string sourceId;
    const std::string subject;
};

#endif // RECEIPT_HEALTH_SINK_H
