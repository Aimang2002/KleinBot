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
#include <vector>

/*
 * 看一个人的卡片（ADR-050、ADR-052），每条标明在哪记的。看得到谁的、谁的可以整张看，都由调用方定
 *（ToolContext::readable_cards、whole_cards），参数里写谁都越不过它；其余的人只给别人能知道的那部分，
 * 哪些能给、来源怎么称呼也由调用方给（card_notes）。
 * 只在几个人一起说话的场合开放：一对一时对方的卡片整张都在她眼前。
 */
class ReadPersonCardTool : public Tool
{
public:
    explicit ReadPersonCardTool(PersonCards &cards) : cards(cards) {}

    std::string name() const override { return KleinReadPersonCardToolName; }

    std::string description() const override
    {
        return "看一个人的卡片上你记下的内容，每条标明是在哪记的。正在跟你说话的人给整张，"
               "包括在场的人那几行里没摆出来的；其他在场的人只给别人能知道的部分，还记过别的只说有。"
               "只看得到这一轮在场的人的卡片。user 是那个人的号码，就是在场的人那一行里昵称后面括号中的数字；"
               "不填就是正在跟你说话的人。备注前面的数字是它在卡片上的第几条。";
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
        if (!user || !includes(ctx.readable_cards, *user))
            return {"看不到这个人的卡片。", {}, {}};

        const std::string entries =
            renderCardEntries(cards.load(*user), {ctx.card_notes, includes(ctx.whole_cards, *user)});
        if (entries.empty())
            return {"这张卡片上没有你记下的内容。", {}, {}};
        ToolResult result;
        result.model_content = "这张卡片上你记下的：" + entries;
        result.recalled.personCards.push_back(*user);
        return result;
    }

private:
    static bool includes(const std::vector<std::uint64_t> &people, std::uint64_t user)
    {
        return std::find(people.begin(), people.end(), user) != people.end();
    }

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
