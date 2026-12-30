#ifndef CONTENT_BLOCK_H
#define CONTENT_BLOCK_H

#include <string>
#include <variant>

// 入站内容的一块，由平台边缘填
struct TextBlock
{
    std::string text;
};

struct ImageBlock
{
    std::string url;      // 下载入口，平台没给时为空
    bool sticker = false; // 按表情包形态发的图
    std::string summary;  // 平台给的一句摘要，可空
};

// 平台自带的表情，没有可下载的图
struct EmoteBlock
{
    std::string label;
};

// 没有正文也没有可下载内容的段：视频、语音、文件、卡片、合并转发等
struct AttachmentBlock
{
    std::string label; // 给人读的标签
};

using ContentBlock = std::variant<TextBlock, ImageBlock, EmoteBlock, AttachmentBlock>;

#endif // CONTENT_BLOCK_H
