#ifndef CONFIG_REFERENCE_HEALTH_H
#define CONFIG_REFERENCE_HEALTH_H

#include "../Configuration/SchemaConfig.h"
#include "../Port/HealthReporter.h"

#include <cstddef>
#include <set>
#include <string>
#include <vector>

// 配置引用自检（边缘，组合根周期调用）：把“配置里引用的模型名还在不在注册表里”
// 变成健康信号。检查本身仍由 Configuration/ModelReferenceCheck 的纯函数做，
// 这里只做翻译：Error → NeedsAttention 失败（subject = 配置键）；Warning（软引用
// 有回退）不上报，避免噪音；注册表为空时整轮跳过——口径与启动检查相同
// （首次部署还没有注册表，不该为此报警）。
//
// 有状态是刻意的：纯函数只告诉“现在哪些键坏了”，不告诉“上一轮哪些键坏了”。
// 修好一个键之后必须能上报一次 ok，汇总器才会发出“已恢复”并清掉报警；所以这里
// 记住上一轮报过失败的键，本轮这些键没有 Error 就报 ok。不记住的普通键不报 ok，
// 软引用键也不报 ok——否则每 5 分钟就会给每个键刷一条成功样本。
//
// 线程安全：poll 由轮询线程单独调用（与组合根用法一致）；状态不跨线程共享。
class ConfigReferenceHealth
{
public:
    // 健康档案的 id（组合根注册档案与这里上报必须用同一个）
    static constexpr const char *kSourceId = "config";
    // 记住的失败键上限：正常配置里失效的键不过几个，这只是防无界增长
    static constexpr std::size_t kMaxTrackedKeys = 32;

    explicit ConfigReferenceHealth(HealthReporter &reporter);

    // 检查一轮并上报。注册表为空时什么都不做（连“上次失败”的记忆也不动）。
    void poll(const SchemaConfig &config, const std::vector<std::string> &registeredModels);

    // 当前记住的失败键数量（自检与测试用）
    std::size_t trackedFailureCount() const;

private:
    HealthReporter &reporter_;
    std::set<std::string> failingKeys_;
};

#endif // CONFIG_REFERENCE_HEALTH_H
