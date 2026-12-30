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

    const bool isGroup = ctx.message_type == "group";
    ImageGenerationRequest request;
    request.prompt = prompt;
    request.user_id = ctx.user_id;
    request.shared_scope_id = isGroup ? ctx.group_id : 0;
    request.conversation_id = isGroup ? conversationIdOf(ConversationKind::Multi, ctx.group_id)
                                      : conversationIdOf(ConversationKind::Direct, ctx.user_id);
    request.usage_label = "生图命令";

    const ImageGenerationResult result = images.generate(request);
    switch (result.status)
    {
    case ImageGenerationResult::Status::Generated:
        return {ImageMessage{ImageMessage::Source::LocalPath, result.asset->local_path}};
    case ImageGenerationResult::Status::NotReady:
        return {TextMessage{"生图功能还没有配置好，请联系管理员。"}};
    case ImageGenerationResult::Status::Cancelled:
        return {TextMessage{"正在停止运行，这张图没有生成。"}};
    case ImageGenerationResult::Status::Failed:
        break;
    }
    return {TextMessage{result.reason + "。"}};
}
