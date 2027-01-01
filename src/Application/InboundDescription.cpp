#include "InboundDescription.h"

#include "NonTextLabels.h"

#include <vector>

namespace
{
// 没有文字时替对方写的几种说明，都以这几句开头
const char *const kBareMention = "（对方只是@了你，没有附带任何文字）";
const char *const kMentionWithout = "（对方@了你，没有文字，附带了：";
const char *const kNothingReadable = "（对方发来一条消息，里面没有能读出来的内容）";
const char *const kSentWithout = "（对方没有发文字，发来的是：";

// 有图但没取到时的标签；没有图、或已经取到（有占位符）时为空
std::string missingImageLabel(const InboundMessage &message, const std::string &imagePlaceholder)
{
    if (!imagePlaceholder.empty() || !carriesImage(message))
        return {};
    return message.image_is_sticker ? "[表情包，没取到内容]" : "[图片，没取到内容]";
}

// 没有文字也没有图片时，直说发来的是什么
std::string describeWithoutWords(const InboundMessage &message, const std::vector<std::string> &labels)
{
    if (message.message_type == "group") // 群里只有 @ 到她的消息会走到这里
        return labels.empty() ? kBareMention : kMentionWithout + joinLabels(labels) + "）";
    return labels.empty() ? kNothingReadable : kSentWithout + joinLabels(labels) + "）";
}
} // namespace

bool carriesImage(const InboundMessage &message)
{
    return !message.message_data_url.empty() || message.image_url_missing;
}

std::string describeForReply(const InboundMessage &message, const std::string &imagePlaceholder)
{
    std::string text = message.plain_text;
    if (!imagePlaceholder.empty())
        text += (text.empty() ? "" : "\n") + imagePlaceholder;

    // 有文字或图片时不提表情：这条路径一直如此，改了会动到正常的群聊请求
    std::vector<std::string> labels = nonTextLabels(message, /*includeFaces=*/text.empty());
    const std::string missingImage = missingImageLabel(message, imagePlaceholder);
    if (!missingImage.empty())
        labels.insert(labels.begin(), missingImage);

    if (text.empty())
        return describeWithoutWords(message, labels);
    appendLabels(text, labels);
    return text;
}

bool describesNoWords(const std::string &description)
{
    for (const std::string opening : {kBareMention, kMentionWithout, kNothingReadable, kSentWithout})
        if (description.compare(0, opening.size(), opening) == 0)
            return true;
    return false;
}

std::string describeForGroupBuffer(const InboundMessage &message, const std::string &imagePlaceholder)
{
    std::string text = message.plain_text;
    appendLabels(text, nonTextLabels(message, /*includeFaces=*/true));
    const std::string missingImage = missingImageLabel(message, imagePlaceholder);
    const std::string &image = imagePlaceholder.empty() ? missingImage : imagePlaceholder;
    if (!image.empty())
        appendLabels(text, {image});
    return text;
}
