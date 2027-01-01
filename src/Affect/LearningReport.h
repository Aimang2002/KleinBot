#ifndef AFFECT_LEARNING_REPORT_H
#define AFFECT_LEARNING_REPORT_H

/*
 * 她学得怎么样：从认识账本与执行记录里数出来，给网页面板看。只读，不调模型，不写库。
 *
 * 口径（文档引用这里，不另写一份）：
 *   - 做法：kind 是 habit 或 style 的全局条目。早先的 group、person 条目和只在某个群里用的旧 habit
 *     记的是关于群和人的事，既不列出来，也不计数。
 *   - 新学、改写、放下：只数她自己回想得出的（origin 是 reflection）。整理、撤回、教导引起的变化不混进来，
 *     只在单条的历史里照实列出。ADR-040 之前她放下一条记的是 withdraw，那时还没有 retire，一样算放下。
 *   - 成立、不成立：只认 confirm、contradict，它们各对着一次具体的经历。早期的 strengthen、weaken 不算：
 *     那时她看不到某次经历里用着哪些认识，写的是“觉得该加强还是减弱”，对不上哪一次（ADR-040 的“原因”），
 *     而现在的 strengthen 是部署者把同一句又教了一遍。合计里包括后来放下的条目：只算留下来的会偏高。
 *     单条的次数与回想时给她看的是同一个算法（tallyChecks）。
 *   - 带过：执行记录 recall_json 的 before 里有它，并且 status 是 sent。她用工具查到的（tools）不算带上。
 *     queued 是还没有结果，unknown 是不知道送到没有，skipped、failed 是没说成，都不算。一次回应里一条至多算一次。
 *   - 最近几天都是本机时区的自然日，含今天。
 */
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
struct LearningDay
{
    std::string date; // YYYY-MM-DD
    int added = 0;
    int rewritten = 0;
    int dropped = 0;
};

// 一条在用的做法
struct LearnedPractice
{
    std::int64_t id = 0;
    std::string text;
    int held = 0;
    int failed = 0;
    int used = 0; // 最近 kUsedDays 天带过几次
    std::string learnedOn;
    bool taught = false; // 现在起作用的这一版是部署者教的
};

struct LearningSummary
{
    static constexpr int kLearnedDays = 7;
    static constexpr int kCheckedDays = 30;
    static constexpr int kUsedDays = 14;

    bool recorded = false; // 有没有过任何一条做法；没有时下面都是空的
    int learnedLately = 0;
    int heldLately = 0;
    int failedLately = 0;
    std::vector<LearningDay> days; // 从早到晚，没有变化的日子也在里面
    std::vector<LearnedPractice> practices;

    std::size_t usedLately() const; // 在用的做法里，最近 kUsedDays 天带过的有几条
};

// 一条做法的一次变化
struct PracticeChange
{
    std::string date;
    std::string change; // 账本历史里的 change 与 origin，原样
    std::string origin;
    std::string text; // 变化之后的正文
};

class LearningReport
{
public:
    // 构造时不碰数据库。每次查询自己开一条连接：不占账本与决策库的锁，她回话时不用等面板
    explicit LearningReport(std::string dbPath);

    // days：每天的变化数最近几天。没有值 = 没读出来，不能当成 0
    std::optional<LearningSummary> summary(std::time_t now, int days) const;
    // 某条做法的全部变化，新的在前；空 = 没有这条做法。没有值 = 没读出来
    std::optional<std::vector<PracticeChange>> changesOf(std::int64_t id) const;

private:
    const std::string path;
};
} // namespace affect

#endif // AFFECT_LEARNING_REPORT_H
