#ifndef HEALTH_AGGREGATOR_H
#define HEALTH_AGGREGATOR_H

#include "HealthProfileRegistry.h"
#include "HealthTypes.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

// 健康汇总器：各处上报“某个对象这次成功/失败”，汇总器按该对象所属来源注册的
// 敏感度档案判断何时报警、何时报恢复。它只产出事件，不直接依赖主动消息出口；
// 组合根（main.cpp）在轮询线程里 collect 后把事件转成出口消息，耦合最低。
//
// 线程模型：
//   - report() 可从任意线程调用，加锁、不阻塞、摊还 O(1)（每次只追加一个样本，
//     并按窗口裁掉过期样本；对象数有上限）；
//   - collect(now) 由轮询线程调用，返回本轮新产生的报警/恢复事件；
//   - trackedSubjectCount() 只读。
//
// 状态按 (sourceId, subject) 维护滑动窗口计数，只保留窗口内必要样本；
// 每个对象的样本数上限 kMaxSamplesPerSubject（超出丢最旧）。跟踪对象总数上限
// kMaxTrackedSubjects，超出时优先淘汰“未在报警中”的对象（最久未更新者），
// 正在报警的对象不动；全都在报警中才按最久未更新淘汰并记 WARNING。
//
// 恢复语义（按类独立）：某一类报过警之后，连续 recoverySuccesses 次成功——另一类
// 失败不打断这个计数——并且距**这一类**最近一次失败已过 recoveryQuietSeconds，才算
// 恢复。两类都在报警时各自独立判定、各自产出带类别的恢复事件。恢复时清空这一类的
// 失败样本与首次失败标记，之后再坏必须重新满足阈值才会报警；但**不重置这一类的
// 报警冷却**，否则间歇故障会“报警→恢复→再报警”刷屏。中断短于档案的
// minOutageToReportSeconds 时只清状态、不产出恢复事件。
//
// 报警冷却：同一对象同一类警第一次 alertCooldownSeconds，之后每报一次翻倍
//（2×、4×……），封顶 maxAlertCooldownSeconds；只有报出了这一类的恢复消息才把
// 翻倍计数归零。
//
// 本条地基有意不做的：报警历史持久化、跨进程状态、主动消息路由。事件是自包含值类型，
// 以后要落库或换消息模板都不必改 report/collect 的契约。
class HealthAggregator final : public HealthReporter
{
public:
    using Clock = std::function<std::int64_t()>; // 秒；空 = 系统时钟

    static constexpr std::size_t kMaxTrackedSubjects = 64;
    // 每个对象保留的样本数上限：窗口再长，也只留最近的这么多个样本，
    // collect 的遍历量因此有界（窗口裁切之外的第二道护栏）
    static constexpr std::size_t kMaxSamplesPerSubject = 256;
    static constexpr std::size_t kMaxDetailChars = 200;
    // detail 扫描上限：超出部分不可能出现在前 kMaxDetailChars 个字里，
    // 先截住它让 report 的工作量与输入长度无关。
    static constexpr std::size_t kMaxDetailScanBytes = 4096;

    explicit HealthAggregator(const HealthProfileRegistry &profiles, Clock clock = {});

    HealthAggregator(const HealthAggregator &) = delete;
    HealthAggregator &operator=(const HealthAggregator &) = delete;

    // 上报一次结果（HealthReporter 端口）。未注册来源丢弃，并且同一来源只告警一次。
    void report(HealthSignal signal) override;

    // 产出本轮新产生的报警/恢复事件；now 由调用方给出（秒）。
    std::vector<HealthEvent> collect(std::int64_t now);

    // 当前跟踪的 (来源, 对象) 数量，用于资源上限检查。
    std::size_t trackedSubjectCount() const;

    // 某个对象当前是否还在跟踪（淘汰策略与测试用）。
    bool hasSubject(const std::string &sourceId, const std::string &subject) const;

    // 截断到 kMaxDetailChars 个字（按 UTF-8 码点，不切坏多字节字符），
    // 并把疑似密钥替换成 [已隐藏]：sk- 开头的串、Bearer 后的令牌、
    // 以及 ≥32 位的字母数字串。
    static std::string sanitizeDetail(std::string detail);

    // 把事件写成简体中文消息（【自检】前缀）。汇总器不认识出口，
    // 组合根拿这个字符串去 outreach.post 即可。
    static std::string format(const HealthEvent &event);

private:
    enum class SampleKind
    {
        Success,
        AttentionFailure,
        TransientFailure
    };

    struct Sample
    {
        std::int64_t at = 0;
        SampleKind kind = SampleKind::Success;
    };

    struct WindowStats
    {
        int failures = 0;
        int successes = 0;
        int attempts() const { return failures + successes; }
    };

    // 一类失败（需要处理 / 暂时故障）的独立状态。恢复、安静期、翻倍冷却与“本轮故障的
    // 首次失败”都按类各算：Attention 报警修好后偶发 429/5xx 不该把它的恢复无限推迟，
    // 反过来也一样。
    struct ClassState
    {
        // 该类的连续成功数（成功同时计入两类；另一类失败不打断这一类的计数）
        int consecutiveSuccesses = 0;
        std::int64_t lastFailureAt = -1;  // 该类最近一次失败，-1 = 从未失败
        // 该类本轮故障的首次失败时刻。持续故障期间一直保持这次故障真正的开始时刻，
        // **跨窗口累计**；只有这一类的最后一次失败也滚出窗口（窗口内已经没有任何本类
        // 失败）、或这一类的恢复报出之后才清空。持续时长与消息里的“首次失败”都用它，
        // 不从样本队列推算——样本上限挤出早期样本后，时长判定依然成立。
        // 报警与恢复对它 <0 的情况兜底成“现在”，绝不用 -1 做减法。
        std::int64_t firstFailureAt = -1;
        bool alertActive = false;
        std::int64_t incidentStartedAt = 0; // 本轮报警的起始
        std::int64_t lastAlertAt = -1;      // -1 = 从未报过这一类
        // 该类报警已报出几次：冷却按 2 的这么多次方翻倍；
        // 只有报出了这一类的恢复消息才归零。
        int alertStreak = 0;
        // 最近一次的状态码与原因（与报警消息里的“失败类型”成对）
        int lastCode = 0;
        std::string lastDetail;
        std::string lastHint;
        // 报警时留下的快照，用于恢复消息里交代当时的规模
        int alarmFailures = 0;
        int alarmAttempts = 0;
        std::int64_t alarmFirstFailureAt = 0;
    };

    struct SubjectState
    {
        std::deque<Sample> samples; // 时间升序，只保留窗口内样本且不超过 kMaxSamplesPerSubject
        ClassState attention;       // NeedsAttention 类
        ClassState transient;       // Transient 类
        std::int64_t lastUpdatedAt = 0;

        bool alerting() const { return attention.alertActive || transient.alertActive; }
    };

    using SubjectKey = std::pair<std::string, std::string>;

    SubjectState &subjectLocked(const std::string &sourceId, const std::string &subject,
                                std::int64_t now);

    // collect 的各步，按调用顺序。带 Locked 的调用前必须持有 mutex_
    // 闲置到期、且这一轮没有哪一类能恢复
    static bool shouldStopTracking(const SubjectState &state, const HealthProfile &profile,
                                   std::int64_t now);
    static HealthEvent retiredEvent(const SubjectKey &key, const SubjectState &state,
                                    const HealthProfile &profile, std::int64_t now);
    // 判一类：能恢复就恢复，否则看要不要报警；没有要告诉收件人的返回空
    std::optional<HealthEvent> judgeClassLocked(const SubjectKey &key, SubjectState &state,
                                                const HealthProfile &profile, HealthSeverity severity,
                                                std::int64_t now) const;
    static bool hasRecovered(const ClassState &cs, const HealthProfile &profile, std::int64_t now);
    // 清掉这一类的故障状态；中断太短时返回空
    std::optional<HealthEvent> recoverLocked(const SubjectKey &key, SubjectState &state,
                                             const HealthProfile &profile, HealthSeverity severity,
                                             std::int64_t now) const;
    // 达到阈值且过了冷却才报警，并记下这次报警
    std::optional<HealthEvent> alertIfDueLocked(const SubjectKey &key, SubjectState &state,
                                                const HealthProfile &profile, HealthSeverity severity,
                                                std::int64_t now) const;
    // 报警与恢复事件共有的部分：加上这一类最近一次失败的说明
    static HealthEvent failureEvent(HealthEventKind kind, const SubjectKey &key, const ClassState &cs,
                                    const HealthProfile &profile, HealthSeverity severity,
                                    std::int64_t now);
    static ClassState &classOf(SubjectState &state, HealthSeverity severity);
    static SampleKind failureKindOf(HealthSeverity severity);

    void pushSampleLocked(SubjectState &state, const Sample &sample) const;
    // 裁掉两类都用不到的旧样本，清掉各类已经滚出窗口的首次失败标记
    void pruneToWindowsLocked(SubjectState &state, const HealthProfile &profile, std::int64_t now) const;
    void pruneLocked(SubjectState &state, std::int64_t now, std::int64_t windowSeconds) const;
    // 清掉某一类“已经滚出窗口”的首次失败标记
    void pruneClassLocked(ClassState &state, std::int64_t now, std::int64_t windowSeconds) const;
    // 丢掉某一类的失败样本（恢复时用：成功与另一类失败保留）
    void dropFailureSamplesLocked(SubjectState &state, SampleKind failureKind) const;
    WindowStats windowStatsLocked(const SubjectState &state, std::int64_t now,
                                  std::int64_t windowSeconds, SampleKind failureKind) const;

    const HealthProfileRegistry &profiles_;
    const Clock clock_;

    mutable std::mutex mutex_;
    std::map<SubjectKey, SubjectState> subjects_;
    std::set<std::string> warnedUnknownSources_;
};

#endif // HEALTH_AGGREGATOR_H
