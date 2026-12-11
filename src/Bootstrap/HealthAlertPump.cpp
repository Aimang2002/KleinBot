#include "HealthAlertPump.h"

#include <utility>

namespace health_alert_pump
{
void pumpHealthAlerts(HealthAggregator &health, OutreachOutbox &outbox, bool enabled,
                      std::int64_t now)
{
    // 关着：不 collect（不推进报警/恢复状态），只让样本继续累积
    if (!enabled)
        return;

    for (const HealthEvent &event : health.collect(now))
    {
        OutreachNotice notice;
        notice.sourceId = kOutreachSourceId;
        notice.topic = "health:" + event.sourceId + ":" + event.subject;
        notice.text = HealthAggregator::format(event);
        outbox.post(std::move(notice));
    }
}
}
