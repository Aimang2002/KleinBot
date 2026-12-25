#ifndef TEXT_SPLIT_H
#define TEXT_SPLIT_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 一次回复最多发成几条
inline constexpr std::size_t kMaxReplyMessages = 4;

// 这次回复打算发成几条：每发完一条，都有一半可能就此说完。
// randomBits 须是均匀随机的 32 位；1 条 1/2、2 条 1/4、3 条 1/8……余下的都归到 maxMessages
std::size_t replyMessageCount(std::uint32_t randomBits,
                              std::size_t maxMessages = kMaxReplyMessages);

// 把一段回复合并成至多 messageCount 条（群聊路径），内容不删减：
// - 只在换行处断开，空行处优先；同等情况下让各条长短接近
// - 代码块、清单、表格不拆开；引出下文的一行（冒号结尾、标题）跟着下文走
// - 能断开的地方不够时，条数就少于 messageCount
// - 条内保留换行，丢弃空行（代码块内除外）
// - 单条超过 maxChars 按 UTF-8 字符硬切（协议上限兜底，只有这时会多于 messageCount）
std::vector<std::string> splitTextMessages(const std::string &text,
                                           std::size_t messageCount,
                                           std::size_t maxChars);

// 整段原样单发（私聊路径）：换行不做分条边界，仅超过 maxChars 时
// 按 UTF-8 字符硬切兜底（防协议截断到半个字符）；空文本返回空序列
std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars);

#endif // TEXT_SPLIT_H
