#ifndef READ_PERSON_CARD_TOOL_H
#define READ_PERSON_CARD_TOOL_H

#include "Tool.h"
#include "ToolArgumentParser.h"
#include "../Memory/PersonCard.h"
#include "../Port/ToolNames.h"
#include "../utils/JsonRead.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

/*
 * 看一个人卡片上的全部备注（ADR-050）：在场的人那几行只自动摆出一部分，其余的由她自己来看，每条标明在哪记的。
 * 看得到谁的由调用方定（ToolContext::readable_cards），参数里写谁都越不过它；来源怎么称呼也由调用方给。
 * 只在几个人一起说话的场合开放：一对一时对方的卡片整张都在她眼前。
 */
class ReadPersonCardTool : public Tool
{
public:
    explicit ReadPersonCardTool(PersonCards &cards) : cards(cards) {}

    std::string name() const override { return KleinReadPersonCardToolName; }

    std::string description() const override
    {
        return "看一个人的卡片上你记下的全部备注，包括在场的人那几行里没摆出来的，每条标明是在哪记的。"
               "只看得到这一轮在场的人的卡片。user 是那个人的号码，就是在场的人那一行里昵称后面括号中的数字；"
               "不填就是正在跟你说话的人。每条前面的数字是它在卡片上的第几条。";
    }

    std::string parametersSchema() const override
    {
        return R"({"type":"object","properties":{"user":{"type":"integer","description":"那个人的号码；不填 = 正在跟你说话的人"}}})";
    }

    bool available() const override { return cards.enabled(); }

    bool offeredIn(ToolVenue venue) const override { return venue == ToolVenue::Group; }

    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        std::optional<std::uint64_t> user;
        try
        {
            user = requestedUser(parseToolArguments(args), ctx.user_id);
        }
        catch (const std::exception &error)
        {
            return {"错误：参数无效：" + std::string(error.what()), {}, {}};
        }
        if (!user || std::find(ctx.readable_cards.begin(), ctx.readable_cards.end(), *user) == ctx.readable_cards.end())
            return {"看不到这个人的卡片。", {}, {}};

        const PersonCard card = cards.load(*user);
        std::string notes;
        for (std::size_t index = 0; index < card.notes.size(); ++index)
        {
            if (card.notes[index].empty())
                continue;
            const std::string source = ctx.card_notes.nameFor(card.noteOrigins[index]);
            notes += "\n" + std::to_string(index + 1) + ". " + (source.empty() ? "" : "[" + source + "] ") +
                     card.notes[index];
        }
        if (notes.empty())
            return {"这张卡片上没有你记下的备注。", {}, {}};
        ToolResult result;
        result.model_content = "这张卡片上你记下的备注：" + notes;
        result.recalled.personCards.push_back(*user);
        return result;
    }

private:
    // 没写 user = 说话人。写了却不是号码时返回空，不拿说话人顶替：那样会把一个人的事当成另一个人的
    static std::optional<std::uint64_t> requestedUser(const nlohmann::json &arguments, std::uint64_t speaker)
    {
        const nlohmann::json *user = json_read::member(arguments, "user");
        if (user == nullptr)
            return speaker;
        if (user->is_number_unsigned())
            return user->get<std::uint64_t>();
        constexpr std::size_t kMaxDigits = 19; // 再长就可能超出 64 位
        const std::string text = user->is_string() ? user->get<std::string>() : std::string();
        if (text.empty() || text.size() > kMaxDigits || text.find_first_not_of("0123456789") != std::string::npos)
            return std::nullopt;
        return std::stoull(text);
    }

    PersonCards &cards;
};

#endif // READ_PERSON_CARD_TOOL_H
