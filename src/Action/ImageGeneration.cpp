#include "ImageGeneration.h"
#include "../Health/ServiceFailure.h"
#include "../Log/Log.h"

#include <utility>

ImageGeneration::ImageGeneration(Dock &dock, ImageAssetStore &personalAssets, EndpointProvider model,
                                 ImageAssetStore *sharedAssets)
    : dock(dock), personalAssets(personalAssets), model(std::move(model)), sharedAssets(sharedAssets)
{
}

ImageGenerationResult ImageGeneration::generate(const ImageGenerationRequest &request)
{
    using Status = ImageGenerationResult::Status;

    // 就绪检查跑在解析后的端点上：注册表形态（只填 model）不会被误报“未配置”
    const ModelEndpointOptions endpoint = currentEndpoint(model);
    const std::string notReady = modelEndpointReadinessText(endpoint, "生图", "models.drawing");
    if (!notReady.empty())
        return {Status::NotReady, notReady, std::nullopt};

    const ImageResponse image =
        dock.RequestDraw(endpoint, request.prompt, request.usage_label, request.conversation_id);
    if (image.cancelled)
        return {Status::Cancelled, {}, std::nullopt};
    if (image.code >= 400 || (image.image_base64.empty() && image.image_url.empty()))
    {
        LOG_WARNING("生图失败：" + service_failure::forLog(image.code, image.error_message));
        return {Status::Failed, "图片生成失败：" + service_failure::reasonFor(image.code), std::nullopt};
    }

    std::optional<ImageAsset> asset = save(request, image);
    if (!asset)
        return {Status::Failed, "图片已生成，但保存失败", std::nullopt};
    return {Status::Generated, {}, std::move(asset)};
}

std::optional<ImageAsset> ImageGeneration::save(const ImageGenerationRequest &request, const ImageResponse &image)
{
    const bool shared = request.shared_scope_id != 0 && sharedAssets != nullptr;
    ImageAssetStore &assets = shared ? *sharedAssets : personalAssets;
    const uint64_t owner = shared ? request.shared_scope_id : request.user_id;
    // 有的中转站只回 url，这时下载入库
    return image.image_base64.empty()
               ? assets.importFromUrl(owner, image.image_url, "generated", request.prompt, request.source_message_id)
               : assets.saveBase64(owner, image.image_base64, "generated", request.prompt,
                                   request.source_message_id);
}
