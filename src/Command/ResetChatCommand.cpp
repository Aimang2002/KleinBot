#include "ResetChatCommand.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <exception>

CommandResult ResetChatCommand::execute(const CommandContext &ctx)
{
    try
    {
        this->userSession.resetChat(ctx.user_id);
        return {TextMessage{"对话重置成功。"}};
    }
    catch (const std::exception &e)
    {
        LOG_ERROR(log_text::reasonOf(e));
        return {TextMessage{"重置对话失败！"}};
    }
}
