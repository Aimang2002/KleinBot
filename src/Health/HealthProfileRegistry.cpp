#include "HealthProfileRegistry.h"

#include "../Log/Log.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

bool HealthProfileRegistry::registerProfile(HealthProfile profile)
{
    if (profile.id.empty())
    {
        LOG_WARNING("健康档案注册被拒绝：id 为空");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &existing : profiles_)
    {
        if (existing.id == profile.id)
        {
            LOG_WARNING("健康档案重复注册被忽略：id=" + profile.id);
            return false;
        }
    }
    profiles_.push_back(std::move(profile));
    return true;
}

std::optional<HealthProfile> HealthProfileRegistry::find(const std::string &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &profile : profiles_)
    {
        if (profile.id == id)
            return profile;
    }
    return std::nullopt;
}

std::vector<std::string> HealthProfileRegistry::ids() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    result.reserve(profiles_.size());
    for (const auto &profile : profiles_)
        result.push_back(profile.id);
    return result;
}
