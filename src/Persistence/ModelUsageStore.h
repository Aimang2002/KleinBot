#ifndef MODEL_USAGE_STORE_H
#define MODEL_USAGE_STORE_H

/*
 * 模型用量的两张表，每次模型调用各记一笔：
 * - model_usage：按“本地日期、模型名、用途标签”一行，把次数与用量加进去，一直保留；
 * - model_calls：一次调用一行，带会话标识与时刻，只保留 kCallKeepSeconds。
 * 只存数字与几个名字，不存任何请求或回复内容。标签与会话标识由调用方给，这里不解释、不拆。
 * 统计是旁路：库打不开或写不了时只记日志，不影响模型调用。
 */
#include "../Port/ModelUsageReporter.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <sqlite3.h>
#include <string>
#include <vector>

// 一段日期内某个标签（或某个模型、某一天）的合计
struct ModelUsageTotal
{
    std::string name; // 标签、模型名或日期，看按什么合计；标签为空 = 调用方没标
    std::int64_t calls = 0;
    std::int64_t failures = 0;
    std::int64_t input_tokens = 0;
    std::int64_t cached_input_tokens = 0; // 含在 input_tokens 里
    std::int64_t output_tokens = 0;
    // 上面的输入与命中里，标签在调用方所给名单里的那部分；没给名单就是 0
    std::int64_t selected_input_tokens = 0;
    std::int64_t selected_cached_input_tokens = 0;
};

class ModelUsageStore final : public ModelUsageReporter
{
public:
    using Clock = std::function<std::int64_t()>; // 秒；空 = 系统时钟

    explicit ModelUsageStore(const std::string &dbPath, Clock clock = {});
    ~ModelUsageStore() override;
    ModelUsageStore(const ModelUsageStore &) = delete;
    ModelUsageStore &operator=(const ModelUsageStore &) = delete;

    bool isOpen() const { return db != nullptr; }

    static constexpr std::int64_t kCallKeepSeconds = 14 * 24 * 3600; // 按次明细保留 14 天

    // 两张表一起记，要么都记上，要么都不记
    void report(const ModelUsage &usage) override;

    // 首尾两天都算在内，日期写成 YYYY-MM-DD；按输入量从多到少。
    // selectedLabels：另外单独合计哪些标签（整串相等才算），为什么选它们由调用方定
    std::vector<ModelUsageTotal> totalsByLabel(const std::string &firstDate, const std::string &lastDate,
                                               const std::vector<std::string> &selectedLabels = {});
    std::vector<ModelUsageTotal> totalsByModel(const std::string &firstDate, const std::string &lastDate,
                                               const std::vector<std::string> &selectedLabels = {});
    // 按日期从早到晚；没有记录的日子不在里面
    std::vector<ModelUsageTotal> totalsByDate(const std::string &firstDate, const std::string &lastDate,
                                              const std::vector<std::string> &selectedLabels = {});

    // 一个会话在 [from, until) 里按标签的合计。只能一次问一个会话、一段时间，返回里也不带会话标识：
    // 谁能问哪个会话由调用方用代码定死，这里不给“全部会话”的查法。标识为空时一律返回空
    std::vector<ModelUsageTotal> conversationTotals(const std::string &conversationId, std::int64_t from,
                                                    std::int64_t until);

    // 删掉过了保留期的按次明细，返回条数。按天累加的那张表不动
    std::size_t pruneCalls();

private:
    std::int64_t now() const;
    bool execute(const char *sql);
    bool addToDay(const ModelUsage &usage, const std::string &localDate);
    bool addCall(const ModelUsage &usage, std::int64_t calledAt);
    std::vector<ModelUsageTotal> readTotals(const std::string &nameColumn, const std::string &order,
                                            const std::string &firstDate, const std::string &lastDate,
                                            const std::vector<std::string> &selectedLabels);

    sqlite3 *db = nullptr;
    std::mutex dbMutex;
    Clock clock;
};

#endif // MODEL_USAGE_STORE_H
