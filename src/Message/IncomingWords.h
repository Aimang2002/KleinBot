#ifndef INCOMING_WORDS_H
#define INCOMING_WORDS_H

/*
 * 入站整理：对方发来的这条消息是什么。图片入库，整条写成一句给模型看的话。
 * 只看消息本身，不管是谁、在什么场合、接下来怎么回。
 */
#include "../Port/ChatRequest.h"
#include "../Port/InboundMessage.h"

#include <optional>
#include <string>

class ImageAssetStore;

struct IncomingWords
{
    std::string text;                      // 整条消息写成的一句（describeForReply），不会为空
    std::optional<ChatImageContent> image; // 没有图、或图没取到时为空
    std::string personalAssetId;           // 图存进了发送者个人库时的编号；存进群库的不算，它不挂到会话消息上
};

// 图片存进哪个库：群里有群库就进群库（24 小时，群里谁都能引用，ADR-019），其余进发送者的个人库。
// groupImages 可空 = 没有群库
IncomingWords readIncoming(const InboundMessage &message, ImageAssetStore &personalImages,
                           ImageAssetStore *groupImages);

#endif // INCOMING_WORDS_H
