#include "DefaultPersona.h"

#include "../Log/Log.h"
#include "../utils/Encoding.h"
#include "../utils/FsUtil.h"
#include "../utils/Utils.hpp"

#include <fstream>
#include <optional>
#include <sstream>
#include <utility>

DefaultPersona::DefaultPersona(std::string path, const Live<BotIdentity> &bot)
    : filePath(std::move(path)), botIdentity(bot)
{
}

DefaultPersona::Current DefaultPersona::read() const
{
    const auto builtIn = [this] { return Current{"你是" + botIdentity.get()->name + "，部署者的AI助手。", true}; };

    std::ifstream input(filePath);
    if (!input.is_open())
    {
        warnOnce(Problem::Missing);
        return builtIn();
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string content = buffer.str();
    std::string persona = utils::trim(utils::toValidUtf8(content));
    if (persona.empty())
    {
        warnOnce(Problem::Empty);
        return builtIn();
    }
    warnOnce(utils::isValidUtf8(content) ? Problem::None : Problem::NotUtf8);
    return {std::move(persona), false};
}

void DefaultPersona::warnOnce(Problem problem) const
{
    if (warnedProblem.exchange(problem) == problem)
        return;
    switch (problem)
    {
    case Problem::None:
        break;
    case Problem::Missing:
        LOG_WARNING("默认人格文件缺失：" + filePath + "，使用内置默认人格");
        break;
    case Problem::Empty:
        LOG_WARNING("默认人格文件为空：" + filePath + "，使用内置默认人格");
        break;
    case Problem::NotUtf8:
        LOG_WARNING("默认人格文件不是 UTF-8，不合法的字节已换成替换符，请另存为 UTF-8：" + filePath);
        break;
    }
}

DefaultPersona::SaveResult DefaultPersona::save(const std::string &text)
{
    if (!utils::isValidUtf8(text))
        return {SaveStatus::Rejected, "人格文本不是合法的 UTF-8，没有保存。"};
    const std::string persona = utils::trim(text);
    if (persona.empty())
        return {SaveStatus::Rejected, "人格不能为空，没有保存。"};
    if (persona.size() > kMaxBytes)
        return {SaveStatus::Rejected, "人格太长：现在 " + std::to_string(persona.size()) + " 字节，最多 " +
                                          std::to_string(kMaxBytes) + " 字节，请缩短后再保存。"};

    const std::lock_guard<std::mutex> lock(saveMutex);
    if (const std::optional<utils::FileWriteError> error = utils::writeFileAtomically(filePath, persona))
    {
        LOG_ERROR("默认人格没有写进文件：" + error->path + "，" + error->reason);
        return {SaveStatus::WriteFailed, "人格没有写进文件：" + error->reason};
    }
    LOG_INFO("默认人格已更新：" + std::to_string(persona.size()) + " 字节");
    return {SaveStatus::Saved, {}};
}
