#include "ModelRegistry.h"
#include "../JsonParse/JsonParse.h"
#include "../Log/Log.h"
#include "../../Library/nlohmann/json.hpp"
#include <exception>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <system_error>
#include <utility>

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
        LOG_FATAL("Models JSON 解析失败！error:" + std::string(e.what()));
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
    for (int i = 0; i < models.size(); i++)
    {
        const nlohmann::json &model = models[i];
        ChatModel cm;
        // 提取 ModelName 或 name 字段
        if (model.contains("ModelName") && model["ModelName"].is_array())
        {
            const nlohmann::json &modelNamesArray = model["ModelName"];
            for (int j = 0; j < modelNamesArray.size(); j++)
            {
                cm.modelList.insert(modelNamesArray[j]);
            }
        }
        else if (model.contains("name") && model["name"].is_array())
        {
            const nlohmann::json &modelNamesArray = model["name"];
            for (int j = 0; j < modelNamesArray.size(); j++)
            {
                cm.modelList.insert(modelNamesArray[j]);
            }
        }

        // 提取其余字段
        cm.api_key = model.value("api_key", "");
        cm.endpoint = model.value("api_endpoint", "");
        cm.api_standard = model.value("APIStandard", "");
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

    std::lock_guard<std::mutex> lock(mutex);
    chatModels = std::move(parsed);
    return true;
}
