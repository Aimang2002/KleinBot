#ifndef MODELREGISTRY_H
#define MODELREGISTRY_H

#include "ChatModel.h"
#include "../../Library/nlohmann/json_fwd.hpp"
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// 注册表 JSON 里取模型名的唯一规则：每个条目有 ModelName 数组就只读它，否则读
// name 数组；非字符串条目跳过（格式问题由面板的 validateModelRegistry 报出，加载保持宽容）。
// ModelRegistry::reload 与面板保存注册表前的引用检查共用这一份逻辑，避免两处各写一遍。
// document 是整份注册表（含 Models 数组）；不是对象/没有 Models 数组时返回空。
std::vector<std::string> registryModelNames(const nlohmann::json &document);

class ModelRegistry
{
public:
    explicit ModelRegistry(std::string registryPath) : registryPath(std::move(registryPath)) { reload(); }
    // find/all 按值返回：注册表支持运行期热重载，返回内部指针会在重载时悬空
    std::optional<ChatModel> find(const std::string &modelName) const;
    std::vector<ChatModel> all() const;
    // 全部已注册模型名（每个条目按 ModelName、没有则 name 取，去重后按字典序）：配置引用检查用
    std::vector<std::string> modelNames() const;
    bool reload();

private:
    std::string registryPath;
    mutable std::mutex mutex;
    std::vector<ChatModel> chatModels;
};

#endif // MODELREGISTRY_H
