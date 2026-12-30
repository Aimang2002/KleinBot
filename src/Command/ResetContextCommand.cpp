#include "ResetContextCommand.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <exception>

CommandResult ResetContextCommand::execute(const CommandContext &ctx)
{
    try
    {
        if (!this->userSession.resetContext(ctx.user_id))
            return {TextMessage{"没清干净，有一部分旧内容还在。请稍后再发一次。"}};
        return {TextMessage{"上下文已彻底重置，对话、长期记忆与图片资源全部删除。"}};
    }
    catch (const std::exception &e)
    {
        LOG_ERROR(log_text::reasonOf(e));
        return {TextMessage{"重置上下文失败！"}};
    }
}
