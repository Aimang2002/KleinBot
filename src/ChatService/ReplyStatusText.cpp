#include "ReplyStatusText.h"

std::string failureText(ReplyFailure failure)
{
    switch (failure)
    {
    case ReplyFailure::ModelNotRegistered:
        return "系统提示：当前模型未注册，请管理员检查 ModelsName.json。";
    case ReplyFailure::ToolRoundsExhausted:
        return "系统提示：处理超时，请重试。";
    case ReplyFailure::ModelServiceError:
        return "系统提示：模型服务暂时不可用，请稍后再试。";
    }
    return {};
}

std::string failureText(const ChatReply &reply)
{
    if (reply.status == ReplyStatus::NoContent)
        return "系统提示：模型无返回内容！";
    return reply.failure ? failureText(*reply.failure) : std::string();
}

std::string noticeText(ReplyNotice notice)
{
    switch (notice)
    {
    case ReplyNotice::Truncated:
        return "系统提示：模型已超出最大长度限制，回答可能不全。";
    case ReplyNotice::ContentFiltered:
        return "系统提示：模型返回内容被AI morality filter拦截...";
    }
    return {};
}
