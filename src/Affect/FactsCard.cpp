#include "FactsCard.h"

#include "../Log/Log.h"
#include "../utils/Encoding.h"
#include "../utils/LocalDate.h"
#include "../utils/TextSplit.h"
#include "../utils/Utils.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

namespace affect
{
namespace
{
const char *const kWeekdays[] = {"星期日", "星期一", "星期二", "星期三",
                                 "星期四", "星期五", "星期六"};

} // namespace

std::string sceneFactsNote(std::time_t now)
{
    const std::tm local = localTimeOf(now);
    char clock[8];
    std::snprintf(clock, sizeof(clock), "%02d:%02d", local.tm_hour, local.tm_min);
    const int weekday = local.tm_wday >= 0 && local.tm_wday <= 6 ? local.tm_wday : 0;
    return "现在是 " + std::to_string(local.tm_year + 1900) + "年" +
           std::to_string(local.tm_mon + 1) + "月" + std::to_string(local.tm_mday) + "日 " +
           kWeekdays[weekday] + " " + clock + "。这一轮你能用的工具，就是提供给你的这些。";
}

std::string deployerFactsSection(const std::string &raw)
{
    const std::string facts = utils::trim(raw);
    if (facts.empty())
        return {};
    return "\n\n[关于你的事实] 由部署者填写，是真实情况：\n" + facts;
}

DeployerFacts::DeployerFacts(std::string path, std::size_t maxBytes)
    : filePath(std::move(path)), maxBytes(maxBytes)
{
}

std::string DeployerFacts::repaired(std::string content) const
{
    const bool valid = utils::isValidUtf8(content);
    if (!valid && !warnedEncoding.exchange(true)) // 每个群聊回合都会读，不必每轮刷日志
        LOG_WARNING("部署者文件不是 UTF-8，不合法的字节已换成替换符，请另存为 UTF-8：" + filePath);
    if (valid)
        warnedEncoding.store(false);
    return utils::toValidUtf8(std::move(content));
}

std::string DeployerFacts::read() const
{
    std::ifstream input(filePath, std::ios::binary);
    if (!input.is_open())
        return {};
    // 多读 1 字节：据此判断是否超长，并看清截断处是不是落在一个字符中间
    std::string content(maxBytes + 1, '\0');
    input.read(&content[0], static_cast<std::streamsize>(content.size()));
    content.resize(static_cast<std::size_t>(input.gcount()));
    if (content.size() <= maxBytes)
    {
        warnedSize.store(0);
        return repaired(std::move(content));
    }

    content.resize(utils::utf8PrefixByBytes(content, maxBytes));
    std::error_code error;
    const std::uintmax_t total = std::filesystem::file_size(filePath, error);
    // 同一大小只告警一次：每个群聊回合都会读它，超长不改就不必每轮刷日志
    const std::uintmax_t key = error ? static_cast<std::uintmax_t>(maxBytes + 1) : total;
    if (warnedSize.exchange(key) != key)
        LOG_WARNING("部署者文件超过 " + std::to_string(maxBytes) + " 字节" +
                    (error ? std::string() : "（" + std::to_string(total) + " 字节）") +
                    "，只取前 " + std::to_string(content.size()) + " 字节：" + filePath);
    return repaired(std::move(content));
}

FactsCard factsCardFor(bool affectEnabled, const DeployerFacts *facts, std::time_t now)
{
    FactsCard card;
    if (!affectEnabled || facts == nullptr)
        return card;
    card.systemSection = deployerFactsSection(facts->read());
    card.sceneNote = sceneFactsNote(now);
    return card;
}
} // namespace affect
