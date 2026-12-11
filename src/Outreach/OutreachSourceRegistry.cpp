#include "OutreachSourceRegistry.h"

#include "../Log/Log.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

bool OutreachSourceRegistry::registerSource(OutreachSource source)
{
    if (source.id.empty())
    {
        LOG_WARNING("主动消息来源注册被拒绝：id 为空");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &existing : sources_)
    {
        if (existing.id == source.id)
        {
            LOG_WARNING("主动消息来源重复注册被忽略：id=" + source.id);
            return false;
        }
    }
    sources_.push_back(std::move(source));
    return true;
}

std::optional<OutreachSource> OutreachSourceRegistry::find(const std::string &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &source : sources_)
    {
        if (source.id == id)
            return source;
    }
    return std::nullopt;
}

std::vector<std::string> OutreachSourceRegistry::ids() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    result.reserve(sources_.size());
    for (const auto &source : sources_)
        result.push_back(source.id);
    return result;
}
