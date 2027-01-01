#ifndef INBOUND_DESCRIPTION_H
#define INBOUND_DESCRIPTION_H

/*
 * 收到的一条消息写成给模型看的文字（#29）：有什么、哪部分没取到、私聊还是被 @，如实写，
 * 不替没取到的内容编说法。对话路径（Message）与群缓冲（GroupContextService）用同一份规则。
 *
 * imagePlaceholder：图片入库后的占位符（Asset/ImagePlaceholder.h），没取到时传空串。
 */
#include "../Port/InboundMessage.h"

#include <string>

// 消息里有图，不管取没取到
bool carriesImage(const InboundMessage &message);

// 对话里她要回应的那句，会写进会话历史
std::string describeForReply(const InboundMessage &message, const std::string &imagePlaceholder);

// describeForReply 写成的这句，是不是整句都是我们写的说明（对方没有打字）。
// 有文字时附在后面的标签不归这里管，见 wordsBesideLabels（Perception/GroupLineFormat.h）
bool describesNoWords(const std::string &description);

// 群缓冲里的一行；什么都没有时为空，由调用方决定怎么记
std::string describeForGroupBuffer(const InboundMessage &message, const std::string &imagePlaceholder);

#endif // INBOUND_DESCRIPTION_H
