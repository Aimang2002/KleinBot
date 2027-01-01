#ifndef CURRENT_IMAGE_ROUTING_H
#define CURRENT_IMAGE_ROUTING_H

#include "../ModelRegistry/ChatModel.h"
#include "../Port/ChatRequest.h"
#include <optional>
#include <string>

enum class CurrentImageRoute
{
    None,
    NativeMultimodal,
    ToolFallback
};

// 当轮对她说的话，按图有没有附上分。看图要用哪个工具写在里面，所以由图片工具那边给；空 = 不说
struct CurrentImageNotes
{
    std::string attached;    // 附在请求里了
    std::string notAttached; // 没附上，只有占位符
    std::string takenBack;   // 说过附上了，模型接口却不收，又撤掉
};

// 视觉能力按模型名标注（同一供应商组内模型各异），modelName 是本次请求实际使用的模型
CurrentImageRoute routeCurrentImage(ChatRequest &request, const ChatModel &model,
                                    const std::string &modelName,
                                    std::optional<ChatImageContent> image);
std::size_t removeRequestImages(ChatRequest &request);

#endif
