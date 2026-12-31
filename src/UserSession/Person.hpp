#ifndef PERSON_H
#define PERSON_H

// #include <iostream>
#include "../Port/TimestampedMessage.h"
#include <vector>
#include <string>
#include <optional>

// 用户类
struct Person
{
    // 历史对话
    std::vector<TimestampedMessage> user_chatHistory; // 用户聊天信息和时间戳

    // 上下文裁切锚点：当前请求窗口在 user_chatHistory 里的起始下标，之前的都已移出窗口。
    // 不能按“去掉过期消息之后的列表”算：那个列表会从头变短，下标就指错了。
    // 只有窗口超过高水位时才整体前移，两次移动之间头部逐字节稳定，
    // 供应商前缀缓存才能跨请求命中（见 UserSessionService::buildChatRequest）
    std::size_t history_anchor = 0;

    // 滚动摘要：锚点前移时被移出窗口的原文经杂务模型合并成的"早前对话摘要"，
    // 由 ChatService 前插进请求（见 Application/ContextDigest）。只在内存：
    // 用户 2026-11-08 决定不落库（落库需要给会话表加列，待议），重启即空。
    // #重置对话/#重置上下文/#人格还原 清空；#删除上条对话（撤回）不动
    std::string context_digest;

    // 启动后第一次用到时没能把之前的对话读回来，user_chatHistory 从空开始；它们还在库里
    bool history_unread = false;

    // 这个人自己设的人格（#设置人格）；空 = 没设过，跟随默认人格（DefaultPersona）。
    // 实际用哪份在装配请求时才定，所以改了默认人格，已经聊过的人下一次请求就用新的
    std::string custom_persona;

    // 用户手动选的模型（#切换模型）；空 = 没选过，跟随当前默认模型 chat.default_model
    // （用户定规 2026-11-15：默认模型改了老用户跟）。实际用哪个模型一律经
    // UserSessionService 解析（resolveModelName 是其中的默认选择规则）；手动选的模型
    // 后来从注册表删掉时，服务会清空它并回落当前默认模型。只在内存，重启即空
    std::optional<std::string> current_model;

    // 其他信息
};

#endif
