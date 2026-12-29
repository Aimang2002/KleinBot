#ifndef LLMPORT_H
#define LLMPORT_H

#include <iostream>
#include <string>
#include "../ModelRegistry/ChatModel.h"
#include "ChatResponse.h"
#include "VisionResponse.h"
#include "ImageResponse.h"
#include "ChatRequest.h"

/*
 * 模型适配器的约定。每个适配器都照这一套返回，调用方不必知道背后是哪一家。
 *
 * 调用方先看 cancelled，再看 code：
 * - 取消（程序停止）：cancelled 为真，其余字段都不用看。不算失败，不上报。
 * - 成功：code 为 200。content 仍可能是空的：只有工具调用、被内容过滤、响应体一个字节也没有，
 *   以及看图、生图没给结果时。
 * - 供应商报错：code 是它给的 HTTP 状态码，error_message 是它写的原因（error.message），没写就为空；
 *   返回里读不出错误（不是 JSON，或聊天的返回里连 error 也没有）时是下面 502 的那两句。
 *   例外：HTTP 200 的返回里带着错误对象时，code 仍是 200，error_message 有值，content 为空。
 * - 本地判定的失败：error_message 是固定的一句话，不带供应商返回的文字。
 *     500  没填地址或密钥，请求没发
 *     502  HTTP 200，但返回的不是 JSON 对象，或聊天的返回里没有回复（见 ModelApiCaller/ResponseBody.h）
 *     503  没连上、中途断开、只收到半截
 *     504  超时
 *     -1   这一家不支持这种调用（如 Anthropic 不能生图）
 *   供应商也可能自己返回 500 / 502 / 503 / 504，那时 code 相同，error_message 是它写的。
 *
 * 重试：只有请求还没送到对方的失败才在适配器里重试，规则见 ModelApiCaller/ModelHttp.h；
 * 429、5xx 与超时都不重试，换不换模型由调用方决定。
 *
 * finish_reason：聊天里调用方会判断的三个值各家统一，"tool_calls"（要调用工具）、"length"（长度到顶被截断）、
 * "content_filter"（被拦下）；其余的值照供应商原样给出，正常结束可能是 "stop"，也可能是 "end_turn"。
 * 看图的 finish_reason 没有调用方判断，不统一。
 *
 * 用量：input_tokens 是这次输入的总量（含命中提示词缓存的部分），cached_input_tokens 是其中命中缓存的
 * 那一部分，供应商没给就是 0。各家写法不同，由适配器换算成这一种（ModelApiCaller/TokenUsage.h）：
 * Anthropic 原始的 input_tokens 不含读写缓存的部分，这里给出的是加上之后的总量；DeepSeek 走 OpenAI 协议时
 * 同一个命中量会写在两个字段里，只取一个，不相加。生图没有命中量。
 *
 * 聊天的 content 已去掉开头的 <think>…</think>（ModelApiCaller/ThinkingText.h），看图的不去。
 * 看图只收 base64，图片格式由适配器按文件头认（ModelApiCaller/ImageMimeType.h）。
 */
class LLMPort
{
public:
    virtual ChatResponse request_chat(const ChatModel &model, const std::string &model_name, const ChatRequest &request) = 0;
    virtual VisionResponse request_vision(const ChatModel &model, const std::string &model_name, const std::string &prompt, const std::string &base64) = 0;
    virtual ImageResponse request_image(const ChatModel &model, const std::string &model_name, const std::string &prompt) = 0;
    virtual ~LLMPort() = default;
};

#endif // LLMPORT_H