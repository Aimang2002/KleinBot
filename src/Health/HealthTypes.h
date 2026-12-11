#ifndef HEALTH_TYPES_H
#define HEALTH_TYPES_H

#include "../Port/HealthReporter.h"

#include <cstdint>
#include <string>

// 健康汇总器的公共数据类型。核心只按数值判断，不解释状态码的含义：
// 失败属于“需要人处理”还是“可能自己恢复”，由上报方在信号里分类。
// HealthSeverity 与 HealthSignal 住在 Port/HealthReporter.h：边缘只依赖端口。

// 一个上报来源的敏感度档案，启动期注册，之后只读。
// 阈值全部由注册者给出：核心不写死任何具体来源的数值，只按这些数值做通用判断。
struct HealthProfile
{
    std::string id;          // 来源 id，只在边缘注册处出现具体值
    std::string displayName; // 中文显示名，用于消息

    // NeedsAttention 档：窗口内至少 attentionMinFailures 次失败，
    // 且失败数 /（失败数 + 成功数）≥ attentionMinRatio。
    std::int64_t attentionWindowSeconds = 900; // 15 分钟
    int attentionMinFailures = 3;
    double attentionMinRatio = 0.5;

    // Transient 档：窗口内至少 transientMinFailures 次失败、
    // 失败数 /（失败数 + 成功数）≥ transientMinRatio，
    // 且从窗口内第一次失败起已持续 ≥ transientMinDurationSeconds。
    // 约定 transientWindowSeconds ≥ transientMinDurationSeconds，
    // 否则第一次失败会先滚出窗口，这档永远不成立。
    std::int64_t transientWindowSeconds = 900; // 15 分钟
    int transientMinFailures = 8;
    double transientMinRatio = 0.8;
    std::int64_t transientMinDurationSeconds = 300; // 5 分钟

    // 恢复：报过警之后，连续 recoverySuccesses 次成功、并且距该对象最近一次失败
    // 已过 recoveryQuietSeconds，才算恢复。安静期是为了不把“刚缓了一下又坏”
    // 当成恢复（间歇故障会在报警与恢复之间来回刷屏）。
    int recoverySuccesses = 3;
    std::int64_t recoveryQuietSeconds = 600; // 10 分钟

    // 中断短于这个时长时，恢复只清状态、不单独发消息。
    std::int64_t minOutageToReportSeconds = 300; // 5 分钟

    // 同一对象同一类警的冷却：第一次 alertCooldownSeconds，之后每报一次翻倍
    //（2×、4×……），封顶 maxAlertCooldownSeconds。持续故障的提醒因此越来越稀疏，
    // 而不是每小时刷一条。只有“报出了恢复消息”之后，翻倍计数才归零。
    std::int64_t alertCooldownSeconds = 3600;     // 1 小时
    std::int64_t maxAlertCooldownSeconds = 28800; // 8 小时
};

enum class HealthEventKind
{
    Alert,
    Recovery
};

// collect(now) 产出的报警/恢复事件。汇总器不直接依赖主动消息出口：
// 组合根把事件经 HealthAggregator::format 变成文字后投进 OutreachOutbox。
// 事件是自包含的值类型，携带消息模板需要的全部信息。
struct HealthEvent
{
    HealthEventKind kind = HealthEventKind::Alert;
    std::string sourceId;
    std::string subject;
    std::string displayName;
    // 报警时的失败类型；恢复时是刚恢复的那一类。
    HealthSeverity severity = HealthSeverity::NeedsAttention;
    int code = 0;       // 最近一次失败的状态码
    std::string detail; // 最近一次失败的原因（已截断、已抹密钥）
    int windowFailures = 0;  // 窗口内该类失败次数
    int windowAttempts = 0;  // 窗口内该类失败 + 成功次数（比例的分母）
    std::int64_t firstFailureAt = 0; // 窗口内第一次该类失败的时刻
    std::int64_t collectedAt = 0;    // collect 的时刻，用于把绝对时间写成“多久之前”
    std::int64_t outageSeconds = 0;  // 恢复事件：从报警起始到恢复的中断时长
};

#endif // HEALTH_TYPES_H
