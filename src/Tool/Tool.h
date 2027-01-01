#ifndef TOOL_H
#define TOOL_H

#include <optional>
#include <string>
#include <utility>
#include <vector>
#include "ToolContext.h"
#include "../Port/OutboundMessage.h"
#include "../Port/RecallTrace.h"
#include "../Port/UsageGuidance.h"

struct ToolResult
{
    std::string model_content;
    std::vector<OutboundMessage> outbound_messages;
    std::string context_content;
    bool terminal = false;
    bool cancelled = false;
    bool suppress_text_reply = false;
    // 这次调用召回到的条目（S3d 可追溯，ADR-039）；不召回的工具留空
    RecallTrace recalled;
    // 结果里可能有只该给说话人自己看的（私聊里说的、卡片、个人库里的图）。有过这样的结果，这一轮查到的都不
    // 留给以后几轮（ADR-056），因为后面查的词里可能带着它。默认按有算；肯定没有的，或来源另报在
    // recalled.origins 里的，才写假
    bool personal = true;
    // 没办成，原因写在 model_content 里。只进执行记录，不影响循环怎么走；抛异常的由循环填
    bool failed = false;
};

// 没办成，把原因告诉模型，循环继续
inline ToolResult failedToolResult(std::string text)
{
    ToolResult result;
    result.model_content = std::move(text);
    result.failed = true;
    return result;
}

inline bool terminatesToolRound(const ToolResult &result)
{
    return result.terminal || !result.outbound_messages.empty();
}

// 工具抽象：模型可自主调用的能力单元
// 与 Command（用户关键词触发）并存，互不知道对方
class Tool
{
public:
    virtual ~Tool() = default;

    // 工具名，必须唯一，模型用它指定要调哪个
    virtual std::string name() const = 0;

    // 给模型看的自然语言描述：这个工具干什么、何时该用
    virtual std::string description() const = 0;

    // 参数的 JSON Schema 字符串（OpenAI parameters 对象）
    // 无参数的工具返回空对象 schema
    virtual std::string parametersSchema() const = 0;

    virtual bool requiresAdmin() const { return false; }

    // 当前是否可用（ADR-023 稳定外壳）：工具始终注册，是否对模型开放由它决定。
    // 不可用时 ToolRegistry 列名字、给 Schema 都不含它，使用规则不提它，工具循环
    // 对它的调用按“未开放”拒绝。按配置开关的工具读自己的活值；默认可用
    virtual bool available() const { return true; }

    // 适用场合（与 available() 正交：available 看配置开关，场合看这次对话发生在哪）。
    // ToolRegistry::namesIn 按它筛选；默认私聊与群聊都开放，只在群里有意义的工具
    //（如 leave_topic）覆写
    virtual bool offeredIn(ToolVenue) const { return true; }

    // 工具自带的使用规则（何时该用我、用完怎么做），由 Application/ToolGuidance 的
    // composeToolGuidance 按场景拼进 system prompt；没有规则返回空串。
    // 文本必须稳定（只随 context 里的日期等运行时锚点变化）：它位于前缀缓存最前端
    virtual std::string usageGuidance(GuidanceScene, const GuidanceContext &) const { return {}; }

    // 使用规则排在第几（先后都列在 Action/GuidanceOrder.h）。不声明的按开放顺序接在最后
    virtual std::optional<GuidancePlace> guidancePlace(GuidanceScene) const { return std::nullopt; }

    // 这次调用查的是什么，一句话（如“上网搜了‘X’”），args 同 execute。给了，这句话和查到的结果就会留到
    // 以后几轮（ADR-056）；默认为空 = 不留。只有查资料的工具才给：结果会被一直看到，不能是别人不能知道的
    virtual std::string lookedUp(const std::string &) const { return {}; }

    // 执行工具。文本回灌模型，出站消息交给消息适配器发送。
    // 没办成时不用自己接异常：工具循环统一接（Application/ToolLoop），告诉模型后让它继续。
    // 有话要对模型说就抛 ToolFailure（Port/ToolFailure.h），或返回 failedToolResult(说明)
    virtual ToolResult execute(const std::string &args, const ToolContext &ctx) = 0;
};

#endif // TOOL_H
