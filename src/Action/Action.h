#ifndef ACTION_H
#define ACTION_H

#include "../Port/CardNoteReach.h"
#include "../Port/Conversation.h"
#include "../Port/OutboundMessage.h"
#include "../Port/UsageGuidance.h"
#include "../../Library/nlohmann/json.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct ActionDescriptor
{
    std::string name;
    std::string description;
    nlohmann::json parameters_schema;
    bool expose_as_tool = false;
    bool requires_admin = false;
};

struct ActionContext
{
    uint64_t user_id = 0;
    int64_t user_message_id = 0;
    std::string user_text;
    std::string conversation_id; // 同 ToolContext::conversation_id
    bool has_source_rows = true; // 这两个同 ToolContext
    int64_t borrowed_source_id = 0;
    std::string model_name; // 同 ToolContext::model_name
    // 这四个同 ToolContext
    std::vector<uint64_t> whole_cards;
    CardNoteReach card_notes;
    bool echo_whole_cards = false;
    OriginNameOf reminder_place_of;
};

struct ActionResult
{
    std::string content;
    std::vector<OutboundMessage> outbound_messages;
    std::string context_content;
    bool terminal = true;
    bool failed = false; // 同 ToolResult::failed
};

// 没办成，把原因告诉模型，循环继续
inline ActionResult failedActionResult(std::string text)
{
    return {std::move(text), {}, {}, false, true};
}

class Action
{
public:
    virtual ~Action() = default;
    virtual const ActionDescriptor &descriptor() const = 0;
    virtual ActionResult execute(const nlohmann::json &arguments,
                                 const ActionContext &context) = 0;
    // 暴露为工具时当前是否可用（经 ActionTool::available 转出，语义同 Tool::available）
    virtual bool available() const { return true; }
    // 暴露为工具时是否只在管理员私聊里开放（经 ActionTool::offeredIn 转出，语义同 Tool::offeredIn）：
    // 部署者专用、不该出现在群里或别人私聊里的工具（认识账本，ADR-028）
    virtual bool managerPrivateOnly() const { return false; }
    // 暴露为工具时的使用规则（经 ActionTool::usageGuidance 转出，语义同 Tool::usageGuidance）
    virtual std::string usageGuidance(GuidanceScene, const GuidanceContext &) const { return {}; }
    // 使用规则排在第几（经 ActionTool::guidancePlace 转出，语义同 Tool::guidancePlace）
    virtual std::optional<GuidancePlace> guidancePlace(GuidanceScene) const { return std::nullopt; }
    // 暴露为工具时这次调用查的是什么（经 ActionTool::lookedUp 转出，语义同 Tool::lookedUp）：默认为空 = 不留
    virtual std::string lookedUp(const nlohmann::json &) const { return {}; }
};

#endif // ACTION_H
