#ifndef NON_TEXT_LABELS_H
#define NON_TEXT_LABELS_H

/*
 * 入站消息里非文字段的文字描述（ADR-022 机制复用）：群缓冲（GroupContextService）与
 * @ 聊天路径（Message）共用同一份渲染，平台无关的内容块（ContentBlock）也用这套写法，
 * 新增段类型只改这里。
 *   - 表情：mface 的 summary（常自带方括号 "[狗头]"，去掉外层）与 face 的 "face:<id>"
 *     统一包成 "[表情 …]"；只有群缓冲需要（私聊/@ 路径历来不读表情摘要）
 *   - 附件：解码器给出的 attachment_labels（"[视频]"、"[文件 名]"、"[卡片 …]" …）原样
 * 图片不在这里：图片要入库拿 asset_id，占位符见 Asset/ImagePlaceholder.h。
 */
#include "../Port/ContentBlock.h"
#include "../Port/InboundMessage.h"

#include <string>
#include <variant>
#include <vector>

// 平台表情的标签，去掉自带的外层方括号再统一包起来；没有名字时为空
inline std::string emoteLabel(std::string name)
{
    if (name.size() >= 2 && name.front() == '[' && name.back() == ']')
        name = name.substr(1, name.size() - 2);
    return name.empty() ? std::string() : "[表情 " + name + "]";
}

inline std::vector<std::string> nonTextLabels(const InboundMessage &message, bool includeFaces)
{
    std::vector<std::string> labels;
    if (includeFaces)
    {
        for (const std::string &face : message.face_summaries)
        {
            const std::string label = emoteLabel(face);
            if (!label.empty())
                labels.push_back(label);
        }
    }
    for (const std::string &label : message.attachment_labels)
    {
        if (!label.empty())
            labels.push_back(label);
    }
    return labels;
}

// 空格连接
inline std::string joinLabels(const std::vector<std::string> &labels)
{
    std::string joined;
    for (const std::string &label : labels)
        joined += (joined.empty() ? "" : " ") + label;
    return joined;
}

// 逐个追加到文本后（文本为空时不留前导空格）
inline void appendLabels(std::string &text, const std::vector<std::string> &labels)
{
    for (const std::string &label : labels)
        text = text.empty() ? label : (text + " " + label);
}

// 一条消息的内容块按原来的先后写成一段文字，不是文字的块写成标签。
// 图片只留“有一张图”这件事：这里没有入库，拿不到 asset_id
inline std::string contentText(const std::vector<ContentBlock> &content)
{
    std::string text;
    for (const ContentBlock &block : content)
    {
        if (const auto *words = std::get_if<TextBlock>(&block))
            text += words->text;
        else if (const auto *image = std::get_if<ImageBlock>(&block))
            appendLabels(text, {image->sticker ? "[表情包]" : "[图片]"});
        else if (const auto *emote = std::get_if<EmoteBlock>(&block))
        {
            if (const std::string label = emoteLabel(emote->label); !label.empty())
                appendLabels(text, {label});
        }
        else if (const auto *attachment = std::get_if<AttachmentBlock>(&block))
        {
            if (!attachment->label.empty())
                appendLabels(text, {attachment->label});
        }
    }
    return text;
}

#endif // NON_TEXT_LABELS_H
