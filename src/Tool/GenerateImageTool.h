#ifndef GENERATE_IMAGE_TOOL_H
#define GENERATE_IMAGE_TOOL_H

#include "Tool.h"
#include "../Port/ToolNames.h"
#include "ImageToolGuidance.h"
#include "ToolArgumentParser.h"
#include "../Action/ImageGeneration.h"
#include "../Asset/ImagePlaceholder.h"
#include "../utils/JsonRead.h"

class GenerateImageTool : public Tool
{
public:
    explicit GenerateImageTool(ImageGeneration &images) : images(images) {}

    std::string name() const override { return KleinGenerateImageToolName; }

    std::string description() const override
    {
        return "根据用户描述生成图片。当用户明确要求画图、生成图片或修改后重新生成时调用。";
    }

    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"prompt":{"type":"string","description":"图片生成提示词"}},"required":["prompt"]})";
    }

    // 图片三工具共用一段规则（composeToolGuidance 去重）
    std::string usageGuidance(GuidanceScene scene, const GuidanceContext &) const override
    {
        return imageToolsUsageGuidance(scene);
    }
    std::optional<GuidancePlace> guidancePlace(GuidanceScene scene) const override
    {
        return imageToolsGuidancePlace(scene);
    }

    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        ImageGenerationRequest request;
        request.prompt = json_read::valueOr(parseToolArguments(args), "prompt", "");
        if (request.prompt.empty())
            return failedToolResult("错误：图片提示词不能为空。");
        request.user_id = ctx.user_id;
        request.shared_scope_id = ctx.shared_scope_id;
        request.source_message_id = ctx.user_message_id;
        request.conversation_id = ctx.conversation_id;
        request.usage_label = "生图";

        const ImageGenerationResult result = images.generate(request);
        switch (result.status)
        {
        case ImageGenerationResult::Status::Generated:
            return {"图片已生成，可以继续询问它的内容，或要求重新发送。",
                    {ImageMessage{ImageMessage::Source::LocalPath, result.asset->local_path}},
                    formatImagePlaceholder(result.asset->asset_id, "generated"),
                    true, false, true};
        case ImageGenerationResult::Status::Cancelled:
            return {{}, {}, {}, false, true};
        case ImageGenerationResult::Status::NotReady:
            return failedToolResult(result.reason);
        case ImageGenerationResult::Status::Failed:
            break;
        }
        return failedToolResult("错误：" + result.reason + "。");
    }

private:
    ImageGeneration &images;
};

#endif // GENERATE_IMAGE_TOOL_H
