#ifndef PLATFORM_CAPABILITIES_H
#define PLATFORM_CAPABILITIES_H

#include <cstddef>
#include <string>

// 一个平台固有的能力与限制，由平台边缘填，运行期间不变。
// 随协议端实现不同而不同、要探测才知道的能力（“正在输入”“戳一戳”等）不在这里，
// 归各平台自己（QQ 是 Protocol/OneBot/CapabilityBroker）：同一件事只有一个事实来源
struct PlatformCapabilities
{
    std::string platformName;   // 提示词里需要提到平台时用的显示名
    bool rendersMarkup = false; // 加粗、列表、公式这类标记会不会被渲染

    // 单条文字上限，按 UTF-8 字符计（不是字节），与 utils/TextSplit.h 的 splitTextWhole 同一单位；
    // 0 = 没有上限
    std::size_t maxDirectTextChars = 0;
    std::size_t maxMultiTextChars = 0;

    bool supportsImage = false;
    bool supportsVoice = false;
    bool supportsQuoteReply = false;
    bool supportsMention = false;
};

#endif // PLATFORM_CAPABILITIES_H
