#ifndef MODEL_USAGE_STORE_H
#define MODEL_USAGE_STORE_H

/*
 * 模型用量的累计（model_usage 表）：按“本地日期、模型名、用途标签”一行，每次模型调用把次数与用量加进去。
 * 只存数字，不存任何请求或回复内容。标签由调用方给，这里不解释。
 * 统计是旁路：库打不开或写不了时只记日志，不影响模型调用。
 */
#include "../Port/ModelUsageReporter.h"

#include <cstdint>
#include <functional>
#include <mutex>
#include <sqlite3.h>
#include <string>
#include <vector>

// 一段日期内某个标签（或某个模型）的合计
struct ModelUsageTotal
{
    std::string name; // 标签或模型名；标签为空 = 调用方没标
    std::int64_t calls = 0;
    std::int64_t failures = 0;
    std::int64_t input_tokens = 0;
    std::int64_t cached_input_tokens = 0; // 含在 input_tokens 里
    std::int64_t output_tokens = 0;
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

    // 记到今天（本地日期）名下
    void report(const ModelUsage &usage) override;

    // 首尾两天都算在内，日期写成 YYYY-MM-DD；按输入量从多到少
    std::vector<ModelUsageTotal> totalsByLabel(const std::string &firstDate, const std::string &lastDate);
    std::vector<ModelUsageTotal> totalsByModel(const std::string &firstDate, const std::string &lastDate);

private:
    std::vector<ModelUsageTotal> readTotals(const char *sql, const std::string &firstDate,
                                            const std::string &lastDate);

    sqlite3 *db = nullptr;
    std::mutex dbMutex;
    Clock clock;
};

#endif // MODEL_USAGE_STORE_H
