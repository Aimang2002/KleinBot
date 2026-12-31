#include "ModelRegistry.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../utils/JsonRead.h"
#include "../../Library/nlohmann/json.hpp"
#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
// 注册表条目的取名规则（唯一实现，见头文件说明）：有 ModelName 数组就只读它，
// 否则读 name 数组；都没有返回空指针
const nlohmann::json *modelNameArray(const nlohmann::json &provider)
{
    for (const char *key : {"ModelName", "name"})
    {
        const nlohmann::json *names = json_read::member(provider, key);
        if (names != nullptr && names->is_array())
            return names;
    }
    return nullptr;
}

// 非字符串条目跳过——格式问题由面板的 validateModelRegistry 报出
void appendModelNames(const nlohmann::json &provider,
                      std::unordered_set<std::string> &names)
{
    if (const nlohmann::json *entries = modelNameArray(provider))
        for (const nlohmann::json &entry : *entries)
            if (entry.is_string())
                names.insert(entry.get<std::string>());
}

// 日志里指认是哪一项：序号加写在最前面的模型名
std::string entryLabel(const nlohmann::json &provider, std::size_t index)
{
    const std::string ordinal = "模型注册表第 " + std::to_string(index + 1) + " 项";
    if (const nlohmann::json *entries = modelNameArray(provider))
        for (const nlohmann::json &entry : *entries)
            if (entry.is_string())
                return ordinal + "（" + entry.get<std::string>() + "）";
    return ordinal;
}

// 读一个文本字段：没写按空处理；写了却是 null 或别的类型也按空处理，并记下是哪一项的哪个字段。
// 日志只写字段名和类型，不写值——api_key 也走这里
std::string textField(const nlohmann::json &provider, std::size_t index, const char *key)
{
    const auto found = provider.find(key);
    if (found != provider.end() && !found->is_string())
        LOG_ERROR(entryLabel(provider, index) + "的 " + key + " 应为字符串，实际是 " + found->type_name() +
                  "，按空处理；这一项的模型会用不了，请修正");
    return json_read::valueOr(provider, key, "");
}
}

std::string endpointHost(const std::string &endpoint)
{
    // 先截出授权段（到第一个 / ? # 为止）——协议分隔 “://” 只在它之前找，查询串里
    // 夹带的 “://” 不算；再去掉账号部分（user:pass@），最后去掉端口。顺序不能反：
    // 账号里的冒号会被当成端口分隔，账号还会被带进日志
    std::string host = endpoint;
    const std::size_t scheme = host.find("://");
    if (scheme != std::string::npos && scheme < host.find_first_of("/?#"))
        host.erase(0, scheme + 3);
    const std::size_t authorityEnd = host.find_first_of("/?#");
    if (authorityEnd != std::string::npos)
        host.erase(authorityEnd);
    const std::size_t at = host.rfind('@');
    if (at != std::string::npos)
        host.erase(0, at + 1);
    if (!host.empty() && host.front() == '[')
    {
        // IPv6 字面量带方括号，里面的冒号不是端口；只留方括号里的部分
        const std::size_t close = host.find(']');
        host = close == std::string::npos ? std::string{} : host.substr(0, close + 1);
    }
    else
    {
        const std::size_t port = host.find(':');
        if (port != std::string::npos)
            host.erase(port);
    }
    return host;
}

std::string registryEntrySource(const std::string &endpoint, std::size_t index, bool sharedHost)
{
    const std::string host = endpointHost(endpoint);
    const std::string ordinal = "模型注册表第 " + std::to_string(index + 1) + " 项";
    if (host.empty())
        return ordinal;
    if (sharedHost)
        return ordinal + "（" + host + "）";
    return "模型注册表里 " + host + " 那一项";
}

std::vector<std::string> registryModelNames(const nlohmann::json &document)
{
    std::vector<std::string> names;
    if (!document.is_object() || !document.contains("Models") ||
        !document["Models"].is_array())
        return names;
    std::unordered_set<std::string> unique;
    for (const nlohmann::json &provider : document["Models"])
    {
        if (provider.is_object())
            appendModelNames(provider, unique);
    }
    names.assign(unique.begin(), unique.end());
    std::sort(names.begin(), names.end());
    return names;
}

std::optional<ChatModel> ModelRegistry::find(const std::string &modelName) const
{
    std::lock_guard<std::mutex> lock(this->mutex);
    for (const auto &chatModel : this->chatModels)
    {
        if (chatModel.modelList.count(modelName) != 0)
        {
            return chatModel;
        }
    }
    return std::nullopt;
}

std::vector<ChatModel> ModelRegistry::all() const
{
    std::lock_guard<std::mutex> lock(this->mutex);
    return this->chatModels;
}

std::vector<std::string> ModelRegistry::modelNames() const
{
    std::lock_guard<std::mutex> lock(this->mutex);
    std::vector<std::string> names;
    for (const ChatModel &chatModel : this->chatModels)
        names.insert(names.end(), chatModel.modelList.begin(), chatModel.modelList.end());
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

bool ModelRegistry::reload()
{
    // 读文件与解析在锁外完成：任何失败路径都不碰旧表（解析失败保留旧表继续服务），
    // 锁内只做一次整体交换，读侧拿到的是完整的新表或完整的旧表
    std::ifstream ifsJson(registryPath);
    if (!ifsJson.is_open())
    {
        // 相对路径随进程工作目录解析，打不开时给出绝对路径方便定位 cwd 漂移；
        // 文件不存在与打开失败分开提示——首次部署没有注册表是正常状态，引导走面板
        std::error_code error;
        const std::string absolute =
            std::filesystem::absolute(registryPath, error).string();
        if (std::filesystem::exists(registryPath, error))
        {
            LOG_ERROR("模型配置文件打开失败：" + absolute +
                      "（相对工作目录 " + registryPath + "，请检查文件权限或工作目录是否正确）");
        }
        else
        {
            LOG_WARNING("模型注册表尚未创建（首次部署属正常）：" + absolute +
                        " 不存在；请在 Web 配置面板「模型供应商」页添加并保存，保存后自动加载");
        }
        return false;
    }
    std::string json((std::istreambuf_iterator<char>(ifsJson)), std::istreambuf_iterator<char>());
    ifsJson.close();

    nlohmann::json document;
    try
    {
        document = nlohmann::json::parse(json);
    }
    catch (const std::exception &e)
    {
        LOG_FATAL("Models JSON 解析失败！error:" + log_text::reasonOf(e));
        return false;
    }
    if (!document.contains("Models") || !document["Models"].is_array())
    {
        LOG_FATAL("JSON 数据中缺少 Models 字段或 Models 不是数组！");
        return false;
    }

    std::vector<ChatModel> parsed;
    const nlohmann::json &models = document["Models"];
    parsed.reserve(models.size());
    for (std::size_t i = 0; i < models.size(); i++)
    {
        const nlohmann::json &model = models[i];
        if (!model.is_object())
            LOG_ERROR(entryLabel(model, i) + "应为对象，实际是 " + model.type_name() + "，按空项处理");
        ChatModel cm;
        // 提取 ModelName 或 name 字段（规则与 registryModelNames 共用）
        appendModelNames(model, cm.modelList);

        // 提取其余字段
        cm.api_key = textField(model, i, "api_key");
        cm.endpoint = textField(model, i, "api_endpoint");
        cm.api_standard = textField(model, i, "APIStandard");
        // 能力标注双形态：布尔=旧版整组继承，展开成全组名单；数组=按模型正向名单。
        // 其它类型宽容忽略——绝不因能力字段抛异常导致整份注册表加载失败
        const nlohmann::json *capabilities = nullptr;
        if (model.contains("Capabilities") && model["Capabilities"].is_object())
            capabilities = &model["Capabilities"];
        else if (model.contains("capabilities") && model["capabilities"].is_object())
            capabilities = &model["capabilities"];
        if (capabilities != nullptr && capabilities->contains("vision"))
        {
            const nlohmann::json &vision = (*capabilities)["vision"];
            if (vision.is_boolean() && vision.get<bool>())
                cm.visionModels = cm.modelList;
            else if (vision.is_array())
            {
                for (const nlohmann::json &entry : vision)
                    if (entry.is_string())
                        cm.visionModels.insert(entry.get<std::string>());
            }
        }
        parsed.push_back(std::move(cm));
    }
    // 来源等全部条目读完再填：同一主机名出现在不止一项时要带上序号才分得清
    std::unordered_map<std::string, int> hostCount;
    for (const ChatModel &entry : parsed)
        ++hostCount[endpointHost(entry.endpoint)];
    for (std::size_t index = 0; index < parsed.size(); ++index)
    {
        const std::string host = endpointHost(parsed[index].endpoint);
        parsed[index].source = registryEntrySource(parsed[index].endpoint, index,
                                                   !host.empty() && hostCount[host] > 1);
    }

    std::lock_guard<std::mutex> lock(mutex);
    chatModels = std::move(parsed);
    return true;
}
