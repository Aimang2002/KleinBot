#include "OneBotEventDecoder.h"

#include "../../Log/Log.h"
#include "../../utils/Encoding.h"
#include "../../utils/JsonRead.h"
#include "../../utils/Utils.hpp"
#include "../../../Library/nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <type_traits>
#include <utility>
#include <variant>

namespace
{
// 整段都是数字、且放得进 uint64 才算数
std::optional<std::uint64_t> parseUnsigned(const std::string &text)
{
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        return std::nullopt;
    try
    {
        return std::stoull(text);
    }
    catch (const std::exception &)
    {
        return std::nullopt;
    }
}

// OneBot 实现端（LLOneBot/NapCat 等 JS 系实现）会把数字字段字符串化（JS number
// 精度/序列化差异），标量字段统一宽容提取：期望形态直接取，字符串形态解析，
// 解析不了回退默认值——类型差异绝不允许丢整条事件/响应。
// 数字字符串只有 OneBot 这一侧要认，所以整数的提取留在这里，其余用 json_read
std::uint64_t uint64Field(const nlohmann::json &document, const char *key, std::uint64_t fallback)
{
    const nlohmann::json *value = json_read::member(document, key);
    if (value == nullptr)
        return fallback;
    if (value->is_number_unsigned())
        return value->get<std::uint64_t>();
    if (value->is_number_integer())
    {
        const std::int64_t signedValue = value->get<std::int64_t>();
        return signedValue >= 0 ? static_cast<std::uint64_t>(signedValue) : fallback;
    }
    if (value->is_number_float())
        return value->get<double>() >= 0 ? static_cast<std::uint64_t>(value->get<double>()) : fallback;
    if (value->is_string())
        return parseUnsigned(value->get<std::string>()).value_or(fallback);
    return fallback;
}

std::int64_t int64Field(const nlohmann::json &document, const char *key, std::int64_t fallback)
{
    const nlohmann::json *value = json_read::member(document, key);
    if (value != nullptr && value->is_string())
    {
        std::string text = value->get<std::string>();
        if (!text.empty() && text.find_first_not_of("-0123456789") == std::string::npos &&
            text.find('-', text.front() == '-' ? 1 : 0) == std::string::npos)
        {
            try
            {
                return std::stoll(text);
            }
            catch (const std::exception &)
            {
                return fallback;
            }
        }
    }
    return json_read::valueOr(document, key, fallback);
}

std::string keyNames(const nlohmann::json &object)
{
    std::string names;
    for (const auto &item : object.items())
        names += (names.empty() ? "" : ",") + item.key();
    return names;
}

ImageBlock imageBlock(const nlohmann::json &data)
{
    ImageBlock image;
    image.url = json_read::valueOr(data, "url", "");
    if (image.url.empty())
    {
        // 真机观察 2026-10-29：部分图片段不带 url，既入不了群库也瞥视不了，只能写明没取到
        //（Application/InboundDescription）。把该段有哪些字段名记下来，便于补解析
        LOG_WARNING("图片段没有 url 字段，无法入库（data 字段：" + keyNames(data) + "）");
    }
    // 表情包形态（2026-10-30 核对 LLOneBot 源码 incoming.ts + 线上 2983 条 image 段）：
    // LLOneBot 发 {file, subType, url, file_size}——驼峰 subType、无 summary；
    // NapCat 发 sub_type + summary。两种键名都认，数字或字符串都认。值是 QQ NT 的
    // picSubType 原样透传：0 普通图/截图，1 表情包，7 贴图（联想表情），13 热搜图，
    // 11 未见文档——非零一律视为"以表情包形式发送"
    image.summary = json_read::valueOr(data, "summary", "");
    const std::int64_t subType = int64Field(data, "subType", int64Field(data, "sub_type", 0));
    image.sticker = subType != 0 || !image.summary.empty();
    return image;
}

// 大图常以文件形式发（真机见过 38MB 的 png）：留文件名让她知道那是什么
std::string fileLabel(const nlohmann::json &data)
{
    const std::string name = json_read::valueOr(data, "file", "");
    return name.empty() ? "[文件]" : "[文件 " + name + "]";
}

// 分享卡片/小程序：data.data 是一段 JSON 字符串，prompt 是卡片的一句话标题
std::string cardLabel(const nlohmann::json &data)
{
    const std::string inner = json_read::valueOr(data, "data", "");
    const nlohmann::json card = nlohmann::json::parse(inner, nullptr, false);
    const std::string prompt = json_read::valueOr(card, "prompt", "");
    return prompt.empty() ? "[卡片]" : "[卡片 " + prompt + "]";
}

// 商城表情：只取文字摘要（如 "[狗头]"），不下载；没有名字的也要留个标签
std::string marketFaceLabel(const nlohmann::json &data)
{
    const std::string summary = json_read::valueOr(data, "summary", "");
    return summary.empty() ? "[商城表情]" : summary;
}

// 系统小黄脸：id 数字或字符串；没有可用的 id 就当没有这一段
std::optional<ContentBlock> faceBlock(const nlohmann::json &data)
{
    const nlohmann::json *id = json_read::member(data, "id");
    if (id != nullptr && id->is_string() && !id->get<std::string>().empty())
        return EmoteBlock{"face:" + id->get<std::string>()};
    if (id != nullptr && id->is_number_integer())
        return EmoteBlock{"face:" + std::to_string(id->get<std::int64_t>())};
    return std::nullopt;
}

// 每种段认什么、标签怎么写，只在这里；不是内容的段（@、引用）和不认识的段返回 nullopt
std::optional<ContentBlock> contentBlock(const std::string &type, const nlohmann::json &data)
{
    if (type == "text")
        return TextBlock{json_read::valueOr(data, "text", "")};
    if (type == "image")
        return imageBlock(data);
    if (type == "mface")
        return EmoteBlock{marketFaceLabel(data)};
    if (type == "face")
        return faceBlock(data);
    if (type == "video")
        return AttachmentBlock{"[视频]"};
    if (type == "record")
        return AttachmentBlock{"[语音]"};
    if (type == "file")
        return AttachmentBlock{fileLabel(data)};
    if (type == "json")
        return AttachmentBlock{cardLabel(data)};
    if (type == "forward")
        return AttachmentBlock{"[合并转发]"};
    if (type == "markdown" || type == "keyboard")
        return AttachmentBlock{"[卡片]"};
    return std::nullopt;
}

// 引用回复段：被引用消息 ID 双形态（数字/字符串），供观察通道还原回复链
void readReply(const nlohmann::json &data, InboundMessage &message)
{
    const nlohmann::json *quoted = json_read::member(data, "id");
    if (quoted == nullptr)
        return;
    if (quoted->is_number_integer())
        message.reply_to_message_id = quoted->get<std::int64_t>();
    else if (quoted->is_string())
        message.reply_to_message_id_raw = quoted->get<std::string>();
}

// qq 可能是数字或字符串；"all"（@全体成员）是广播不是点名，不记录。
// 读不出号码时只跳过这个 @，不让整个事件解析失败
void readMention(const nlohmann::json &data, InboundMessage &message)
{
    const nlohmann::json *qq = json_read::member(data, "qq");
    if (qq == nullptr)
        return;
    if (qq->is_number_unsigned())
        message.mentioned_ids.push_back(qq->get<std::uint64_t>());
    else if (qq->is_string())
    {
        if (const auto number = parseUnsigned(qq->get<std::string>()))
            message.mentioned_ids.push_back(*number);
    }
}

// 中间没有别的内容块隔开的文字（例如 @ 两边的）合成一块
void appendBlock(std::vector<ContentBlock> &content, ContentBlock block)
{
    const auto *text = std::get_if<TextBlock>(&block);
    auto *previous = content.empty() ? nullptr : std::get_if<TextBlock>(&content.back());
    if (text != nullptr && previous != nullptr)
        previous->text += text->text;
    else
        content.push_back(std::move(block));
}

bool isNotSpace(unsigned char character)
{
    return std::isspace(character) == 0;
}

void trimStart(std::string &text)
{
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), isNotSpace));
}

void trimEnd(std::string &text)
{
    text.erase(std::find_if(text.rbegin(), text.rend(), isNotSpace).base(), text.end());
}

// 从一头往里去空白，直到碰到有字的文字块：开头的空白可能分在被图片隔开的几块里
template <typename Iterator>
void trimTextFrom(Iterator block, Iterator end, void (*trim)(std::string &))
{
    for (; block != end; ++block)
    {
        auto *text = std::get_if<TextBlock>(&*block);
        if (text == nullptr)
            continue;
        trim(text->text);
        if (!text->text.empty())
            return;
    }
}

bool isEmptyText(const ContentBlock &block)
{
    const auto *text = std::get_if<TextBlock>(&block);
    return text != nullptr && text->text.empty();
}

// at 段独立于 text 段，"@bot 命令" 的文本段会残留首尾空白；命令匹配与参数提取都以
// plain_text 为准，不去掉的话群聊里带 @ 的命令永远差一个空格匹配不上。
// 只去整条消息的首尾，夹在中间的空白是正文的一部分
void trimMessageText(std::vector<ContentBlock> &content)
{
    trimTextFrom(content.begin(), content.end(), trimStart);
    trimTextFrom(content.rbegin(), content.rend(), trimEnd);
    content.erase(std::remove_if(content.begin(), content.end(), isEmptyText), content.end());
}

// 按种类分开放的旧字段全部由 content 得出，两边不会对不上；图片只有一个位置，留最后一张
void fillFieldsFromContent(InboundMessage &message)
{
    for (const ContentBlock &block : message.content)
    {
        std::visit([&message](const auto &concrete) {
            using Block = std::decay_t<decltype(concrete)>;
            if constexpr (std::is_same_v<Block, TextBlock>)
                message.plain_text += concrete.text;
            else if constexpr (std::is_same_v<Block, ImageBlock>)
            {
                message.message_data_url = concrete.url;
                message.image_url_missing = concrete.url.empty();
                message.image_is_sticker = concrete.sticker;
                message.image_summary = concrete.summary;
            }
            else if constexpr (std::is_same_v<Block, EmoteBlock>)
                message.face_summaries.push_back(concrete.label);
            else if constexpr (std::is_same_v<Block, AttachmentBlock>)
                message.attachment_labels.push_back(concrete.label);
            else
                static_assert(!sizeof(Block *), "Unhandled ContentBlock alternative");
        }, block);
    }
}

void readSegments(const nlohmann::json &segments, InboundMessage &message)
{
    for (const auto &segment : segments)
    {
        const nlohmann::json *data = json_read::member(segment, "data");
        if (data == nullptr || !data->is_object())
            continue;
        const std::string type = json_read::valueOr(segment, "type", "");
        if (type == "reply")
            readReply(*data, message);
        else if (type == "at")
            readMention(*data, message);
        else if (auto block = contentBlock(type, *data))
            appendBlock(message.content, std::move(*block));
    }
    trimMessageText(message.content);
    fillFieldsFromContent(message);
}

// 诊断（2026-10-30）：整条消息解析后什么都没留下（无文字、无图片 url、无表情摘要、
// 无附件标签）时，记下各段的类型与字段名——真机见过 @ 带附件却只剩 "[图片]" 的消息，
// 要靠这条告警才知道是什么段
void warnIfNothingReadable(const nlohmann::json &segments, const InboundMessage &message)
{
    if (!message.plain_text.empty() || !message.message_data_url.empty() ||
        !message.face_summaries.empty() || !message.attachment_labels.empty())
        return;
    std::string shape;
    for (const auto &segment : segments)
    {
        const std::string type = json_read::valueOr(segment, "type", "?");
        if (type == "at" || type == "reply")
            continue;
        const nlohmann::json *data = json_read::member(segment, "data");
        const std::string keys = data != nullptr && data->is_object() ? keyNames(*data) : "";
        shape += (shape.empty() ? "" : " ") + type + "{" + keys + "}";
    }
    if (!shape.empty())
        LOG_WARNING("入站消息没有可识别内容，段形态：" + shape);
}
}

std::optional<InboundMessage> OneBotEventDecoder::decode(const std::string &payload) const
{
    const nlohmann::json document = nlohmann::json::parse(utils::toValidUtf8(payload));
    if (!document.is_object() || !document.contains("post_type"))
    {
        return std::nullopt;
    }

    const std::string postType = json_read::valueOr(document, "post_type", "");
    if (postType.empty() || postType == "meta_event")
    {
        return std::nullopt;
    }

    InboundMessage message;
    message.payload_size_bytes = payload.size();
    message.user_id = uint64Field(document, "user_id", 0);
    if (document.contains("sender") && document["sender"].is_object())
    {
        const auto &sender = document["sender"];
        message.nickname = json_read::valueOr(sender, "nickname", "");
        message.card = json_read::valueOr(sender, "card", "");
    }

    message.group_id = uint64Field(document, "group_id", 0);
    message.message_type = json_read::valueOr(document, "message_type", "");
    message.post_type = postType;
    message.raw_message = json_read::valueOr(document, "raw_message", "");

    // notice/request 事件：通用字段之上补齐事件专属字段后直接返回
    if (postType == "notice")
    {
        message.notice_type = json_read::valueOr(document, "notice_type", "");
        message.sub_type = json_read::valueOr(document, "sub_type", "");
        message.target_id = uint64Field(document, "target_id", 0);
        message.operator_id = uint64Field(document, "operator_id", 0);
        message.message_timestamp = int64Field(document, "time", 0);
        return message;
    }
    if (postType == "request")
    {
        message.request_type = json_read::valueOr(document, "request_type", "");
        message.comment = json_read::valueOr(document, "comment", "");
        message.flag = json_read::valueOr(document, "flag", "");
        message.message_timestamp = int64Field(document, "time", 0);
        return message;
    }

    const nlohmann::json *segments = json_read::member(document, "message");
    if (segments != nullptr && segments->is_array())
        readSegments(*segments, message);

    // message_id 双形态：数字直接取；字符串（NapCat 新版形态）存 raw 供 reply 段回填。
    // 注意不能先 value("message_id", 0LL)——字符串形态会让 value() 抛类型异常丢掉整个事件
    if (document.contains("message_id"))
    {
        if (document["message_id"].is_number_integer())
        {
            message.message_id = document["message_id"].get<std::int64_t>();
        }
        else if (document["message_id"].is_string())
        {
            message.message_id_raw = document["message_id"].get<std::string>();
        }
    }
    if (postType == "message" && message.message_id == 0 && message.message_id_raw.empty())
    {
        // 引用回复依赖此字段；缺失只降级（仅@），但要留痕帮助定位实现端事件差异
        LOG_WARNING("入站消息事件缺少 message_id（事件字段：" + keyNames(document) +
                    "），回应将降级为仅@不引用");
    }
    message.message_timestamp = int64Field(document, "time", 0);
    if (postType == "message" && segments != nullptr && segments->is_array())
        warnIfNothingReadable(*segments, message);
    return message;
}

std::optional<OneBotApiResult> OneBotEventDecoder::decodeResponse(const std::string &payload) const
{
    const nlohmann::json document = nlohmann::json::parse(utils::toValidUtf8(payload));
    if (!document.is_object() || document.contains("post_type") || !document.contains("echo"))
    {
        return std::nullopt;
    }

    OneBotApiResult result;
    // echo 实现端可能回传字符串形态（JS number 精度保护），解析回数字才能兑现调用方
    result.echo = int64Field(document, "echo", 0);
    result.status = json_read::valueOr(document, "status", "");
    result.retcode = int64Field(document, "retcode", 0);
    if (document.contains("data"))
    {
        result.data = document["data"];
    }
    return result;
}
