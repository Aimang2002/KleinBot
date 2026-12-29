#ifndef MODEL_USAGE_REPORTER_H
#define MODEL_USAGE_REPORTER_H

#include <string>

// 模型用量上报端口：每次模型调用结束后报一次用了多少。怎么累加、存在哪里，全在实现侧
//（与 HealthReporter 同一种接法：边缘 → 端口 ← 实现）。
//
// label（用途标签）与 conversation_id（会话标识）都是调用方给的。这里和上报的一方都不解释、不拆，
// 只原样带过去供分组与查询。

// 一次已结束的调用。只有数字和几个名字，不带任何请求或回复内容
struct ModelUsage
{
    std::string model;
    std::string label;           // 空 = 调用方没标
    std::string conversation_id; // 空 = 不属于哪个会话，或调用方分不清
    bool ok = false;   // 返回码是 200
    int input_tokens = 0;        // 三个用量的含义见 LLMPort.h；供应商没给用量时都是 0
    int cached_input_tokens = 0;
    int output_tokens = 0;
};

// 实现必须线程安全：多条线程会同时调用模型
class ModelUsageReporter
{
public:
    virtual ~ModelUsageReporter() = default;

    virtual void report(const ModelUsage &usage) = 0;
};

// 什么都不做的默认实现：组合根注入之前也有一个有效对象，不必到处判空
class NullModelUsageReporter final : public ModelUsageReporter
{
public:
    void report(const ModelUsage &) override {}
};

inline NullModelUsageReporter &nullModelUsageReporter()
{
    static NullModelUsageReporter instance;
    return instance;
}

#endif // MODEL_USAGE_REPORTER_H
