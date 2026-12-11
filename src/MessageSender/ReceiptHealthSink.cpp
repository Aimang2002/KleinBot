#include "ReceiptHealthSink.h"

#include <utility>

ReceiptHealthSink::ReceiptHealthSink(HealthReporter &reporter, std::string sourceId,
                                       std::string subject)
    : reporter(reporter), sourceId(std::move(sourceId)), subject(std::move(subject))
{
}

void ReceiptHealthSink::onReceipt(DeliveryReceipt receipt)
{
    HealthSignal signal;
    signal.sourceId = this->sourceId;
    signal.subject = this->subject;

    if (receipt.status == "sent")
    {
        signal.ok = true;
    }
    else if (receipt.status == "failed")
    {
        signal.ok = false;
        signal.severity = HealthSeverity::Transient;
        signal.code = static_cast<int>(receipt.retcode);
        signal.detail = receipt.detail;
    }
    else
    {
        // unknown：拿不到回执不等于失败，不当作故障上报
        return;
    }
    this->reporter.report(std::move(signal));
}
