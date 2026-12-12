#ifndef OUTREACH_TYPES_H
#define OUTREACH_TYPES_H

#include <cstdint>
#include <string>
#include <vector>

// 主动消息出口的公共数据类型。这里只有“怎么发”的词汇：
// 谁在说（sourceId）、说的是什么（voice）、能不能合并、算不算限额。
// 具体是谁只出现在启动期注册处，出口不认识。

// 口吻决定 text 的语义：
//   System    text 就是最终要发出去的文字，出口原样发送
//   Persona   text 是给模型的提示词，由注入的 Outbox::Renderer 生成最终文字；
//             生成失败用 notice.fallbackText，兜底也为空则跳过本条
enum class OutreachVoice
{
    System,
    Persona
};

// 一个主动消息来源的声明。启动期注册，之后只读。
// 出口只按这些字段做通用决策，不解释来源的业务含义。
struct OutreachSource
{
    // 稳定字符串 id。只在边缘的注册处出现具体值，出口只拿它查声明。
    std::string id;
    OutreachVoice voice = OutreachVoice::System;
    // 同一 topic 在此秒数内只发一次；0 表示不做 topic 去重。
    // 去重键是 notice.topic（为空时退回 sourceId），由来源自己保证稳定与唯一。
    std::int64_t cooldownSeconds = 0;
    // 能否与同一轮其它可合并消息合成一条。Persona 口吻的消息一律不合并，
    // 即使这里写成 true（合并后的提示词语义不成立）。
    bool mergeable = false;
    // 是否计入全局每小时上限。准点消息通常为 false。
    bool rateLimited = true;
    // 发出时是否把正文写进日志文件（便于事后核对发过什么）。正文可能含不该落盘的
    // 内容（例如别人填写的文字），默认不写，只记编号、来源与主题；确认正文可以落盘的
    // 来源才打开。
    bool logText = false;
};

// 一次投递请求。post 只入队，不渲染、不发送。
struct OutreachNotice
{
    std::string sourceId;
    // 去重键。空表示用 sourceId；来源应使用稳定、可区分对象的值
    //（例如 "<source>:<subject>"）。
    std::string topic;
    // System：最终文字；Persona：给模型的提示词。
    std::string text;
    // Persona 生成失败时的兜底文字；为空表示失败就跳过本条并记日志。
    // System 口吻忽略此字段。
    std::string fallbackText;
};

// Persona 渲染请求：出口把“谁、哪个主题、什么提示词”交给注入的渲染函数。
// 用结构体而不是裸字符串，是为了以后加字段（例如对话上下文、收件人）时不改签名。
struct OutreachRenderRequest
{
    std::string sourceId;
    std::string topic;
    std::string prompt; // Persona 消息的 text：给模型的提示词
};

// 一条实际发出的消息的送达状态。新建记录为 Pending；
// 收到 DeliveryReceipt 后按平台答复更新。
enum class OutreachDeliveryStatus
{
    Pending,
    Sent,
    Failed,
    Unknown
};

// 一条消息的来源/主题。合并发送时一条消息可以承载多组来源与主题。
struct OutreachRecordOrigin
{
    std::string sourceId;
    std::string topic;
};

// 实际发出消息的留痕。内存环形缓冲，供以后接入她的对话上下文、
// 以及管理员引用回复时找回“这是谁问的”。不落库（本次不做持久化）。
struct OutreachRecord
{
    // 进程内自增序号，从 1 开始。
    // correlationId = "outreach-<启动时刻秒>-<序号>"：带启动标识，以后持久化也不会撞号。
    std::uint64_t sequence = 0;
    std::string correlationId;
    OutreachVoice voice = OutreachVoice::System;
    // 实际发出的文字：System 为原文；Persona 为渲染结果或兜底文字。
    std::string text;
    std::int64_t sentAt = 0;
    OutreachDeliveryStatus status = OutreachDeliveryStatus::Pending;
    // 平台返回的消息 ID 原样（任何形态都按字符串保存，不解释、不转换），
    // 未收到回执时为空。
    std::string messageIdRaw;
    // 这条消息承载的全部来源/主题（单条消息也有一项）。合并消息靠它保留每个主题的
    // 出处；记录上**不另设** sourceId/topic 单值字段，避免读取方只看第一条而漏掉其余。
    std::vector<OutreachRecordOrigin> origins;
};

#endif // OUTREACH_TYPES_H
