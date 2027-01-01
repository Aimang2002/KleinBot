#include "HealthAggregator.h"

#include "../Log/Log.h"
#include "../utils/TextSplit.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
bool isAsciiAlphaNum(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool isTokenChar(char c)
{
    return isAsciiAlphaNum(c) || c == '-' || c == '_';
}

char toLowerAscii(char c)
{
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

bool equalsIgnoreCase(std::string_view value, std::string_view expected)
{
    if (value.size() != expected.size())
        return false;
    for (std::size_t i = 0; i < value.size(); ++i)
    {
        if (toLowerAscii(value[i]) != toLowerAscii(expected[i]))
            return false;
    }
    return true;
}

bool startsWithIgnoreCase(std::string_view value, std::string_view prefix)
{
    return value.size() >= prefix.size() && equalsIgnoreCase(value.substr(0, prefix.size()), prefix);
}

std::size_t alnumCount(const std::string &token)
{
    std::size_t count = 0;
    for (char c : token)
        if (isAsciiAlphaNum(c))
            ++count;
    return count;
}

std::string humanDuration(std::int64_t seconds)
{
    if (seconds < 0)
        seconds = 0;
    if (seconds < 60)
        return std::to_string(seconds) + " 秒";
    if (seconds < 3600)
        return std::to_string(seconds / 60) + " 分钟";
    if (seconds < 86400)
        return std::to_string(seconds / 3600) + " 小时";
    return std::to_string(seconds / 86400) + " 天";
}

bool cooldownElapsed(std::int64_t lastAlertAt, std::int64_t now, std::int64_t cooldownSeconds)
{
    return lastAlertAt < 0 || now - lastAlertAt >= cooldownSeconds;
}

// 同类报警的冷却：step 是“翻倍档位”（0 = 第一次之后的间隔 base，1 = 2×，……），
// 结果封顶 max。用循环而不是移位，避免档位很大时溢出（档位随报警次数增长，有封顶兜底）。
std::int64_t alertCooldownFor(const HealthProfile &profile, int streak)
{
    const std::int64_t base = std::min(profile.alertCooldownSeconds, profile.maxAlertCooldownSeconds);
    std::int64_t cooldown = base;
    for (int step = 0; step < streak; ++step)
    {
        if (cooldown >= profile.maxAlertCooldownSeconds / 2)
            return profile.maxAlertCooldownSeconds;
        cooldown = std::min(cooldown * 2, profile.maxAlertCooldownSeconds);
    }
    return cooldown;
}

std::int64_t windowSecondsFor(const HealthProfile &profile, HealthSeverity severity)
{
    return severity == HealthSeverity::NeedsAttention ? profile.attentionWindowSeconds
                                                      : profile.transientWindowSeconds;
}

bool reachesThreshold(const HealthProfile &profile, HealthSeverity severity, int failures,
                      int attempts, std::int64_t failingForSeconds)
{
    const bool attention = severity == HealthSeverity::NeedsAttention;
    const int minFailures = attention ? profile.attentionMinFailures : profile.transientMinFailures;
    const double minRatio = attention ? profile.attentionMinRatio : profile.transientMinRatio;
    const bool failingOften = failures >= minFailures && attempts > 0 &&
                              static_cast<double>(failures) / attempts >= minRatio;
    // 持续时长只约束临时故障。不能给“需要处理”当成下限 0 来比：上报与 collect 各自取时间，
    // 刚失败的那一刻可能比 now 还晚，时长是负的
    return failingOften && (attention || failingForSeconds >= profile.transientMinDurationSeconds);
}

// 三种事件都有的部分
HealthEvent makeEvent(HealthEventKind kind, const std::pair<std::string, std::string> &subjectKey,
                      const HealthProfile &profile, HealthSeverity severity, std::int64_t now)
{
    HealthEvent event;
    event.kind = kind;
    event.sourceId = subjectKey.first;
    event.subject = subjectKey.second;
    event.displayName = profile.displayName;
    event.severity = severity;
    event.collectedAt = now;
    return event;
}
} // namespace

HealthAggregator::HealthAggregator(const HealthProfileRegistry &profiles, Clock clock)
    : profiles_(profiles),
      clock_(clock ? std::move(clock)
                   : Clock([] { return static_cast<std::int64_t>(std::time(nullptr)); }))
{
}

void HealthAggregator::report(HealthSignal signal)
{
    const std::optional<HealthProfile> profile = profiles_.find(signal.sourceId);
    if (!profile.has_value())
    {
        bool firstTime = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            firstTime = warnedUnknownSources_.insert(signal.sourceId).second;
        }
        // 日志在锁外：Log 自己有队列锁，不在持本锁时嵌套
        if (firstTime)
            LOG_WARNING("健康上报被丢弃：未注册的来源 id=" + signal.sourceId);
        return;
    }

    const std::int64_t now = clock_();
    const std::string detail = sanitizeDetail(std::move(signal.detail));
    const std::string hint = sanitizeDetail(std::move(signal.hint));

    std::lock_guard<std::mutex> lock(mutex_);
    SubjectState &state = subjectLocked(signal.sourceId, signal.subject, now);
    state.lastUpdatedAt = now;
    pruneToWindowsLocked(state, *profile, now);

    if (signal.ok)
    {
        pushSampleLocked(state, Sample{now, SampleKind::Success});
        // 成功同时计入两类：另一类坏着的时候，这一类的恢复计数照常往前走
        if (state.attention.consecutiveSuccesses < profile->recoverySuccesses)
            ++state.attention.consecutiveSuccesses;
        if (state.transient.consecutiveSuccesses < profile->recoverySuccesses)
            ++state.transient.consecutiveSuccesses;
        return;
    }

    const bool attention = signal.severity == HealthSeverity::NeedsAttention;
    const SampleKind kind = attention ? SampleKind::AttentionFailure : SampleKind::TransientFailure;
    ClassState &which = attention ? state.attention : state.transient;

    pushSampleLocked(state, Sample{now, kind});
    // 只打断这一类的连续成功与安静期：另一类失败不推迟这一类的恢复
    which.consecutiveSuccesses = 0;
    which.lastFailureAt = now;
    if (which.firstFailureAt < 0)
        which.firstFailureAt = now;
    which.lastCode = signal.code;
    which.lastDetail = detail;
    which.lastHint = hint;
}

std::vector<HealthEvent> HealthAggregator::collect(std::int64_t now)
{
    std::vector<HealthEvent> events;
    std::lock_guard<std::mutex> lock(mutex_);

    for (auto it = subjects_.begin(); it != subjects_.end();)
    {
        const SubjectKey &key = it->first;
        SubjectState &state = it->second;
        const std::optional<HealthProfile> profile = profiles_.find(key.first);
        if (!profile.has_value())
        {
            ++it;
            continue;
        }

        if (shouldStopTracking(state, *profile, now))
        {
            // 报警中的告诉收件人“不再跟踪”（否则它永远等不到恢复），没报警的静默清掉
            if (state.alerting())
                events.push_back(retiredEvent(key, state, *profile, now));
            it = subjects_.erase(it);
            continue;
        }

        pruneToWindowsLocked(state, *profile, now);
        // 先判“需要处理”：同一轮里它刚报出或刚恢复，都影响“临时故障”要不要压住
        for (const HealthSeverity severity : {HealthSeverity::NeedsAttention, HealthSeverity::Transient})
        {
            std::optional<HealthEvent> event = judgeClassLocked(key, state, *profile, severity, now);
            if (event.has_value())
                events.push_back(std::move(*event));
        }
        ++it;
    }
    return events;
}

bool HealthAggregator::hasRecovered(const ClassState &cs, const HealthProfile &profile,
                                    std::int64_t now)
{
    // 只看这一类自己的连续成功与安静期：另一类失败不参与判定（它只会打断它自己的恢复）
    const bool quietEnough =
        cs.lastFailureAt < 0 || now - cs.lastFailureAt >= profile.recoveryQuietSeconds;
    return cs.alertActive && cs.consecutiveSuccesses >= profile.recoverySuccesses && quietEnough;
}

bool HealthAggregator::shouldStopTracking(const SubjectState &state, const HealthProfile &profile,
                                          std::int64_t now)
{
    const bool stale = profile.staleSubjectSeconds > 0 &&
                       now - state.lastUpdatedAt >= profile.staleSubjectSeconds;
    // 这一轮能恢复的先走恢复（例如自检关着期间已经好了、又闲置到期）：让收件人收到
    // “已恢复”而不是“不再跟踪”；恢复后的下一轮再按闲置清掉
    return stale && !hasRecovered(state.attention, profile, now) &&
           !hasRecovered(state.transient, profile, now);
}

HealthEvent HealthAggregator::retiredEvent(const SubjectKey &key, const SubjectState &state,
                                           const HealthProfile &profile, std::int64_t now)
{
    const HealthSeverity severity =
        state.attention.alertActive ? HealthSeverity::NeedsAttention : HealthSeverity::Transient;
    HealthEvent event = makeEvent(HealthEventKind::Retired, key, profile, severity, now);
    event.outageSeconds = now - state.lastUpdatedAt; // 闲置了多久
    return event;
}

std::optional<HealthEvent> HealthAggregator::judgeClassLocked(const SubjectKey &key, SubjectState &state,
                                                              const HealthProfile &profile,
                                                              HealthSeverity severity,
                                                              std::int64_t now) const
{
    const ClassState &cs = classOf(state, severity);
    if (hasRecovered(cs, profile, now))
        return recoverLocked(key, state, profile, severity, now);

    // 一件事只报一次（档案开关 suppressTransientWhileAttention 打开时）：同一对象
    // 已有“需要处理”的报警挂着，就不再为它另报“临时故障”。临时类的样本照常累积，
    // 需要处理的那类恢复后照常判定；放在恢复判定之后，已挂着的临时报警照常恢复。
    if (severity == HealthSeverity::Transient && profile.suppressTransientWhileAttention &&
        state.attention.alertActive)
        return std::nullopt;

    return alertIfDueLocked(key, state, profile, severity, now);
}

std::optional<HealthEvent> HealthAggregator::recoverLocked(const SubjectKey &key, SubjectState &state,
                                                           const HealthProfile &profile,
                                                           HealthSeverity severity,
                                                           std::int64_t now) const
{
    ClassState &cs = classOf(state, severity);
    // 起点兜底：万一没有留下报警起始（不该发生），按“现在”算，绝不拿 -1
    // 去做减法（那会得到几万天，或者变成负数）
    const std::int64_t startedAt = cs.incidentStartedAt >= 0 ? cs.incidentStartedAt : now;
    const std::int64_t outage = std::max<std::int64_t>(0, now - startedAt);

    HealthEvent event = failureEvent(HealthEventKind::Recovery, key, cs, profile, severity, now);
    event.windowFailures = cs.alarmFailures;
    event.windowAttempts = cs.alarmAttempts;
    event.firstFailureAt = cs.alarmFirstFailureAt;
    event.outageSeconds = outage;

    // 恢复只清这一类的“这一轮坏”：样本、连续成功、首次失败、报警快照。
    // 这一类的冷却与翻倍计数**不重置**——否则间歇故障每次都能立刻再报一遍。
    cs.alertActive = false;
    cs.consecutiveSuccesses = 0;
    cs.incidentStartedAt = 0;
    cs.firstFailureAt = -1;
    cs.alarmFailures = 0;
    cs.alarmAttempts = 0;
    cs.alarmFirstFailureAt = 0;
    dropFailureSamplesLocked(state, failureKindOf(severity));

    if (outage < profile.minOutageToReportSeconds)
        return std::nullopt;
    // 报出了这一类的恢复消息：这次故障告一段落，下一次再坏从基础冷却重新数
    cs.alertStreak = 0;
    return event;
}

std::optional<HealthEvent> HealthAggregator::alertIfDueLocked(const SubjectKey &key, SubjectState &state,
                                                              const HealthProfile &profile,
                                                              HealthSeverity severity,
                                                              std::int64_t now) const
{
    ClassState &cs = classOf(state, severity);
    const WindowStats stats =
        windowStatsLocked(state, now, windowSecondsFor(profile, severity), failureKindOf(severity));
    // 本轮故障的首次失败：正常路径上由 report 记下、只在窗口里没有本类失败时
    // 清空；这里兜底成“现在”，让持续时长从 0 起算而不是拿 -1 去做减法。
    const std::int64_t firstFailureAt = cs.firstFailureAt >= 0 ? cs.firstFailureAt : now;
    if (!reachesThreshold(profile, severity, stats.failures, stats.attempts(), now - firstFailureAt))
        return std::nullopt;

    // 冷却序列是 base、2×、4×……：第一次之后的间隔是 base，第二次之后 2×……
    // 所以用“已经报过几次 - 1”算翻倍档位（还没报过时按基础冷却）。
    const std::int64_t cooldown = alertCooldownFor(profile, std::max(0, cs.alertStreak - 1));
    if (!cooldownElapsed(cs.lastAlertAt, now, cooldown))
        return std::nullopt;

    HealthEvent event = failureEvent(HealthEventKind::Alert, key, cs, profile, severity, now);
    event.windowFailures = stats.failures;
    event.windowAttempts = stats.attempts();
    event.firstFailureAt = firstFailureAt;

    if (!cs.alertActive)
        cs.incidentStartedAt = firstFailureAt;
    cs.alertActive = true;
    // 恢复必须从这次报警之后重新数这一类的连续成功，不能沿用报警前的成功。
    cs.consecutiveSuccesses = 0;
    cs.alarmFailures = stats.failures;
    cs.alarmAttempts = stats.attempts();
    cs.alarmFirstFailureAt = firstFailureAt;
    cs.lastAlertAt = now;
    ++cs.alertStreak;
    return event;
}

HealthEvent HealthAggregator::failureEvent(HealthEventKind kind, const SubjectKey &key,
                                           const ClassState &cs, const HealthProfile &profile,
                                           HealthSeverity severity, std::int64_t now)
{
    HealthEvent event = makeEvent(kind, key, profile, severity, now);
    event.code = cs.lastCode;
    event.detail = cs.lastDetail;
    event.hint = cs.lastHint;
    event.windowSeconds = windowSecondsFor(profile, severity);
    return event;
}

HealthAggregator::ClassState &HealthAggregator::classOf(SubjectState &state, HealthSeverity severity)
{
    return severity == HealthSeverity::NeedsAttention ? state.attention : state.transient;
}

HealthAggregator::SampleKind HealthAggregator::failureKindOf(HealthSeverity severity)
{
    return severity == HealthSeverity::NeedsAttention ? SampleKind::AttentionFailure
                                                      : SampleKind::TransientFailure;
}

std::size_t HealthAggregator::trackedSubjectCount() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return subjects_.size();
}

bool HealthAggregator::hasSubject(const std::string &sourceId, const std::string &subject) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return subjects_.find(SubjectKey{sourceId, subject}) != subjects_.end();
}

std::string HealthAggregator::sanitizeDetail(std::string detail)
{
    // 只扫描有界的前缀：任何超出 kMaxDetailChars 的内容都会在最后被截掉，
    // 因此不处理整段输入也不会漏掉可能显示出来的密钥。
    detail.resize(utils::utf8PrefixByBytes(detail, kMaxDetailScanBytes));

    std::string sanitized;
    sanitized.reserve(detail.size());
    bool afterBearer = false;
    std::size_t i = 0;
    while (i < detail.size())
    {
        if (!isTokenChar(detail[i]))
        {
            const char c = detail[i++];
            // 原因应是一行；把换行/制表压成空格，避免破坏消息模板。
            sanitized.push_back(c == '\n' || c == '\r' || c == '\t' ? ' ' : c);
            continue;
        }

        const std::size_t start = i;
        while (i < detail.size() && isTokenChar(detail[i]))
            ++i;
        const std::string token = detail.substr(start, i - start);

        const bool looksLikeSecret =
            afterBearer || startsWithIgnoreCase(token, "sk-") ||
            (token.size() >= 32 && alnumCount(token) >= 32);
        if (looksLikeSecret)
            sanitized += "[已隐藏]";
        else
            sanitized += token;

        afterBearer = !looksLikeSecret && equalsIgnoreCase(token, "Bearer");
    }

    sanitized.resize(utils::utf8PrefixByChars(sanitized, kMaxDetailChars));
    return sanitized;
}

std::string HealthAggregator::format(const HealthEvent &event)
{
    const std::string name = event.displayName.empty() ? event.sourceId : event.displayName;
    const std::string who = name + "（" + event.subject + "）";

    const std::string type =
        event.severity == HealthSeverity::NeedsAttention ? "需要处理" : "临时故障";

    if (event.kind == HealthEventKind::Retired)
    {
        // 不分类别（两类可能都在报警），也不猜原因：闲置可能是不再使用，也可能是
        // 上报本身停了；只说事实与后果
        return "【自检】" + who + "已经 " + humanDuration(event.outageSeconds) +
               "没有任何上报，可能已经不再使用；之前的提醒不再跟踪。"
               "如果它仍在使用，下次出问题会重新提醒。";
    }
    if (event.kind == HealthEventKind::Recovery)
    {
        // 两类各自报恢复，所以消息必须说清恢复的是哪一类
        return "【自检】" + who + type + "的问题已恢复：中断约 " +
               humanDuration(event.outageSeconds) + "。";
    }
    // 先说怎么办（上报方给了建议时），再给证据：状态码、原因、最近多久里成败几次
    std::string text = "【自检】" + who + type + "：";
    if (!event.hint.empty())
        text += event.hint + "。";
    // 来源没有状态码时（如配置引用检查）不写 “code=0”，免得读起来像“HTTP 0”
    if (event.code != 0)
        text += "最近一次 code=" + std::to_string(event.code) + "，";
    text += "原因：" + (event.detail.empty() ? "（未提供）" : event.detail) + "；";
    const int successes = std::max(0, event.windowAttempts - event.windowFailures);
    text += (event.windowSeconds > 0 ? "最近 " + humanDuration(event.windowSeconds) + "内"
                                     : std::string("最近"));
    text += "失败 " + std::to_string(event.windowFailures) + " 次、成功 " +
            std::to_string(successes) + " 次";
    if (event.firstFailureAt > 0 && event.collectedAt >= event.firstFailureAt)
        text += "，首次失败于 " + humanDuration(event.collectedAt - event.firstFailureAt) + "前";
    return text + "。";
}

HealthAggregator::SubjectState &HealthAggregator::subjectLocked(const std::string &sourceId,
                                                                const std::string &subject,
                                                                std::int64_t now)
{
    const SubjectKey key{sourceId, subject};
    const auto existing = subjects_.find(key);
    if (existing != subjects_.end())
        return existing->second;

    if (subjects_.size() >= kMaxTrackedSubjects)
    {
        // 优先淘汰“未在报警中”的对象：正在报警的对象一旦被淘汰，恢复消息就永远
        // 不会发出（收件人会一直以为它还坏着）。都在报警中时只能按最久未更新淘汰，
        // 那是资源上限压过语义的取舍，记一条 WARNING 让部署者知道。
        auto oldestIdle = subjects_.end();
        auto oldest = subjects_.end();
        for (auto it = subjects_.begin(); it != subjects_.end(); ++it)
        {
            if (oldest == subjects_.end() ||
                it->second.lastUpdatedAt < oldest->second.lastUpdatedAt)
                oldest = it;
            if (it->second.alerting())
                continue;
            if (oldestIdle == subjects_.end() ||
                it->second.lastUpdatedAt < oldestIdle->second.lastUpdatedAt)
                oldestIdle = it;
        }
        const bool evictingAlerting = oldestIdle == subjects_.end();
        if (evictingAlerting)
            LOG_WARNING("健康汇总器淘汰了一个正在报警的对象（全部 " +
                        std::to_string(kMaxTrackedSubjects) + " 个对象都在报警中）：" +
                        oldest->first.first + "/" + oldest->first.second);
        subjects_.erase(evictingAlerting ? oldest : oldestIdle);
    }

    SubjectState &state = subjects_[key];
    state.lastUpdatedAt = now;
    return state;
}

void HealthAggregator::pushSampleLocked(SubjectState &state, const Sample &sample) const
{
    state.samples.push_back(sample);
    // 窗口裁切之外的第二道护栏：窗口再长也只留最近 kMaxSamplesPerSubject 个样本，
    // collect 的遍历量因此有界（高频上报的对象不会把内存与判定耗时拖长）。
    while (state.samples.size() > kMaxSamplesPerSubject)
        state.samples.pop_front();
}

void HealthAggregator::pruneToWindowsLocked(SubjectState &state, const HealthProfile &profile,
                                            std::int64_t now) const
{
    // 两类共用一条样本队列，按较长的窗口保留；各自的首次失败标记按各自的窗口清
    pruneLocked(state, now, std::max(profile.attentionWindowSeconds, profile.transientWindowSeconds));
    pruneClassLocked(state.attention, now, profile.attentionWindowSeconds);
    pruneClassLocked(state.transient, now, profile.transientWindowSeconds);
}

void HealthAggregator::pruneLocked(SubjectState &state, std::int64_t now,
                                   std::int64_t windowSeconds) const
{
    while (!state.samples.empty() && now - state.samples.front().at > windowSeconds)
        state.samples.pop_front();
}

void HealthAggregator::pruneClassLocked(ClassState &state, std::int64_t now,
                                        std::int64_t windowSeconds) const
{
    if (state.firstFailureAt < 0)
        return;
    // 只有当这一类的**最后一次**失败也已滚出窗口（窗口里已经没有任何本类失败）时，
    // 才能认定这次故障彻底过去、清空首次失败标记。持续故障期间标记保持这次故障真正的
    // 开始时刻，跨窗口累计——否则每过一个窗口就被重置，像“持续了多久”这类判断会失真。
    if (state.lastFailureAt >= 0 && now - state.lastFailureAt <= windowSeconds)
        return;
    state.firstFailureAt = -1;
}

void HealthAggregator::dropFailureSamplesLocked(SubjectState &state,
                                                SampleKind failureKind) const
{
    // 恢复时只丢这一类的失败样本：成功与另一类失败保留（另一类的窗口不受影响）
    for (auto it = state.samples.begin(); it != state.samples.end();)
    {
        if (it->kind == failureKind)
            it = state.samples.erase(it);
        else
            ++it;
    }
}

HealthAggregator::WindowStats HealthAggregator::windowStatsLocked(
    const SubjectState &state, std::int64_t now, std::int64_t windowSeconds,
    SampleKind failureKind) const
{
    WindowStats stats;
    for (const Sample &sample : state.samples)
    {
        if (now - sample.at > windowSeconds)
            continue;
        if (sample.kind == failureKind)
            ++stats.failures;
        else if (sample.kind == SampleKind::Success)
            ++stats.successes;
        // 另一类失败不计入本档的分母：两档各按自己的失败类型判断，
        // 一类失败不会稀释另一类的比例。
    }
    return stats;
}
