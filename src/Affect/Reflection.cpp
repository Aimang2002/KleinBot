#include "Reflection.h"

#include "../Log/LogText.h"
#include "../Memory/GroupCardShape.h"
#include "../utils/Hash.h"
#include "../utils/JsonRead.h"
#include "../utils/StoredText.h"

#include <algorithm>

namespace affect
{
namespace
{
// 系统提示里各种场合共用的话，按出现的先后；中间插的是场合自己的几段（ReflectionWording）
const char *const kOutputFormat =
    "用她的第一人称想一遍。她是谁、关于她的真实情况、此刻的时间、她现在的认识，见用户消息里对应的段落。\n\n"
    "输出：只输出一个 JSON 对象，不要代码围栏，不要任何解释。格式固定为：\n"
    "{\"readings\":[{\"decision_id\":\"…\",\"reading\":\"…\",\"polarity\":\"good|awkward|bad|unclear\","
    "\"confidence\":0.0}],"
    "\"checks\":[{\"id\":0,\"decision_id\":\"…\",\"result\":\"held|failed|n/a\"}],"
    "\"changes\":[{\"op\":\"add|modify|retire\",\"kind\":\"habit|style\",\"id\":0,\"text\":\"当…时，我…。\","
    "\"search_text\":\"…\",\"evidence\":[\"decision:…\"],\"why\":\"…\"}]";
const char *const kReadingsChecksAndChanges =
    "}\n\n"
    "readings（每次经历一条，没把握就写 unclear）：\n"
    "- decision_id 只能是“待回想的经历”里给出的编号；\n"
    "- reading 是她对那句话之后反应的读法，一句话，不超过 60 个字，只能转述，不得照抄现场原文；\n"
    "- polarity：good（接住了、有人接话或领情）、awkward（没人接、话题被盖过）、bad（被怼、被纠正、惹人烦）、"
    "unclear（看不出）；confidence 0 到 1。\n\n"
    "checks（检验，可以为空数组）：有的经历下面列了“当时用着的认识”，就是她那一次带着的做法。"
    "对其中每个编号各给一条：\n"
    "- id 只能是那次经历“当时用着的认识”里的编号，decision_id 是那次经历的编号；标着“教导”的不检验。\n"
    "- result：held（那条做法放在这一次是对的，后来的反应印证了它）、failed（放在这一次不对：照着做了"
    "结果不好，或者它管的就是这种情况却没管用）、n/a（这一次用不上，或者看不出）。\n"
    "- 认识有多牢靠由检验来记，不用你写：成立一次加一点，不成立一次减得多一些。\n\n"
    "changes（认识的增改，可以为空数组；至多 8 条）：\n"
    "- 只有印象深的经历才值得写成认识：被怼、冷场、被夸、被纠正，或同一类情形反复出现。平平淡淡过去的"
    "一拍只写读法，不写认识。\n"
    "- 一条认识是她的一个做法，固定写成“当<一类情况>时，我<怎么做>。”，后面可以再接一句“例：<一句例子>”"
    "（“当别人倒苦水时，我只接一句体谅的话。”）。情况写成一类，不写哪个群、哪个人、哪天，不写群号、QQ 号和"
    "群友的昵称；一条只写一个做法；“例：”之前不超过 80 个字，例子不超过 40 个字；只能转述，不得照抄现场原文。\n"
    "- search_text 是这类情况的检索词：关键词和常见的说法（同义词、口语），空格分隔；新写的认识必须有。\n";
const char *const kChangeOperations =
    "- op 为 add 时写新的一条（不填 id）；modify / retire 只能针对“她现在的认识”里列出的编号（填 id）："
    "改写、放下；改写也写成上面的格式。标着“教导”的条目是部署者教的，改不了，不要动它。\n"
    "- 一条认识不成立时怎么办由她定，三选一：modify 收窄（以前对、这次不对，多半是场合变了，把“当…时”"
    "写得更准）；modify 改写（做法整个换掉）；retire 放下（不再用，记录留着）。只碰上一次、还拿不准的，"
    "可以先不动。列在“要处理的认识”里的已经多次不成立，这一次要处理掉。\n"
    "- 新写的一条和已有的某条说法相反时，不能两条都留：要么改旧的那条，要么不写新的。\n";
const char *const kChangeEvidence =
    "- 与她的人格、关于她的事实冲突的认识不写。\n"
    "- evidence 列出依据：decision:<编号> 或 feedback:<编号>，取自本次材料；why 一句理由，只进记录。\n\n";

// 回想提示里说话形态项的值换成这句机制文字（ADR-044）
const char *const kSpeechShapeWithheld = "（已记过；照这次现场重新写）";

std::vector<std::string> codepointsOf(const std::string &text)
{
    std::vector<std::string> units;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[pos]);
        std::size_t length = 1;
        if ((lead & 0xF8) == 0xF0)
            length = 4;
        else if ((lead & 0xF0) == 0xE0)
            length = 3;
        else if ((lead & 0xE0) == 0xC0)
            length = 2;
        if (pos + length > text.size())
            length = 1;
        units.push_back(text.substr(pos, length));
        pos += length;
    }
    return units;
}

std::uint64_t unsignedOf(const nlohmann::json &object, const char *field)
{
    const auto it = object.find(field);
    if (it == object.end())
        return 0;
    if (it->is_number_unsigned())
        return it->get<std::uint64_t>();
    if (it->is_number_integer())
    {
        const std::int64_t value = it->get<std::int64_t>();
        return value > 0 ? static_cast<std::uint64_t>(value) : 0;
    }
    if (it->is_string())
    {
        const std::string text = it->get<std::string>();
        if (text.empty() || text.size() > 19 ||
            !std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
            return 0;
        return std::stoull(text);
    }
    return 0;
}

std::int64_t signedOf(const nlohmann::json &object, const char *field)
{
    const auto it = object.find(field);
    if (it == object.end())
        return 0;
    if (it->is_number_integer())
        return it->get<std::int64_t>();
    if (it->is_string())
    {
        const std::string text = it->get<std::string>();
        if (text.empty() || text.size() > 18 ||
            !std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
            return 0;
        return std::stoll(text);
    }
    return 0;
}

std::string idList(const std::vector<std::int64_t> &ids)
{
    std::string text;
    for (const std::int64_t id : ids)
        text += (text.empty() ? "#" : " #") + std::to_string(id);
    return text;
}

std::string scopeText(const ReflectionKnowledge &item)
{
    if (item.kind == "style")
        return "说话方式";
    if (item.kind == "person")
        return "关于 " + std::to_string(item.scopeUser);
    if (item.kind == "group")
        return "这个群";
    return item.scopeGroup == 0 ? std::string("到处都算") : std::string("只在这个群");
}

std::string cardSection(const ReflectionInput &input, const ReflectionWording &place)
{
    if (place.cardHeading.empty())
        return {};
    std::string text = "\n" + place.cardHeading + "\n";
    if (input.groupCard.empty())
        text += "（还没有）\n";
    // 说话形态只给名字、不给旧值（ADR-044：观察和更新分开，写新值时不照着旧的写）
    for (const auto &[attribute, value] : input.groupCard)
        text += attribute + "：" + (isSpeechShapeAttribute(attribute) ? std::string(kSpeechShapeWithheld) : value) + "\n";
    if (input.groupCardNamesElsewhere.empty())
        return text;
    text += place.cardNamesLead;
    for (std::size_t index = 0; index < input.groupCardNamesElsewhere.size(); ++index)
        text += (index == 0 ? std::string() : std::string("、")) + input.groupCardNamesElsewhere[index];
    return text + "\n";
}

std::string bystanderSection(const ReflectionInput &input, const ReflectionWording &place)
{
    if (place.bystanderHeading.empty())
        return {};
    std::string text = "\n" + place.bystanderHeading + "\n";
    if (input.bystander.empty())
        text += "（没有）\n";
    for (const ReflectionLine &line : input.bystander)
        text += line.line + "\n";
    return text;
}
} // namespace

bool needsReview(const ReflectionKnowledge &item)
{
    return !item.teaching && item.failed > 0 && item.strength < KnowledgeRules::kReviewThreshold;
}

std::string reflectionSystemPrompt(const ReflectionWording &place)
{
    return place.opening + kOutputFormat + place.cardFormat + kReadingsChecksAndChanges + place.factRule +
           kChangeOperations + place.observeRules + kChangeEvidence + place.cardRules + place.untrustedNote;
}

std::string reflectionUserPrompt(const ReflectionInput &input, const ReflectionWording &place)
{
    std::string prompt;
    if (!input.soul.empty())
        prompt += "她是谁（她的人格，原文）：\n" + input.soul + "\n\n";
    if (!input.deployerFacts.empty())
        prompt += "关于她的事实（部署者填写，是真实情况）：\n" + input.deployerFacts + "\n\n";
    if (!input.sceneNote.empty())
        prompt += "此刻：" + input.sceneNote + "\n\n";
    prompt += place.placeIdLead + std::to_string(input.placeId) + "。材料里她叫“" + input.botName + "（你）”。";
    if (!input.managerNickname.empty())
        prompt += place.managerLead + "“" + input.managerNickname + "”。";
    prompt += "\n\n";

    prompt += "她现在的认识（账本里有效的；其中的“我”指她）：\n";
    if (input.knowledge.empty())
        prompt += "（还没有）\n";
    for (const ReflectionKnowledge &item : input.knowledge)
    {
        prompt += "#" + std::to_string(item.id) + "｜" + scopeText(item) + (item.teaching ? "｜教导" : "");
        if (item.held > 0 || item.failed > 0)
            prompt += "｜成立 " + std::to_string(item.held) + " 次、不成立 " + std::to_string(item.failed) + " 次";
        prompt += "：" + item.text + "\n";
    }
    std::vector<std::int64_t> review;
    for (const ReflectionKnowledge &item : input.knowledge)
        if (needsReview(item))
            review.push_back(item.id);
    if (!review.empty())
        prompt += "要处理的认识（已经多次不成立；这一次在 changes 里收窄、改写或放下）：" + idList(review) + "\n";
    prompt += cardSection(input, place);
    prompt += "\n在场的人（只供你认人；认识里不写他们的昵称）：\n";
    if (input.people.empty())
        prompt += "（没有）\n";
    for (const ReflectionPerson &person : input.people)
        prompt += person.nickname + "（QQ " + std::to_string(person.userId) + "）\n";

    prompt += "\n待回想的经历（按时间先后）：\n";
    for (const ReflectionExperience &experience : input.experiences)
    {
        prompt += "— 经历 decision:" + experience.decisionId + "（" + experience.timeText + "）\n";
        if (!experience.occasion.empty())
            prompt += "  当时的场合：" + experience.occasion + "\n";
        if (!experience.action.empty())
        {
            prompt += "  她的打算：" + experience.action +
                      (experience.move.empty() ? std::string() : " / " + experience.move) +
                      (experience.shadow ? "（影子期，这个打算没有生效）" : "") + "\n";
        }
        if (experience.spoke)
            prompt += "  她说的：" + experience.spoken + "\n";
        else if (experience.action == "leave_topic")
            prompt += "  她做的：离场，没留话\n";
        else
            prompt += "  她做的：没开口\n";
        if (!experience.knowledgeIds.empty())
            prompt += "  当时用着的认识：" + idList(experience.knowledgeIds) + "\n";
        if (!experience.spoke && experience.afterKnown)
        {
            prompt += experience.calledAfter == 0
                          ? std::string("  之后 20 分钟里：没有人 @ 她、提到她的名字或引用她的话\n")
                          : "  之后 20 分钟里：有 " + std::to_string(experience.calledAfter) +
                                " 条消息 @ 她、提到她的名字或引用她的话\n";
        }
        if (experience.aftermath.empty())
        {
            prompt += "  之后的现场：原文已不在\n";
        }
        else
        {
            prompt += "  之后的现场：\n";
            for (const ReflectionLine &line : experience.aftermath)
                prompt += "    " + line.line + "\n";
        }
        for (const auto &reading : experience.readings)
            prompt += "  已有的读法 feedback:" + reading.first + "：" + reading.second + "\n";
    }

    prompt += bystanderSection(input, place);
    return prompt;
}

std::optional<ReflectionOutput> parseReflection(const std::string &raw, std::string &error)
{
    nlohmann::json root;
    try
    {
        root = nlohmann::json::parse(json_read::objectText(raw));
    }
    catch (const std::exception &exception)
    {
        error = "json:" + log_text::reasonOf(exception);
        return std::nullopt;
    }
    if (!root.is_object())
    {
        error = "not_object";
        return std::nullopt;
    }
    ReflectionOutput output;
    if (const auto readings = root.find("readings"); readings != root.end() && readings->is_array())
    {
        for (const nlohmann::json &item : *readings)
        {
            if (!item.is_object())
                continue;
            if (output.readings.size() >= ReflectionRules::kMaxReadings)
                break;
            ReflectionReading reading;
            reading.decisionId = json_read::valueOr(item, "decision_id", "");
            reading.reading = json_read::valueOr(item, "reading", "");
            reading.polarity = json_read::valueOr(item, "polarity", "");
            const auto confidence = item.find("confidence");
            if (confidence != item.end() && confidence->is_number())
                reading.confidence = std::max(0.0, std::min(1.0, confidence->get<double>()));
            output.readings.push_back(std::move(reading));
        }
    }
    if (const auto checks = root.find("checks"); checks != root.end() && checks->is_array())
    {
        for (const nlohmann::json &item : *checks)
        {
            if (!item.is_object())
                continue;
            if (output.checks.size() >= ReflectionRules::kMaxChecks)
                break;
            output.checks.push_back({signedOf(item, "id"), json_read::valueOr(item, "decision_id", ""),
                                     json_read::valueOr(item, "result", "")});
        }
    }
    if (const auto changes = root.find("changes"); changes != root.end() && changes->is_array())
    {
        for (const nlohmann::json &item : *changes)
        {
            if (!item.is_object())
                continue;
            if (output.changes.size() >= KnowledgeRules::kMaxChangesPerRun)
                break;
            KnowledgeChange change;
            change.op = json_read::valueOr(item, "op", "");
            // 她的“撤回”就是放下（ADR-040）：withdrawn 只留给部署者。旧提示词（学习积压里原样重发的）还会写 withdraw
            if (change.op == "withdraw")
                change.op = "retire";
            change.kind = json_read::valueOr(item, "kind", "");
            // 新写的一律是全局习惯或说话方式（ADR-035 / ADR-044）：kind 为空时按 habit；
            // kind=style 原样带出，写了别的由账本挡下并说明
            if (change.kind.empty() && change.op == "add")
                change.kind = "habit";
            change.scopeGroup = unsignedOf(item, "scope_group");
            change.scopeUser = unsignedOf(item, "scope_user");
            change.key = json_read::valueOr(item, "key", "");
            change.text = json_read::valueOr(item, "text", "");
            change.searchText = json_read::valueOr(item, "search_text", "");
            change.why = json_read::valueOr(item, "why", "");
            change.targetId = change.op == "add" ? 0 : signedOf(item, "id");
            if (const auto evidence = item.find("evidence"); evidence != item.end() && evidence->is_array())
            {
                for (const nlohmann::json &id : *evidence)
                    if (id.is_string() && !id.get<std::string>().empty())
                        change.evidence.push_back(id.get<std::string>());
            }
            // 新写的认识必须自己写检索词（ADR-035，由账本挡）；改写没写检索词时沿用正文，免得把旧的清空
            if (change.searchText.empty() && change.op != "add")
                change.searchText = change.text;
            output.changes.push_back(std::move(change));
        }
    }
    if (const auto card = root.find("group_card"); card != root.end() && card->is_array())
    {
        std::size_t facts = 0;
        std::size_t shapes = 0;
        for (const nlohmann::json &item : *card)
        {
            if (!item.is_object())
                continue;
            ReflectionGroupFact fact{json_read::valueOr(item, "attribute", ""),
                                     json_read::valueOr(item, "value", "")};
            // 说话形态（ADR-044）：值为空的不收——这次现场里没看到某个场合，不等于它不成立；
            // 项数与事实各算各的：事实至多 kMaxGroupCardWrites 项，说话形态至多 kMaxSpeechShapeItems 种场合
            const bool shape = isSpeechShapeAttribute(fact.attribute);
            // 空白与群卡写入去首尾空白时同一组（utils::trim 用的 std::isspace：ASCII 的六种）
            if (shape && fact.value.find_first_not_of(" \t\r\n\v\f") == std::string::npos)
                continue;
            (shape ? shapes : facts) += 1;
            if (shape ? shapes > kMaxSpeechShapeItems : facts > ReflectionRules::kMaxGroupCardWrites)
                continue;
            output.groupCard.push_back(std::move(fact));
        }
    }
    if (output.readings.empty() && output.checks.empty() && output.changes.empty() && output.groupCard.empty() &&
        !root.contains("readings") && !root.contains("checks") && !root.contains("changes") &&
        !root.contains("group_card"))
    {
        error = "no_fields";
        return std::nullopt;
    }
    return output;
}

std::string reflectionOutputJson(const ReflectionOutput &output)
{
    nlohmann::json readings = nlohmann::json::array();
    for (const ReflectionReading &item : output.readings)
        readings.push_back({{"decision_id", item.decisionId},
                            {"reading", item.reading},
                            {"polarity", item.polarity},
                            {"confidence", item.confidence}});
    nlohmann::json checks = nlohmann::json::array();
    for (const ReflectionCheck &item : output.checks)
        checks.push_back({{"id", item.id}, {"decision_id", item.decisionId}, {"result", item.result}});
    nlohmann::json changes = nlohmann::json::array();
    for (const KnowledgeChange &item : output.changes)
        changes.push_back({{"op", item.op},
                           {"id", item.targetId},
                           {"kind", item.kind},
                           {"scope_group", item.scopeGroup},
                           {"scope_user", item.scopeUser},
                           {"key", item.key},
                           {"text", item.text},
                           {"search_text", item.searchText},
                           {"evidence", item.evidence},
                           {"why", item.why}});
    nlohmann::json card = nlohmann::json::array();
    for (const ReflectionGroupFact &item : output.groupCard)
        card.push_back({{"attribute", item.attribute}, {"value", item.value}});
    const nlohmann::json root{
        {"readings", readings}, {"checks", checks}, {"changes", changes}, {"group_card", card}};
    return root.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool checkReading(const ReflectionReading &reading, const std::vector<std::string> &decisionIds,
                  const std::vector<std::string> &material, std::string &reason)
{
    if (std::find(decisionIds.begin(), decisionIds.end(), reading.decisionId) == decisionIds.end())
    {
        reason = "decision_id 不在本次经历里";
        return false;
    }
    static const char *const kPolarities[] = {"good", "awkward", "bad", "unclear"};
    if (std::none_of(std::begin(kPolarities), std::end(kPolarities),
                     [&reading](const char *item) { return reading.polarity == item; }))
    {
        reason = "polarity 只能是 good / awkward / bad / unclear";
        return false;
    }
    if (reading.reading.find_first_not_of(" \t\r\n") == std::string::npos)
    {
        reason = "读法不能为空";
        return false;
    }
    if (reading.reading.find('\n') != std::string::npos || reading.reading.find('\r') != std::string::npos)
    {
        reason = "读法只能是一行";
        return false;
    }
    if (codepointsOf(reading.reading).size() > ReflectionRules::kMaxReadingCodepoints)
    {
        reason = "读法超过 120 个字";
        return false;
    }
    if (utils::quotesMaterial(reading.reading, material))
    {
        reason = "照抄了群聊原文";
        return false;
    }
    if (utils::hasLongNumber(reading.reading))
    {
        reason = "不能写群号或 QQ 号";
        return false;
    }
    return true;
}

bool checkCheck(const ReflectionCheck &check, const std::map<std::string, std::vector<std::int64_t>> &used,
                std::string &reason)
{
    if (check.result != "held" && check.result != "failed" && check.result != "n/a")
    {
        reason = "result 只能是 held / failed / n/a";
        return false;
    }
    const auto experience = used.find(check.decisionId);
    if (experience == used.end())
    {
        reason = "decision_id 不在本次经历里，或那次没有用着的认识";
        return false;
    }
    if (std::find(experience->second.begin(), experience->second.end(), check.id) == experience->second.end())
    {
        reason = "这条认识那次没有用着";
        return false;
    }
    return true;
}

std::string reflectionKey(const std::string &text)
{
    return "r_" + utils::hmacSha1Hex("affect.reflection", text).substr(0, 12);
}
} // namespace affect
