#ifndef IMAGE_GENERATION_H
#define IMAGE_GENERATION_H

#include "../Asset/ImageAssetStore.h"
#include "../ModelApiCaller/Dock.hpp"
#include "../ModelApiCaller/ModelEndpointOptions.h"

#include <cstdint>
#include <optional>
#include <string>

struct ImageGenerationRequest
{
    std::string prompt;
    uint64_t user_id = 0;
    uint64_t shared_scope_id = 0;  // 同 ToolContext::shared_scope_id：非 0 时存共享库，否则存个人库
    int64_t source_message_id = 0; // 是哪句话要的图；没有为 0
    std::string conversation_id;   // 这两个只给用量统计
    std::string usage_label;
};

struct ImageGenerationResult
{
    enum class Status
    {
        Generated, // 图在 asset 里，已入库
        NotReady,  // 生图模型没配好；reason 是写给模型看的说明
        Failed,    // reason 是固定的一句，可以给聊天里的人看，句末不带标点
        Cancelled, // 程序正在停止
    };
    Status status = Status::Failed;
    std::string reason;
    std::optional<ImageAsset> asset;
};

// 生成一张图并入库。#生成图片 命令和 generate_image 工具共用，两边只管把结果说成什么
class ImageGeneration
{
public:
    // model 每次生成时取一次（热重载即时生效）；sharedAssets 可空 = 一律存个人库
    ImageGeneration(Dock &dock, ImageAssetStore &personalAssets, EndpointProvider model,
                    ImageAssetStore *sharedAssets = nullptr);

    ImageGenerationResult generate(const ImageGenerationRequest &request);

private:
    std::optional<ImageAsset> save(const ImageGenerationRequest &request, const ImageResponse &image);

    Dock &dock;
    ImageAssetStore &personalAssets;
    EndpointProvider model;
    ImageAssetStore *sharedAssets;
};

#endif // IMAGE_GENERATION_H
