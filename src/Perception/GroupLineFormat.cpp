#include "GroupLineFormat.h"

#include "../utils/LocalDate.h"
#include "../utils/TextSplit.h"
#include "../utils/TextTokenize.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <utility>

namespace
{
constexpr std::size_t kQuoteCodepoints = 12;     // 引语长度（码点）
constexpr std::size_t kSingleMessageTokenLimit = 1000; // 超长单条截断门槛
constexpr std::size_t kTruncateHeadChars = 120;        // 截断保头长度（字符，句读收尾）
const char *const kImageMarker = "[image asset_id="; // 图片占位符开头（Asset/ImagePlaceholder.h）

bool startsWith(const std::string &text, const std::string &prefix)
{
    return text.compare(0, prefix.size(), prefix) == 0;
}

// 图片占位符是否以表情包形式发送（标记在描述 " | " 之前）
bool isStickerPlaceholder(const std::string &placeholder)
{
    const std::string head = placeholder.substr(0, placeholder.find(" | "));
    return head.find(" sticker") != std::string::npos;
}

// 一个非文字标签（图片占位符、群缓冲里的 [视频] [表情 …] 等）的短词；不认识的返回空指针
const char *labelWord(const std::string &label)
{
    if (startsWith(label, kImageMarker))
        return isStickerPlaceholder(label) ? "一张表情包" : "一张图片";
    static const std::pair<const char *, const char *> kWords[] = {
        {"[图片", "一张图片"},        {"[表情包", "一张表情包"},  {"[表情", "一个表情"},
        {"[语音]", "一段语音"},       {"[视频]", "一段视频"},     {"[音乐]", "一首歌"},
        {"[文件", "一个文件"},        {"[卡片", "一张卡片"},      {"[合并转发]", "一条合并转发"},
        {"[非文本消息]", "一条非文字消息"},
    };
    for (const auto &[prefix, word] : kWords)
        if (startsWith(label, prefix))
            return word;
    return nullptr;
}

// 整条只有方括号标签（中间可有空白）且第一个认得：返回它的短词，后面还有别的标签时加“等”；
// 含任何正文或第一个标签不认得时返回空串（按文字引用）
std::string nonTextWord(const std::string &text)
{
    std::string first;
    std::size_t labels = 0;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const unsigned char byte = static_cast<unsigned char>(text[pos]);
        if (byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t')
        {
            ++pos;
            continue;
        }
        if (byte != '[')
            return {};
        const std::size_t close = text.find(']', pos);
        if (close == std::string::npos)
            return {};
        if (labels == 0)
            first = text.substr(pos, close - pos + 1);
        ++labels;
        pos = close + 1;
    }
    if (labels == 0)
        return {};
    const char *word = labelWord(first);
    if (word == nullptr)
        return {};
    return std::string(word) + (labels > 1 ? "等" : "");
}

// 从 open 处的“[”起，配对的“]”之后的位置；配不上时退回第一个“]”，一个都没有时返回 npos
std::size_t labelEnd(const std::string &text, std::size_t open)
{
    std::size_t depth = 0;
    for (std::size_t pos = open; pos < text.size(); ++pos)
    {
        if (text[pos] == '[')
            ++depth;
        else if (text[pos] == ']' && --depth == 0)
            return pos + 1;
    }
    const std::size_t close = text.find(']', open);
    return close == std::string::npos ? close : close + 1;
}

// 超长单条的口语保头截断：留头部并退到最近的句读收尾，保住原话的语气与
// 开口方向（整条换成占位符会让模型对着"省略"说话，输出跟着变公文腔）
std::string truncateColloquial(const std::string &text, std::size_t maxChars)
{
    std::size_t pos = 0;
    std::size_t chars = 0;
    std::size_t lastStop = 0; // 最近一个句读之后的位置（限后半段，防开头一个逗号就断）
    while (pos < text.size() && chars < maxChars)
    {
        const std::size_t len = utils::utf8CharLength(text, pos);
        chars += 1;
        const std::string ch = text.substr(pos, len);
        if (chars >= maxChars / 2 &&
            (ch == "。" || ch == "！" || ch == "？" || ch == "!" || ch == "?" ||
             ch == "…" || ch == "；" || ch == ";" || ch == "，" || ch == "," ||
             ch == "～" || ch == "~" || ch == "\n"))
            lastStop = pos + len;
        pos += len;
    }
    if (pos >= text.size())
        return text;
    const std::size_t cut = (lastStop > 0) ? lastStop : pos;
    return text.substr(0, cut) + "……（后文略）";
}

// 发言人：她自己写“（你）”，部署者由 bot.manager_id 认出（ADR-032），只是告诉她这一行是谁说的
std::string speakerOf(const BotIdentity &bot, const GroupMessageRecord &record)
{
    if (record.isSelf)
        return bot.name + "（你）";
    const bool deployer = bot.managerId != 0 && record.userId == bot.managerId;
    return record.nickname + (deployer ? "（部署者）" : "");
}
} // namespace

std::string replyQuoteOf(const std::string &text)
{
    const std::string trimmed = utils::trim(text);
    const std::string word = nonTextWord(trimmed);
    if (!word.empty())
        return word;

    // 引语正文：图片占位符换成 [图片] / [表情包]（不抄 asset_id），空白折成一个空格；
    // 只取到第 kQuoteCodepoints + 1 个码点为止（多出的那一个用来判断要不要加“…”）
    std::vector<std::string> codepoints;
    const auto append = [&codepoints](const std::string &piece)
    {
        for (std::size_t at = 0; at < piece.size() && codepoints.size() <= kQuoteCodepoints;)
        {
            const std::size_t length = utils::utf8CharLength(piece, at);
            codepoints.push_back(piece.substr(at, length));
            at += length;
        }
    };
    const std::string marker = kImageMarker;
    std::size_t pos = 0;
    while (pos < trimmed.size() && codepoints.size() <= kQuoteCodepoints)
    {
        if (trimmed.compare(pos, marker.size(), marker) == 0)
        {
            const std::size_t close = trimmed.find(']', pos);
            if (close != std::string::npos)
            {
                append(isStickerPlaceholder(trimmed.substr(pos, close - pos + 1)) ? "[表情包]"
                                                                                 : "[图片]");
                pos = close + 1;
                continue;
            }
        }
        const unsigned char byte = static_cast<unsigned char>(trimmed[pos]);
        if (byte == ' ' || byte == '\n' || byte == '\r' || byte == '\t')
        {
            if (codepoints.empty() || codepoints.back() != " ")
                codepoints.push_back(" ");
            ++pos;
            continue;
        }
        const std::size_t length = utils::utf8CharLength(trimmed, pos);
        codepoints.push_back(trimmed.substr(pos, length));
        pos += length;
    }

    const bool longer = codepoints.size() > kQuoteCodepoints;
    if (longer)
        codepoints.resize(kQuoteCodepoints);
    while (longer && !codepoints.empty() && codepoints.back() == " ")
        codepoints.pop_back();
    std::string quote;
    for (const std::string &codepoint : codepoints)
        quote += codepoint;
    return "「" + quote + (longer ? "…" : "") + "」";
}

std::string wordsBesideLabels(const std::string &text)
{
    std::string words;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const std::size_t end = text[pos] == '[' ? labelEnd(text, pos) : std::string::npos;
        const std::string label = end == std::string::npos ? std::string() : text.substr(pos, end - pos);
        if (!label.empty() && (labelWord(label) != nullptr || startsWith(label, "[@")))
            pos = end;
        else
            words += text[pos++];
    }
    return words;
}

bool hasWordsBesideLabels(const std::string &text)
{
    return wordsBesideLabels(text).find_first_not_of(" \n\r\t") != std::string::npos;
}

GroupReplyIndex::GroupReplyIndex(const std::vector<GroupMessageRecord> &records)
{
    for (const GroupMessageRecord &record : records)
    {
        if (record.messageId.empty())
            continue; // 她刚发出、回执还没回填 message_id 的自消息
        targets[record.messageId] = Target{record.isSelf, record.nickname, replyQuoteOf(record.text)};
    }
}

const GroupReplyIndex::Target *GroupReplyIndex::find(const std::string &messageId) const
{
    if (messageId.empty())
        return nullptr;
    const auto found = targets.find(messageId);
    return found != targets.end() ? &found->second : nullptr;
}

std::string groupClock(std::int64_t timestamp)
{
    const std::tm local = localTimeOf(static_cast<std::time_t>(timestamp));
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d", local.tm_hour, local.tm_min);
    return buffer;
}

std::string formatGroupLine(const BotIdentity &bot, const GroupMessageRecord &record,
                            const GroupReplyIndex &replies)
{
    std::string line = "[" + groupClock(record.timestamp) + "] " + speakerOf(bot, record);
    if (!record.replyToMessageId.empty())
    {
        if (const GroupReplyIndex::Target *target = replies.find(record.replyToMessageId))
        {
            const std::string who =
                target->isSelf ? std::string("你")
                               : (!target->nickname.empty() ? target->nickname : std::string("群友"));
            line += "（回复 " + who + "：" + target->quote + "）";
        }
        else
        {
            line += "（回复了一条更早的消息）";
        }
    }
    line += ": " + record.text;
    return line;
}

std::string shortenLongText(const std::string &text)
{
    return utils::estimateTokens(text) > kSingleMessageTokenLimit ? truncateColloquial(text, kTruncateHeadChars) : text;
}

GroupImageCaptions groupImageCaptionsOf(const BotIdentity &bot, const GroupMessageRecord &record)
{
    const std::string marker = kImageMarker;
    const std::string separator = " | ";
    GroupImageCaptions result;
    std::string captions;
    for (std::size_t begin = record.text.find(marker); begin != std::string::npos;
         begin = record.text.find(marker, begin + marker.size()))
    {
        const std::size_t close = record.text.find(']', begin);
        const std::size_t split = record.text.find(separator, begin);
        if (close == std::string::npos || split == std::string::npos || split > close)
            continue;
        const std::size_t from = split + separator.size();
        captions += (result.count == 0 ? "" : "；") + record.text.substr(from, close - from);
        ++result.count;
    }
    if (result.count > 0)
        result.lateNote = "（前面 " + groupClock(record.timestamp) + " " + speakerOf(bot, record) + "发的图：" +
                          captions + "）";
    return result;
}
