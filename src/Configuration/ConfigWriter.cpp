#include "ConfigWriter.h"
#include "ConfigLoader.h"
#include "../Log/LogText.h"
#include "../utils/FsUtil.h"
#include "../../Library/nlohmann/json.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <fstream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <vector>

namespace
{
using json = nlohmann::json;

bool isSecretKey(const std::string &key)
{
    static const std::set<std::string> keys = {"api_key", "access_token", "secret"};
    return keys.find(key) != keys.end();
}

bool isMaskedSentinel(const json &value)
{
    return value.is_string() && value.get<std::string>() == kConfigMaskedSentinel;
}

json maskValue(const json &value)
{
    if (value.is_object())
    {
        json masked = json::object();
        for (const auto &entry : value.items())
        {
            if (isSecretKey(entry.key()))
                masked[entry.key()] = kConfigMaskedSentinel;
            else
                masked[entry.key()] = maskValue(entry.value());
        }
        return masked;
    }
    if (value.is_array())
    {
        json masked = json::array();
        for (const json &item : value)
            masked.push_back(maskValue(item));
        return masked;
    }
    return value;
}

// 数组元素按身份匹配恢复密钥，避免删除或重排后按位置恢复把 A 的密钥写进 B。
// 有数组字段（如模型注册表的 ModelName）时只认数组字段相等——枚举/布尔这类弱字段
// （APIStandard、enabled）在多个元素间普遍相等，不能当身份；没有数组字段时退回
// 任意非密钥字段相等。匹配不上则保持候选原值，残留哨兵由调用方兜底置空并提示
bool hasArrayField(const json &object)
{
    for (const auto &entry : object.items())
    {
        if (!isSecretKey(entry.key()) && entry.value().is_array())
            return true;
    }
    return false;
}

bool sharesArrayIdentity(const json &left, const json &right)
{
    for (const auto &entry : left.items())
    {
        if (isSecretKey(entry.key()) || !entry.value().is_array())
            continue;
        const auto iterator = right.find(entry.key());
        if (iterator != right.end() && *iterator == entry.value())
            return true;
    }
    return false;
}

bool sharesIdentity(const json &left, const json &right)
{
    if (hasArrayField(left) || hasArrayField(right))
        return sharesArrayIdentity(left, right);
    for (const auto &entry : left.items())
    {
        if (isSecretKey(entry.key()) || entry.value().is_object() || entry.value().is_null() ||
            entry.value().is_array())
            continue;
        const auto iterator = right.find(entry.key());
        if (iterator != right.end() && *iterator == entry.value())
            return true;
    }
    return false;
}

json restoreValue(const json &candidate, const json &current)
{
    if (isMaskedSentinel(candidate))
        return current;
    if (candidate.is_object() && current.is_object())
    {
        json restored = json::object();
        for (const auto &entry : candidate.items())
        {
            if (current.contains(entry.key()))
                restored[entry.key()] = restoreValue(entry.value(), current.at(entry.key()));
            else
                restored[entry.key()] = entry.value();
        }
        return restored;
    }
    if (candidate.is_array() && current.is_array())
    {
        json restored = json::array();
        std::vector<bool> used(current.size(), false);
        for (const json &element : candidate)
        {
            const json *match = nullptr;
            if (element.is_object())
            {
                for (std::size_t index = 0; index < current.size(); ++index)
                {
                    if (used[index] || !current[index].is_object())
                        continue;
                    if (sharesIdentity(element, current[index]))
                    {
                        match = &current[index];
                        used[index] = true;
                        break;
                    }
                }
            }
            restored.push_back(match == nullptr ? element : restoreValue(element, *match));
        }
        return restored;
    }
    return candidate;
}
}

json maskSecrets(const json &document)
{
    return maskValue(document);
}

json restoreMaskedSecrets(const json &candidate, const json &current)
{
    return restoreValue(candidate, current);
}

bool writeJsonAtomically(const std::string &path, const json &document,
                         std::vector<ConfigDiagnostic> &diagnostics)
{
    const std::optional<utils::FileWriteError> error = utils::writeFileAtomically(path, document.dump(4) + "\n");
    if (!error)
        return true;
    diagnostics.push_back({ConfigSeverity::Fatal, ConfigErrorCategory::Source, error->path, error->reason});
    return false;
}

ConfigWriter::Result ConfigWriter::write(const std::string &path, const json &candidate)
{
    std::lock_guard<std::mutex> lock(writeMutex);
    Result result;

    json current;
    {
        // 读句柄必须在替换动作前关闭：Windows 上打开中的文件会挡住 rename 替换
        // （目标句柄不含 FILE_SHARE_DELETE，报 Permission denied）
        std::ifstream input(path);
        if (!input.is_open())
        {
            result.diagnostics.push_back({ConfigSeverity::Fatal, ConfigErrorCategory::Source,
                                          path, "当前配置文件无法打开，写回中止"});
            return result;
        }
        std::ostringstream buffer;
        buffer << input.rdbuf();
        try
        {
            current = json::parse(buffer.str());
        }
        catch (const std::exception &error)
        {
            result.diagnostics.push_back({ConfigSeverity::Fatal, ConfigErrorCategory::Source,
                                          path, "当前配置文件不是有效 JSON：" + log_text::reasonOf(error)});
            return result;
        }
    }

    const json merged = restoreMaskedSecrets(candidate, current);

    const ConfigLoadResult validation = ConfigLoader().loadDocument(merged);
    if (!validation.canStart())
    {
        result.diagnostics = validation.diagnostics;
        return result;
    }

    // 写回严格：加载器会丢弃/替换的值（任何 Type 诊断，无论 severity）不得落盘，
    // 否则面板显示「保存成功」而运行时悄悄回退默认值（2026-11-08 bot.aliases 被写成 null）。
    // 读取仍宽容：启动与 #刷新配置文件 读手改文件时 Type 诊断照旧只记录为 Warning
    const bool hasTypeDiagnostic = std::any_of(
        validation.diagnostics.begin(), validation.diagnostics.end(),
        [](const ConfigDiagnostic &diagnostic) {
            return diagnostic.category == ConfigErrorCategory::Type;
        });
    if (hasTypeDiagnostic)
    {
        result.diagnostics = validation.diagnostics;
        return result;
    }

    if (!writeJsonAtomically(path, merged, result.diagnostics))
        return result;

    result.success = true;
    result.diagnostics = validation.diagnostics;
    return result;
}
