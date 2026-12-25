#ifndef TEXT_SPLIT_H
#define TEXT_SPLIT_H

#include <cstddef>
#include <string>
#include <vector>

// 整段原样单发（私聊与群聊同一种发法）：换行与空行都不是分条边界，仅超过 maxChars 时
// 按 UTF-8 字符硬切兜底（防协议截断到半个字符）；空文本返回空序列
std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars);

#endif // TEXT_SPLIT_H
