#include "GeneratePictureCommand.h"
#include "../utils/Utils.hpp"

#include <string>

bool GeneratePictureCommand::canHandle(const std::string &message)
{
    if (utils::check_command_exists(message, "#图片生成") || utils::check_command_exists(message, "#生成图片"))
    {
        return true;
    }
    return false;
}

CommandResult GeneratePictureCommand::execute(const CommandContext &ctx)
{
    std::string prompt = utils::CP_split(ctx.data.plain_text, "#生成图片");
    if (prompt.empty())
    {
        prompt = utils::CP_split(ctx.data.plain_text, "#图片生成");
    }
    if (prompt.empty())
    {
        return {TextMessage{"提示词为空！"}};
    }

    const std::string conversationId = ctx.message_type == "group"
                                           ? conversationIdOf(ConversationKind::Multi, ctx.group_id)
                                           : conversationIdOf(ConversationKind::Direct, ctx.user_id);
    auto response = dock.RequestDraw(currentEndpoint(model), prompt, "生图命令", conversationId);

    if (response.code >= 400)
    {
        return {TextMessage{"网络异常！"}};
    }
    return {ImageMessage{ImageMessage::Source::Base64, response.image_base64}};
}
