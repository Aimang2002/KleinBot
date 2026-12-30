#ifndef TEXT_SPLIT_H
#define TEXT_SPLIT_H

#include <cstddef>
#include <string>
#include <vector>

// 截断文字的唯一一份实现（#23）：切口永远在字符边界上，不留半个字
namespace utils
{
// pos 处这个字符占几个字节：不越过末尾，不合法的首字节按 1 算
std::size_t utf8CharLength(const std::string &text, std::size_t pos);

// 能放进 maxBytes 字节的完整字符一共占多少字节
std::size_t utf8PrefixByBytes(const std::string &text, std::size_t maxBytes);

// 前 maxChars 个字符一共占多少字节
std::size_t utf8PrefixByChars(const std::string &text, std::size_t maxChars);

// 超过 maxBytes 字节时截断并加“…”（“…”不算在 maxBytes 里）
std::string truncateUtf8(const std::string &text, std::size_t maxBytes);

// 超过 maxBytes 字节时只留放得下的整行；这样会丢掉一大半（有一行特别长）时改为按字符切
std::string truncateToWholeLines(const std::string &text, std::size_t maxBytes);
} // namespace utils

// 整段原样单发（私聊与群聊同一种发法）：换行与空行都不是分条边界，仅超过 maxChars 时
// 按 UTF-8 字符硬切兜底（防协议截断到半个字符）；空文本返回空序列
std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars);

#endif // TEXT_SPLIT_H
