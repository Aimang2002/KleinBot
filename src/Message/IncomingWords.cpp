#include "IncomingWords.h"

#include "../Application/InboundDescription.h"
#include "../Asset/ImageAssetStore.h"
#include "../Asset/ImagePlaceholder.h"

namespace
{
// 观察群聊那一步通常已经存过这张图，按消息编号找到就不再下载
std::optional<ImageAsset> keepInGroup(const InboundMessage &message, ImageAssetStore &groupImages)
{
    if (std::optional<ImageAsset> kept = groupImages.findBySourceMessage(message.group_id, message.message_id))
        return kept;
    return groupImages.importFromUrl(message.group_id, message.message_data_url, message.message_id);
}
} // namespace

IncomingWords readIncoming(const InboundMessage &message, ImageAssetStore &personalImages,
                           ImageAssetStore *groupImages)
{
    const bool inGroupLibrary = message.message_type == "group" && groupImages != nullptr;
    std::optional<ImageAsset> asset;
    if (!message.message_data_url.empty())
        asset = inGroupLibrary ? keepInGroup(message, *groupImages)
                               : personalImages.importFromUrl(message.user_id, message.message_data_url, 0);

    IncomingWords words;
    if (!asset)
    {
        words.text = describeForReply(message, {});
        return words;
    }
    words.text = describeForReply(message, formatImagePlaceholder(asset->asset_id, "inbound"));
    words.image = ChatImageContent{asset->asset_id, asset->mime_type.empty() ? "image/jpeg" : asset->mime_type,
                                   encodedImage(personalImages.readBase64(*asset))};
    if (!inGroupLibrary)
        words.personalAssetId = asset->asset_id;
    return words;
}
