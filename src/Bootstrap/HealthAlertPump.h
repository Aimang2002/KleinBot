#ifndef HEALTH_ALERT_PUMP_H
#define HEALTH_ALERT_PUMP_H

#include "../Health/HealthAggregator.h"
#include "../Outreach/OutreachOutbox.h"

#include <cstdint>
#include <string>

// 自检结果 → 主动消息出口（边缘，组合根周期调用）。汇总器与出口互不认识，由这里接起来。
//
// 关闭（alerts.enabled 为假）时**不调用 collect**：汇总器只累积样本，不推进报警/恢复
// 状态与冷却；重新打开后照常按窗口判定（该报的补报）。这样关掉提醒既不会静默丢掉
// 真正的问题，也不会在关着的时候把冷却白白走完。
//
// 打开时按事件产出消息：sourceId 固定为本模块的 kOutreachSourceId，topic 用
// "health:<source>:<subject>"（同一对象同类事件共用一个去重键），文字用
// HealthAggregator::format。
namespace health_alert_pump
{
// 出口来源 id（组合根注册来源、这里投递，必须用同一个）
inline constexpr const char *kOutreachSourceId = "health";

void pumpHealthAlerts(HealthAggregator &health, OutreachOutbox &outbox, bool enabled,
                      std::int64_t now);
}

#endif // HEALTH_ALERT_PUMP_H
