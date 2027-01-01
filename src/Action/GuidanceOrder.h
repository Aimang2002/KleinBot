#ifndef GUIDANCE_ORDER_H
#define GUIDANCE_ORDER_H

/*
 * 各工具的使用规则在 system prompt 里的先后，全部列在这一处：数字小的在前。
 * 工具在自己的 guidancePlace 里引用这里的常量；没有引用的，按开放顺序接在最后。
 * 新工具想排在中间，就在两个数之间取一个加进来，核心不用改。
 *
 * 已有的先后不要动：规则位于前缀缓存最前端，顺序一变缓存全部作废（ToolGuidanceTests 的金样守着）。
 */
#include "../Port/UsageGuidance.h"

#include <optional>

// 一对一对话
namespace conversation_order
{
inline constexpr int kImages = 100; // 图片三工具共用一段
inline constexpr int kRecallConversation = 200;
inline constexpr int kGetCurrentModel = 300;
inline constexpr int kSendVoice = 400;
inline constexpr int kAdminControl = 500;
// 600 是核心的固定文字：kConversationFixedNoteOrder
inline constexpr int kWebSearch = 700;
inline constexpr int kWebFetch = 800;
inline constexpr int kReminders = 900; // 提醒三工具的规则都由 set_reminder 给
} // namespace conversation_order

// 群话题会话轮
namespace group_turn_order
{
inline constexpr int kImages = 100;
inline constexpr int kWebSearch = 200; // 与下一项同组，要挨着
inline constexpr int kWebFetch = 201;
} // namespace group_turn_order

// 只在对话场景排了位置的工具用它
inline std::optional<GuidancePlace> placeInConversation(GuidanceScene scene, int order)
{
    if (scene != GuidanceScene::Conversation)
        return std::nullopt;
    return GuidancePlace{order};
}

#endif // GUIDANCE_ORDER_H
