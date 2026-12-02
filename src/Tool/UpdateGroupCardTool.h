#ifndef UPDATE_GROUP_CARD_TOOL_H
#define UPDATE_GROUP_CARD_TOOL_H

#include "Tool.h"
#include "ToolArgumentParser.h"
#include "../Port/ToolNames.h"

#include <cstdint>
#include <functional>
#include <string>
#include <utility>

/*
 * 写群卡（ADR-036）：群卡是关于这个群的几项事实（属性 + 值），她在这个群里说话时都会看到。这个工具让她当场
 * 改一项：同一项写新的值就取代旧的，值留空 = 清掉。存取、护栏与渲染在 Memory/GroupCard；工具只做参数与
 * 场合，经 bind 接到组合根（工具层不认识群卡模块，同 LeaveTopicTool 的接法）。
 *
 * 只在群聊开放（offeredIn）；未接线或长期记忆关着时不可用（available），工具表里不出现。
 * 非终止：结果回灌后她照常写回复。没有使用规则（usageGuidance 为空）：描述只讲机制，记不记由她判断。
 */
class UpdateGroupCardTool : public Tool
{
public:
    struct Outcome
    {
        bool ok = false;
        std::string text; // 成功：改完之后的整张卡（每项一行）；失败：一句中文原因
    };
    using Write = std::function<Outcome(std::uint64_t groupId, const std::string &attribute,
                                        const std::string &value)>;
    using Enabled = std::function<bool()>;

    // 组合根在群卡构造后接线（启动期、线程启动前调用一次）
    void bind(Write write, Enabled enabled)
    {
        this->writeCard = std::move(write);
        this->cardEnabled = std::move(enabled);
    }

    std::string name() const override { return KleinUpdateGroupCardToolName; }

    std::string description() const override
    {
        return "这个群的群卡：关于这个群的几项事实（比如“常玩的游戏：原神”“群规：不刷屏”），你在这个群里说话时"
               "都会看到。这个工具改其中一项，当场生效，以后一直带着。同一项写新的值就取代旧的；value 留空表示"
               "这一项不再成立、清掉。说的是已有的某一项，就沿用它的名字，不另起一项。至多 8 项。"
               "只写群里多数人都知道的事，不写群号、QQ 号，不写针对某一个人的事（那些记在人物卡上）。"
               "返回改完之后的群卡。";
    }

    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"attribute":{"type":"string","description":"哪一项，几个字，至多 12 字"},"value":{"type":"string","description":"这一项现在的情况，一行，至多 40 字；留空 = 清掉"}},"required":["attribute","value"]})";
    }

    bool available() const override
    {
        return static_cast<bool>(writeCard) && (!cardEnabled || cardEnabled());
    }

    bool offeredIn(ToolVenue venue) const override { return venue == ToolVenue::Group; }

    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        if (ctx.shared_scope_id == 0)
            return {"这里是私聊，没有群卡。", {}, {}};
        if (!writeCard)
            return {"错误：群卡暂不可用。", {}, {}};
        std::string attribute;
        std::string value;
        try
        {
            const nlohmann::json arguments = parseToolArguments(args);
            if (arguments.is_object())
            {
                if (arguments.contains("attribute") && arguments["attribute"].is_string())
                    attribute = arguments["attribute"].get<std::string>();
                if (arguments.contains("value") && arguments["value"].is_string())
                    value = arguments["value"].get<std::string>();
            }
        }
        catch (const std::exception &error)
        {
            return {"错误：参数无效：" + std::string(error.what()), {}, {}};
        }
        const Outcome outcome = writeCard(ctx.shared_scope_id, attribute, value);
        if (!outcome.ok)
            return {"没改：" + outcome.text + "。", {}, {}};
        return {outcome.text.empty() ? std::string("改好了，群卡现在是空的。")
                                     : "改好了，群卡现在是——\n" + outcome.text,
                {},
                {}};
    }

private:
    Write writeCard;
    Enabled cardEnabled;
};

#endif // UPDATE_GROUP_CARD_TOOL_H
