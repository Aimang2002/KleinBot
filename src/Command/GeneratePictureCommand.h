#ifndef GENERATEPICTURECOMMAND_H
#define GENERATEPICTURECOMMAND_H

/*
 *  生成图片命令
 */
#include <string>
#include <utility>
#include "Command.h"
#include "../Action/ImageGeneration.h"
#include "../Port/Conversation.h"

class GeneratePictureCommand : public Command
{
public:
    // conversationIdOf 只用来给用量统计标明是哪个会话
    explicit GeneratePictureCommand(ImageGeneration &images, ConversationIdOf conversationIdOf = noConversationId)
        : images(images), conversationIdOf(std::move(conversationIdOf)) {}
    bool canHandle(const std::string &message) override;
    CommandResult execute(const CommandContext &ctx) override;
    std::string help() const override { return "根据提示词，使用大模型生成图片。"; }

private:
    ImageGeneration &images;
    ConversationIdOf conversationIdOf;
};

#endif // GENERATEPICTURECOMMAND_H