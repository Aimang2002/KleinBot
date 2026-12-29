#ifndef VISIONRESPONSE_H
#define VISIONRESPONSE_H

#include <string>

struct VisionResponse
{
    bool cancelled = false;
    int code = 0;
    std::string content;           // 图片识别描述
    std::string refusal;           // 拒绝时的理由（content_filter 等场景）
    std::string finish_reason;

    int input_tokens = 0;        // 输入总量，含命中缓存的部分（约定见 LLMPort.h）
    int cached_input_tokens = 0; // 其中命中提示词缓存的部分
    int output_tokens = 0;
    int total_tokens = 0;

    std::string error_message;
};

#endif // VISIONRESPONSE_H
