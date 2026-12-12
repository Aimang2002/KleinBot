#ifndef HEALTH_REPORTER_H
#define HEALTH_REPORTER_H

#include <string>

// 健康上报端口：边缘模块（模型调用、配置引用、出站回执……）只依赖本头文件，
// 不依赖健康汇总器的实现。具体怎么判断、何时报警、报给谁，全在实现侧。
//
// 这里同时放两个最小的数据类型（原因见下）：边缘要上报一次失败，必须能说出
// “是哪一类失败”。把它们放在 Port 下，边缘就不必包含 src/Health/，
// 汇总器反过来包含本头文件——依赖方向仍然是边缘 → 端口 → 实现。
//
// 失败类型（只在 ok=false 时有意义）。核心不解释状态码，只按上报方给的分类判断。
enum class HealthSeverity
{
    NeedsAttention, // 需要人处理：余额不足、权限被拒……
    Transient       // 可能自己恢复：限流、5xx、超时……
};

// 一次健康上报。凑齐判断所需的最小事实：谁、哪个对象、成没成、哪类失败、
// 原始状态码与一句原因。原因由实现侧截断并抹掉疑似密钥。
struct HealthSignal
{
    std::string sourceId;
    std::string subject; // 被上报对象的名字（如某个模型名、某个配置键）
    bool ok = true;
    HealthSeverity severity = HealthSeverity::NeedsAttention; // ok=true 时忽略
    int code = 0;                                             // 原始状态码，可 0
    std::string detail; // 一句原因，可为空
    // 给人看的处理建议（一句“该去检查哪里、怎么改”），可为空。怎么处理是上报方的
    // 知识，核心只原样带进警报；同样会被截断并抹掉疑似密钥
    std::string hint;
};

// 上报端口：实现必须线程安全、不阻塞（调用方可能在请求路径或传输线程上）。
class HealthReporter
{
public:
    virtual ~HealthReporter() = default;

    virtual void report(HealthSignal signal) = 0;
};

// 什么都不做的默认实现：边缘模块在组合根注入之前（单独构造、测试）也持有
// 一个有效对象，不必到处判空。组合根注入真实实现后不再用它。
class NullHealthReporter final : public HealthReporter
{
public:
    void report(HealthSignal) override {}
};

// 进程内共用的空对象：边缘持有它的地址，省掉每个实例一个成员与判空
inline NullHealthReporter &nullHealthReporter()
{
    static NullHealthReporter instance;
    return instance;
}

#endif // HEALTH_REPORTER_H
