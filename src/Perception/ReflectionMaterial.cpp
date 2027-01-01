#include "ReflectionMaterial.h"

#include "GroupContextStore.h"
#include "GroupLineFormat.h"

#include <algorithm>

namespace affect
{
namespace
{
// 这次经历之后的现场还在不在：记录里最早一条的时刻不晚于它才算在（群缓冲每群只留 24 小时、300 条）。
// 显式取最小值，不假定 records 的顺序
bool windowIntact(const std::vector<GroupMessageRecord> &records, std::int64_t at)
{
    return std::any_of(records.begin(), records.end(),
                       [at](const GroupMessageRecord &record) { return record.timestamp <= at; });
}

class SceneCutter
{
public:
    SceneCutter(const std::vector<GroupMessageRecord> &records, const BotIdentity &identity)
        : records(records), identity(identity), replies(records)
    {
        for (const GroupMessageRecord &record : records)
        {
            if (identity.managerId != 0 && record.userId == identity.managerId && !record.isSelf)
                cut.managerNickname = record.nickname;
            if (record.isSelf && !record.messageId.empty())
                selfMessageIds.insert(record.messageId);
        }
    }

    // 沉默的代价（ADR-040）：她没开口的经历，后续窗口里有几条消息是冲着她来的。只数，不判断好坏；
    // 数的是窗口里的全部消息，不受“至多带几条现场”的限制
    void countCallsAfterSilence(ReflectionExperience &experience) const
    {
        // 缓冲非空但只剩很久之后的消息时，窗口其实已经滚掉了，数出来的 0 不是“没有人找她”
        if (experience.spoke || !windowIntact(records, experience.at))
            return;
        experience.afterKnown = true;
        for (const GroupMessageRecord &record : records)
            if (record.timestamp > experience.at &&
                record.timestamp <= experience.at + ReflectionRules::kAftermathSeconds && callsHer(record))
                ++experience.calledAfter;
    }

    void takeAftermath(ReflectionExperience &experience)
    {
        shownUpTo = std::max(shownUpTo, experience.at);
        for (const GroupMessageRecord &record : records)
        {
            if (record.timestamp <= experience.at)
                continue;
            if (experience.aftermath.size() >= ReflectionRules::kAftermathMessages)
                break;
            experience.aftermath.push_back(take(record));
            shownUpTo = std::max(shownUpTo, record.timestamp);
        }
    }

    // 她没参与的一段群聊：经历现场之后、不是她说的，最近的若干条。要在各次经历之后取
    void takeBystander()
    {
        std::vector<const GroupMessageRecord *> later;
        for (const GroupMessageRecord &record : records)
            if (record.timestamp > shownUpTo && !record.isSelf)
                later.push_back(&record);
        const std::size_t skip = later.size() - std::min(later.size(), ReflectionRules::kBystanderMessages);
        for (std::size_t index = skip; index < later.size(); ++index)
            cut.bystander.push_back(take(*later[index]));
    }

    SceneCut done() { return std::move(cut); }

private:
    bool callsHer(const GroupMessageRecord &record) const
    {
        return !record.isSelf && (record.mentionsBot || (!record.replyToMessageId.empty() &&
                                                         selfMessageIds.count(record.replyToMessageId) != 0));
    }

    // 把一条装进材料：记下原文、说话的人与他说的话
    ReflectionLine take(const GroupMessageRecord &record)
    {
        cut.texts.push_back(record.text);
        if (!record.isSelf && record.userId != 0)
        {
            cut.people[record.userId] = record.nickname;
            // 同一条消息会出现在几次经历的现场里，只记一次
            const std::string key = record.seq != 0 ? "seq:" + std::to_string(record.seq) : "id:" + record.messageId;
            if (heard.insert(key).second)
                cut.utterances.push_back({key, record.userId, record.text});
        }
        return {formatGroupLine(identity, record, replies), record.text};
    }

    const std::vector<GroupMessageRecord> &records;
    const BotIdentity &identity;
    const GroupReplyIndex replies;
    std::set<std::string> selfMessageIds; // 她说过的话的消息号：认“引用她的话”用
    std::set<std::string> heard;
    std::int64_t shownUpTo = 0; // 经历现场覆盖到的时刻
    SceneCut cut;
};
} // namespace

SceneCut cutScene(const std::vector<GroupMessageRecord> &records, const BotIdentity &identity,
                  std::vector<ReflectionExperience> &experiences)
{
    SceneCutter cutter(records, identity);
    for (ReflectionExperience &experience : experiences)
    {
        cutter.countCallsAfterSilence(experience);
        cutter.takeAftermath(experience);
    }
    cutter.takeBystander();
    return cutter.done();
}

std::string materialContextJson(const ReflectionMaterial &material)
{
    nlohmann::json value{{"decision_ids", material.decisionIds},
                         {"material", material.sceneTexts},
                         {"nicknames", material.nicknames},
                         {"present_users", material.presentUsers},
                         {"experiences", material.experiences},
                         {"used", material.used}};
    // 说话人（ADR-044）：新加的一项，读的时候缺了就当作不知道
    if (material.utterances)
    {
        nlohmann::json utterances = nlohmann::json::array();
        for (const KnowledgeUtterance &utterance : *material.utterances)
            utterances.push_back({{"key", utterance.messageKey}, {"user", utterance.speaker}, {"text", utterance.text}});
        value["utterances"] = std::move(utterances);
    }
    // 模型回过、没写进去的部分：没有时不写这两项，存下的请求和以前一样
    if (!material.answer.empty())
    {
        value["answer"] = material.answer;
        value["answered_by"] = material.answeredBy;
    }
    return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool readMaterialContext(const std::string &text, ReflectionMaterial &material)
{
    try
    {
        const nlohmann::json value = nlohmann::json::parse(text);
        if (!value.is_object())
            return false;
        material.decisionIds = value.value("decision_ids", std::vector<std::string>{});
        material.sceneTexts = value.value("material", std::vector<std::string>{});
        material.nicknames = value.value("nicknames", std::vector<std::string>{});
        material.presentUsers = value.value("present_users", std::set<std::uint64_t>{});
        material.experiences = value.value("experiences", std::size_t{0});
        material.answer = value.value("answer", std::string());
        material.answeredBy = value.value("answered_by", std::string());
        material.used = value.value("used", std::map<std::string, std::vector<std::int64_t>>{});
        // ADR-044 之前存下的积压没有说话人：留空（不知道），说话方式与说话形态核对不了，其余照旧
        material.utterances.reset();
        if (const auto utterances = value.find("utterances"); utterances != value.end() && utterances->is_array())
        {
            std::vector<KnowledgeUtterance> heard;
            for (const nlohmann::json &item : *utterances)
                if (item.is_object())
                    heard.push_back({item.value("key", std::string()), item.value("user", std::uint64_t{0}),
                                     item.value("text", std::string())});
            material.utterances = std::move(heard);
        }
        return true;
    }
    catch (const std::exception &)
    {
        return false;
    }
}
} // namespace affect
