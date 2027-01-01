#ifndef USAGE_GUIDANCE_H
#define USAGE_GUIDANCE_H

/*
 * 工具使用规则的场景、调用期上下文与位置（ADR-022 机制复用）。
 * 每个工具（Tool / Action）自己给出"何时该用我"的规则文本（usageGuidance）和它排在第几
 * （guidancePlace），Application/ToolGuidance 的 composeToolGuidance 照着排序、合并，拼进 system prompt。
 * 放在 Port：Tool 与 Action 两层都要认识它，彼此又不互相依赖。
 */
#include <string>

enum class GuidanceScene
{
    Conversation, // 一对一对话（ChatService::reply 的 system prompt）
    GroupTurn,    // 群话题会话轮（EngagementService::runTurn 的会话契约）
    OutOfSight,   // 请求里没带、她可以自己去翻的。群里被 @ 接在连续上下文后面时，另加在 Conversation 之外
};

struct GuidanceContext
{
    std::string localDate; // 运行机器本地日期 YYYY-MM-DD（时效类规则的时间锚点）
};

// 几个工具的规则共用一个开头和一个结尾。同组的工具指向同一个对象，位置要挨着
struct GuidanceGroup
{
    const char *opening;
    const char *closing;
};

// 一段使用规则排在哪里：order 小的在前，相同的按开放顺序
struct GuidancePlace
{
    int order;
    const GuidanceGroup *group = nullptr; // 空 = 单独成段
};

// 对话场景里有一句不属于任何工具的固定文字（见 ToolGuidance.cpp），它占的位置
inline constexpr int kConversationFixedNoteOrder = 600;

#endif // USAGE_GUIDANCE_H
