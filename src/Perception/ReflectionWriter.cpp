#include "ReflectionWriter.h"

#include "GroupLineFormat.h"
#include "ReflectionScene.h"
#include "../Affect/DecisionRecorder.h"
#include "../Affect/DecisionStore.h"
#include "../Affect/KnowledgeGuard.h"
#include "../Log/Log.h"
#include "../Memory/GroupCard.h"
#include "../utils/JsonRead.h"
#include "../utils/UniqueId.h"

#include <map>
#include <set>
#include <utility>

namespace affect
{
namespace
{
constexpr const char *kReadingSource = "self_reflection"; // 回想写下的读法在反馈表里的来源

std::string readingText(const FeedbackRecord &feedback)
{
    const nlohmann::json evidence = nlohmann::json::parse(feedback.evidenceJson, nullptr, false);
    return evidence.is_object() ? json_read::valueOr(evidence, "reading", "") : std::string();
}

using ReadingsByDecision = std::map<std::string, std::set<std::string>>;

// 回想给这些经历记过的读法：决策号 → 读法原文
ReadingsByDecision recordedReadings(const DecisionStore &store, const std::vector<std::string> &decisionIds)
{
    ReadingsByDecision recorded;
    for (const std::string &id : decisionIds)
        for (const FeedbackRecord &feedback : store.feedbackFor(id))
            if (feedback.source == kReadingSource)
                recorded[id].insert(readingText(feedback));
    return recorded;
}

// 这条读法是不是不用再记。重新问过模型的，同一次经历记过就算，换了说法也不再记一份；
// 只补写上次剩下的，要同一句才算：一次经历可以有几条读法，上次可能只写成了其中一条
bool alreadyRecorded(const ReadingsByDecision &recorded, const ReflectionReading &reading, bool onlyLeftovers)
{
    const auto found = recorded.find(reading.decisionId);
    if (found == recorded.end())
        return false;
    return !onlyLeftovers || found->second.count(reading.reading) != 0;
}

std::vector<std::string> asEvidence(const std::vector<std::string> &decisionIds)
{
    std::vector<std::string> evidence;
    for (const std::string &id : decisionIds)
        evidence.push_back("decision:" + id);
    return evidence;
}

// 说话方式一次至多新增 kMaxStyleAddsPerRun 条（ADR-044）：多出的丢弃，计入挡掉
void dropExtraStyleAdds(std::vector<KnowledgeChange> &changes, const std::string &head, ReflectionReport &report)
{
    std::size_t styleAdds = 0;
    std::vector<KnowledgeChange> kept;
    for (KnowledgeChange &change : changes)
    {
        const bool addsStyle = change.op == "add" && change.kind == "style";
        if (!addsStyle || ++styleAdds <= ReflectionRules::kMaxStyleAddsPerRun)
            kept.push_back(std::move(change));
    }
    const std::size_t dropped = changes.size() - kept.size();
    changes = std::move(kept);
    if (dropped == 0)
        return;
    report.rejected += dropped;
    LOG_INFO(head + "说话方式一次至多新增 " + std::to_string(ReflectionRules::kMaxStyleAddsPerRun) + " 条，多出的 " +
             std::to_string(dropped) + " 条没收");
}
} // namespace

bool speechShapeHeard(const std::string &value, const std::optional<std::vector<KnowledgeUtterance>> &utterances,
                      std::string &reason)
{
    if (!utterances)
    {
        reason = "不知道材料里的话是谁说的，说话形态核对不了";
        return false;
    }
    std::set<std::string> texts;       // 群友的文字消息，按消息去重
    std::set<std::uint64_t> speakers;  // 说了这些话的群友
    for (const KnowledgeUtterance &utterance : *utterances)
    {
        if (utterance.speaker == 0 || !hasWordsBesideLabels(utterance.text))
            continue;
        texts.insert(utterance.messageKey);
        speakers.insert(utterance.speaker);
    }
    if (texts.size() < ReflectionRules::kMinShapeEvidenceTexts)
    {
        reason = "材料里群友的文字消息只有 " + std::to_string(texts.size()) + " 条，不足 " +
                 std::to_string(ReflectionRules::kMinShapeEvidenceTexts) + " 条，看不出大家通常怎么说话";
        return false;
    }
    if (speakers.size() < KnowledgeGuard::kStyleMinSpeakers)
    {
        reason = "材料里的文字消息只有 " + std::to_string(speakers.size()) + " 个群友在说，不足 " +
                 std::to_string(KnowledgeGuard::kStyleMinSpeakers) + " 个，不算这个群的说话形态";
        return false;
    }
    return KnowledgeGuard::markersHeard(KnowledgeGuard::styleMarkers(value, KnowledgeGuard::MarkerSpan::Whole),
                                        utterances, reason);
}

ReflectionWriter::ReflectionWriter(const DecisionStore &store, DecisionRecorder &recorder, KnowledgeLedger &ledger)
    : store(store), recorder(recorder), ledger(ledger)
{
}

ReflectionOutput ReflectionWriter::write(const ReflectionScene &scene, const ReflectionPlace &place,
                                         const std::string &raw, const ReflectionMaterial &material, ReflectionReport &report)
{
    report.runId = utils::uniqueId("reflect");
    const std::string head = "回想：" + placeLabel(place) + " ";
    std::string error;
    std::optional<ReflectionOutput> output = parseReflection(raw, error);
    if (!output)
    {
        // 模型给了东西但不可用：记日志，这几次经历不再重看（否则会卡在同一批上）
        LOG_WARNING(head + "输出不可用（" + error + "），经历 " + std::to_string(material.experiences) + " 次跳过");
        return {};
    }
    ReflectionOutput unwritten;
    unwritten.readings = writeReadings(output->readings, material, head, report);
    dropExtraStyleAdds(output->changes, head, report);
    if (!writeKnowledge(scene.knowledgeGroup(place.id), output->checks, output->changes, material, head, report))
    {
        unwritten.checks = output->checks;
        unwritten.changes = output->changes;
    }
    unwritten.groupCard = writeCard(scene.cards(), place.id, output->groupCard, material, head, report);
    return unwritten;
}

// 结果写成了、游标却没推过去（进度没写进库就重启，或群卡与积压都写不进）时，同一批经历会再回想一遍：
// 已经有的读法与检验不再记，不然一次经历会把强度改两遍
std::vector<ReflectionReading> ReflectionWriter::writeReadings(const std::vector<ReflectionReading> &readings,
                                                               const ReflectionMaterial &material,
                                                               const std::string &head, ReflectionReport &report)
{
    std::vector<ReflectionReading> unwritten;
    const ReadingsByDecision recorded = recordedReadings(store, material.decisionIds);
    const bool onlyLeftovers = !material.answer.empty(); // 模型上次就回了，这次只补写剩下的
    for (const ReflectionReading &reading : readings)
    {
        std::string reason;
        if (!checkReading(reading, material.decisionIds, material.sceneTexts, reason))
        {
            ++report.rejected;
            LOG_INFO(head + "一条读法没收（" + reason + "）");
            continue;
        }
        if (alreadyRecorded(recorded, reading, onlyLeftovers))
            continue;
        FeedbackRecord feedback;
        feedback.decisionId = reading.decisionId;
        feedback.source = kReadingSource;
        feedback.status = "known";
        feedback.confidence = reading.confidence;
        feedback.evidenceJson = nlohmann::json{{"reading", reading.reading},
                                               {"polarity", reading.polarity},
                                               {"run_id", report.runId},
                                               {"model", report.modelLabel}}
                                    .dump();
        if (recorder.recordFeedback(std::move(feedback)))
            ++report.readings;
        else
            unwritten.push_back(reading);
    }
    return unwritten;
}

std::vector<KnowledgeChange> ReflectionWriter::checkChanges(const std::vector<ReflectionCheck> &checks,
                                                            const ReflectionMaterial &material,
                                                            const std::string &head, ReflectionReport &report) const
{
    std::vector<KnowledgeChange> changes;
    std::set<std::pair<std::int64_t, std::string>> seen; // 一次经历对一条认识只算一次
    for (const ReflectionCheck &check : checks)
    {
        std::string reason;
        if (!checkCheck(check, material.used, reason))
        {
            ++report.rejected;
            LOG_INFO(head + "一条检验没收（" + reason + "）");
            continue;
        }
        if (check.result == "n/a" || !seen.insert({check.id, check.decisionId}).second)
            continue; // 用不上、看不出的不记；重复的只算第一条
        if (ledger.alreadyChecked(check.id, check.decisionId))
            continue;
        KnowledgeChange change;
        change.op = check.result == "held" ? "confirm" : "contradict";
        change.targetId = check.id;
        change.evidence.push_back("decision:" + check.decisionId);
        changes.push_back(std::move(change));
    }
    return changes;
}

bool ReflectionWriter::writeKnowledge(std::uint64_t knowledgeGroup, const std::vector<ReflectionCheck> &checks,
                                      const std::vector<KnowledgeChange> &authored,
                                      const ReflectionMaterial &material, const std::string &head,
                                      ReflectionReport &report)
{
    // 检验排在前面：同一条既检验不成立、又被她改写或放下时，先记检验，改写、放下的结果是最后的状态
    std::vector<KnowledgeChange> changes = checkChanges(checks, material, head, report);
    for (KnowledgeChange change : authored)
    {
        // 只有新增要 key；改写、放下没写编号的由账本挡下，不拿正文去碰旧条目的 key
        if (change.op == "add" && change.key.empty())
            change.key = reflectionKey(change.text);
        // 没写依据就按这次看的经历算：改动确实出自它们
        if (change.evidence.empty())
            change.evidence = asEvidence(material.decisionIds);
        changes.push_back(std::move(change));
    }
    if (changes.empty())
        return true;

    KnowledgeRunContext context;
    context.origin = "reflection";
    context.groupId = knowledgeGroup;
    context.presentUsers = material.presentUsers;
    context.material = material.sceneTexts;
    context.utterances = material.utterances;
    context.presentNicknames = material.nicknames;
    context.evidenceExists = evidenceCheckerFor(store);
    context.runId = report.runId;
    context.note = {{"by", "reflection"}, {"model", report.modelLabel}};
    const KnowledgeRunResult result = ledger.apply(changes, context);
    for (const std::string &applied : result.applied)
        ++(applied == "confirm" || applied == "contradict" ? report.checked : report.written);
    report.rejected += result.rejected.size();
    if (!result.ok)
        LOG_WARNING(head + "账本写入失败：" + result.error);
    return result.ok;
}

// 群卡（ADR-036）：关于这个群的事实。没有卡片（这种场合没有，或没接）、长期记忆关着：模型给了也不写、不算挡掉
std::vector<ReflectionGroupFact> ReflectionWriter::writeCard(GroupCards *cards, std::uint64_t cardId,
                                                             const std::vector<ReflectionGroupFact> &facts,
                                                             const ReflectionMaterial &material,
                                                             const std::string &head, ReflectionReport &report)
{
    std::vector<ReflectionGroupFact> unwritten;
    if (cards == nullptr || !cards->enabled())
        return unwritten;
    for (const ReflectionGroupFact &fact : facts)
    {
        std::string reason;
        switch (writeCardItem(*cards, cardId, fact, material, reason))
        {
        case CardWrite::Written:
            ++report.cardWritten;
            break;
        case CardWrite::Rejected:
            ++report.rejected;
            LOG_INFO(head + "群卡一项没收（" + KnowledgeGuard::reasonForLog(reason) + "）");
            break;
        case CardWrite::Failed:
            LOG_WARNING(head + "群卡一项没写进库");
            unwritten.push_back(fact);
            break;
        }
    }
    return unwritten;
}

// 形状护栏在 GroupCards::write，这里多挡证据不够的说话形态、照抄与点名。
// 不通过的整项不写，已有的值不动（不替它删词改写）
ReflectionWriter::CardWrite ReflectionWriter::writeCardItem(GroupCards &cards, std::uint64_t cardId,
                                                            const ReflectionGroupFact &fact,
                                                            const ReflectionMaterial &material, std::string &reason)
{
    if (isSpeechShapeAttribute(fact.attribute) && !speechShapeHeard(fact.value, material.utterances, reason))
        return CardWrite::Rejected;
    const std::string whole = fact.attribute + fact.value;
    if (utils::quotesMaterial(whole, material.sceneTexts))
    {
        reason = "照抄了群聊原文";
        return CardWrite::Rejected;
    }
    if (KnowledgeGuard::mentionsNickname(whole, material.nicknames))
    {
        reason = "写了在场的人";
        return CardWrite::Rejected;
    }
    const GroupCards::WriteResult written = cards.write(cardId, fact.attribute, fact.value);
    if (written.ok)
        return CardWrite::Written;
    reason = written.error;
    return written.storageFailed ? CardWrite::Failed : CardWrite::Rejected;
}
} // namespace affect
