#ifndef CHATREQUEST_H
#define CHATREQUEST_H

#include <memory>
#include <string>
#include <utility>
#include <vector>

// 单条工具调用请求（assistant 决定要调的工具）
struct ToolCallRequest
{
    std::string id;        // tool_call id，结果回传时配对用
    std::string name;      // 工具名
    std::string arguments; // JSON 字符串形式的参数
};

// 一张编码成文字的图，常有几 MB。同一轮里请求会整份复制（改几句再问、重说一次），图不跟着复制：
// 大家指着同一份，谁也不改，最后一个用完的释放
using EncodedImage = std::shared_ptr<const std::string>;

inline EncodedImage encodedImage(std::string base64)
{
    return std::make_shared<const std::string>(std::move(base64));
}

struct ChatImageContent
{
    std::string asset_id;
    std::string mime_type = "image/jpeg";
    EncodedImage base64_data; // 放进请求的一定有值（routeCurrentImage 挡掉没读到的）
};

struct ChatMessage
{
    std::string role; // "system"/"user"/"assistant"/"tool"
    std::string content;

    // role=="tool" 时填：把工具结果回传给模型
    std::string tool_call_id;

    // role=="assistant" 且模型要调工具时填：本条消息携带的工具调用
    std::vector<ToolCallRequest> tool_calls;

    // 仅存在于当前请求，不写入会话历史或数据库
    std::vector<ChatImageContent> images;
};

struct ChatRequest
{
    std::string system_prompt;
    std::vector<ChatMessage> history;

    // 可用工具的 schema 列表，每项是一个完整的 OpenAI tool 定义 JSON 字符串
    // 空 = 本次请求不带工具（行为与扩展前完全一致）
    std::vector<std::string> tools;

    // 超参数（可选）
    double temperature = 0.7;
    double frequency_penalty = 0.0;
    double presence_penalty = 0.0;
    int max_tokens = 0;

    // 本次 HTTP 请求的连接/总超时（毫秒）；0 = 适配器默认（CurlRequestControl 300 秒）。
    // 只给需要快速失败的后台调用（如 judge）用，不进请求体
    long timeout_ms = 0;

    // 用途标签：调用方自己起的短名字，只给用量统计分组用，不进请求体。空 = 没标
    std::string usage_label;

    // 会话标识：这次调用属于哪个会话，调用方给的不透明文字（见 Conversation.h），同样只随用量上报、
    // 不进请求体。空 = 不属于哪个会话，或分不清
    std::string conversation_id;
};

#endif // CHATREQUEST_H
