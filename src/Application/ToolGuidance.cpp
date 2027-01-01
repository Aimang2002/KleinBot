#include "ToolGuidance.h"
#include "../Tool/ToolRegistry.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace
{
// 说的是哪些事不能当成工具调用，所以没有哪个工具能带着它；一个工具都不开放时也要说
constexpr const char *kConversationFixedNote =
    "不要把重置对话、重置上下文、设置人格或还原人格转换为工具调用。";

constexpr GuidancePlace kAfterAllPlaced{std::numeric_limits<int>::max()};

struct Passage
{
    GuidancePlace place;
    std::string text;
};

std::vector<Passage> passagesInOrder(const ToolRegistry &tools, const std::vector<std::string> &offeredNames,
                                     GuidanceScene scene, const GuidanceContext &context)
{
    std::vector<Passage> passages;
    if (scene == GuidanceScene::Conversation)
        passages.push_back({{kConversationFixedNoteOrder}, kConversationFixedNote});
    for (const std::string &name : offeredNames)
    {
        const Tool *tool = tools.find(name);
        if (tool == nullptr || !tool->available())
            continue;
        std::string text = tool->usageGuidance(scene, context);
        if (!text.empty())
            passages.push_back({tool->guidancePlace(scene).value_or(kAfterAllPlaced), std::move(text)});
    }
    // 位置相同的保持开放顺序
    std::stable_sort(passages.begin(), passages.end(), [](const Passage &left, const Passage &right)
                     { return left.place.order < right.place.order; });
    return passages;
}
} // namespace

std::string composeToolGuidance(const ToolRegistry &tools, const std::vector<std::string> &offeredNames,
                                GuidanceScene scene, const GuidanceContext &context)
{
    std::string result = scene == GuidanceScene::Conversation ? "\n\n" : "";
    std::vector<std::string> emitted; // 几个工具共用的规则只出一次
    const GuidanceGroup *openGroup = nullptr;
    for (const Passage &passage : passagesInOrder(tools, offeredNames, scene, context))
    {
        if (std::find(emitted.begin(), emitted.end(), passage.text) != emitted.end())
            continue;
        emitted.push_back(passage.text);
        if (passage.place.group != openGroup)
        {
            if (openGroup != nullptr)
                result += openGroup->closing;
            openGroup = passage.place.group;
            if (openGroup != nullptr)
                result += openGroup->opening;
        }
        result += passage.text;
    }
    if (openGroup != nullptr)
        result += openGroup->closing;
    return result;
}
