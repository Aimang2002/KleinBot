#ifndef RECALL_CONTEXT_INJECTION_H
#define RECALL_CONTEXT_INJECTION_H

#include "../Port/ChatRequest.h"
#include <string>

// 前插到最后一条 user 消息，证据之后标明“当前用户问题”
bool attachRecallContext(ChatRequest &request, const std::string &evidence);
// 同上，但最后一条 user 消息不是提问（提问在更前面）时用：只放证据，不标
bool attachRecallAsBackground(ChatRequest &request, const std::string &evidence);

// 私聊滚动摘要（2026-11-08）：前插到窗口里最早的一条 user 消息，只改请求副本、不落库。
// 摘要只在窗口前移时才变，放在开头，两次前移之间每轮的请求都以上一轮的开头，缓存接得上；
// 每轮挂在最后一句上，发完就丢，下一轮就接不上。
// 只剩一条消息时和召回证据在同一条上：须在 attachRecallContext 之后调用，摘要块在前。摘要为空时不改动
bool attachDigestContext(ChatRequest &request, const std::string &digest);

// 在最后一条 user 消息尾部追加当轮临时注记（不落库）。
// 每轮变化的内容必须放在消息流尾部而不是 system：system 位于请求前缀
// 最前端，任何逐字变化都会作废整个前缀缓存，而尾部变化最多损失一条消息
bool appendContextNote(ChatRequest &request, const std::string &note);

// 将只用于本次模型请求的临时上下文（如群聊背景）附在最后一条 user 消息尾部。
// 调用方必须只操作请求副本：该内容不写会话历史/数据库，也不参与记忆召回与提取。
// 与 appendContextNote 的区别是不加“[系统注]”前缀，保持群背景的原始块格式。
bool appendTransientUserContext(ChatRequest &request, const std::string &context);

#endif
