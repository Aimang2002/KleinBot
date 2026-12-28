#ifndef THINKING_TEXT_H
#define THINKING_TEXT_H

#include <cstddef>
#include <string>

// 去掉模型写在正文开头的思考过程 <think>…</think>，再去掉开头的换行（两个适配器的聊天解析共用）。
// 只认开头：正文中间出现的 <think> 是她在说这个词。没有 </think> 时分不清哪里是思考、哪里是正文，原样留着
inline std::string withoutThinking(std::string content)
{
    const std::string openTag = "<think>";
    const std::string closeTag = "</think>";

    const std::size_t start = content.find_first_not_of(" \t\r\n");
    if (start != std::string::npos && content.compare(start, openTag.size(), openTag) == 0)
    {
        const std::size_t close = content.find(closeTag, start);
        if (close != std::string::npos)
            content.erase(0, close + closeTag.size());
    }
    content.erase(0, content.find_first_not_of('\n')); // 全是换行时清空
    return content;
}

#endif // THINKING_TEXT_H
