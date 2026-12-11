#ifndef OUTREACH_SOURCE_REGISTRY_H
#define OUTREACH_SOURCE_REGISTRY_H

#include "OutreachTypes.h"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 主动消息来源注册表（形如 ToolRegistry）：组合根在启动期把每个来源的声明注册进来，
// 之后 post/flush 只读。注册与查找都加锁，允许注册完成后仍有别的线程查找；
// 运行期不增删来源（同一 id 重复注册会被忽略并告警）。
class OutreachSourceRegistry
{
public:
    // 注册来源声明。id 为空或重复时返回 false（重复时记一条 WARNING）。
    bool registerSource(OutreachSource source);

    // 按 id 取一份声明副本；未注册返回 nullopt。返回副本让调用方不必持有注册表锁，
    // 也不用担心注册表之后被销毁。
    std::optional<OutreachSource> find(const std::string &id) const;

    // 已注册来源的 id，按注册顺序（启动日志用）。
    std::vector<std::string> ids() const;

private:
    mutable std::mutex mutex_;
    std::vector<OutreachSource> sources_;
};

#endif // OUTREACH_SOURCE_REGISTRY_H
