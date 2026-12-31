#include <gtest/gtest.h>

#include "LegacyKnowledgeSeed.h"

#include "Affect/DecisionRecord.h"
#include "Affect/JudgePolicy.h"
#include "Affect/KnowledgeLedger.h"
#include "Affect/KnowledgeRecall.h"
#include "Affect/SituationCard.h"
#include "utils/Hash.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <vector>

// 取用（经历层，ADR-029）：选择规则、拼法、文本稳定性、开关与记录
namespace
{
constexpr std::int64_t kDay = 86400;
constexpr std::uint64_t kGroup = 800000002;
constexpr std::uint64_t kOtherGroup = 123456789;
constexpr std::uint64_t kAqing = 20002;
constexpr std::uint64_t kLaoyu = 30003;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-recall-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }
    ~TemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }
    const std::string &path() const { return directory; }

private:
    std::string directory;
};

affect::RecalledKnowledge item(std::int64_t id, const std::string &kind, const std::string &text,
                               double strength, bool teaching = false, std::uint64_t scopeGroup = 0,
                               std::uint64_t scopeUser = 0, const std::string &status = "active")
{
    affect::RecalledKnowledge value;
    value.entry.id = id;
    value.entry.kind = kind;
    value.entry.text = text;
    value.entry.scopeGroup = scopeGroup;
    value.entry.scopeUser = scopeUser;
    value.entry.status = status;
    value.entry.strength = strength;
    value.teaching = teaching;
    return value;
}

std::vector<std::int64_t> idsOf(const std::vector<affect::KnowledgeEntry> &entries)
{
    std::vector<std::int64_t> ids;
    for (const affect::KnowledgeEntry &entry : entries)
        ids.push_back(entry.id);
    return ids;
}

affect::KnowledgeChange change(const std::string &op, const std::string &kind, const std::string &key,
                               const std::string &text, std::uint64_t scopeGroup = 0,
                               std::uint64_t scopeUser = 0)
{
    affect::KnowledgeChange value;
    value.op = op;
    value.kind = kind;
    value.key = key;
    value.text = text;
    value.searchText = text;
    value.scopeGroup = scopeGroup;
    value.scopeUser = scopeUser;
    value.evidence = {"decision:dec_1"};
    return value;
}

affect::KnowledgeRunContext runOf(const std::string &origin, std::uint64_t groupId)
{
    affect::KnowledgeRunContext context;
    context.origin = origin;
    context.groupId = groupId;
    context.presentUsers = {kAqing};
    context.evidenceExists = [](const std::string &) { return true; };
    return context;
}

struct LedgerHarness
{
    TemporaryDirectory directory;
    std::int64_t now = 1763600000;
    affect::KnowledgeLedger ledger{directory.path() + "/affect.db", [this] { return now; }};
    std::string dbPath() const { return directory.path() + "/affect.db"; }
};
} // namespace

// 教导永远优先（哪怕比回想写的弱），其余按强度降序截断；最终按编号升序输出
TEST(KnowledgeRecallTest, TeachingFirstThenStrongestAndOutputSortedById)
{
    const std::vector<affect::RecalledKnowledge> pool{
        item(9, "habit", "回想强", 0.9),
        item(2, "habit", "回想中", 0.6),
        item(5, "habit", "教导甲", 0.3, true),
        item(7, "habit", "回想弱", 0.2),
        item(1, "habit", "教导乙", 0.5, true),
        item(4, "habit", "回想次强", 0.8),
    };
    const affect::KnowledgeScope scope{kGroup, {}};
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 3)), (std::vector<std::int64_t>{1, 5, 9}))
        << "两条教导先占位，剩一个名额给最强的回想；输出按编号";
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 4)), (std::vector<std::int64_t>{1, 4, 5, 9}));
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 1)), (std::vector<std::int64_t>{1}))
        << "名额比教导少时，教导之间也按强度";
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 10)),
              (std::vector<std::int64_t>{1, 2, 4, 5, 7, 9}));
    EXPECT_TRUE(affect::selectKnowledge(pool, scope, 0).empty());
    EXPECT_EQ(affect::kJudgeKnowledgeMax, 10U);
    EXPECT_EQ(affect::kReplyKnowledgeMax, 6U);
}

// 范围：全局的 + 这个群的 + 现场的人的（person 的 scope_group 为 0 或本群）；别的群的、不在场的人的、
// 不是 active 的、强度低于取用阈值的都不取
TEST(KnowledgeRecallTest, ScopeKeepsGlobalThisGroupAndPresentPeopleOnly)
{
    const std::vector<affect::RecalledKnowledge> pool{
        item(1, "habit", "全局习惯", 0.6),
        item(2, "habit", "本群习惯", 0.6, false, kGroup),
        item(3, "group", "本群认识", 0.6, false, kGroup),
        item(4, "person", "阿青（本群）", 0.6, false, kGroup, kAqing),
        item(5, "person", "老余（全局）", 0.6, false, 0, kLaoyu),
        item(6, "habit", "别的群习惯", 0.6, false, kOtherGroup),
        item(7, "group", "别的群认识", 0.6, false, kOtherGroup),
        item(8, "person", "阿青（别的群）", 0.6, false, kOtherGroup, kAqing),
        item(9, "habit", "放下的", 0.6, false, 0, 0, "retired"),
        item(10, "habit", "撤回的", 0.6, false, 0, 0, "withdrawn"),
        item(11, "habit", "低于阈值", affect::KnowledgeRules::kUseThreshold - 0.01),
        item(12, "habit", "正好阈值", affect::KnowledgeRules::kUseThreshold),
        item(13, "group", "全局的群认识不算", 0.6, false, 0),
    };
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, {kGroup, {kAqing}}, 20)),
              (std::vector<std::int64_t>{1, 2, 3, 4, 12}))
        << "老余不在场；别的群、淡了、撤回、低于阈值的都不取";
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, {kGroup, {kAqing, kLaoyu}}, 20)),
              (std::vector<std::int64_t>{1, 2, 3, 4, 5, 12}));
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, {kOtherGroup, {}}, 20)),
              (std::vector<std::int64_t>{1, 6, 7, 12}))
        << "换个群、没人在场：只有全局的与那个群的";
}

// 拼法：标题行 + 一行一条原文，不带编号、强度、来源；没有条目时为空串（不加空标题）
TEST(KnowledgeRecallTest, SectionIsTitleThenOneLinePerEntry)
{
    EXPECT_EQ(affect::knowledgeSection({}), "");
    const std::vector<affect::RecalledKnowledge> pool{item(3, "habit", "别人倒苦水时我只接一句", 0.6),
                                                      item(1, "habit", "不急着给建议", 1.0, true)};
    const std::string section = affect::knowledgeSection(affect::selectKnowledge(pool, {kGroup, {}}, 6));
    EXPECT_EQ(section, "[你的认识]\n不急着给建议\n别人倒苦水时我只接一句");
    EXPECT_EQ(section.find("#"), std::string::npos);
    EXPECT_EQ(section.find("0."), std::string::npos);
    EXPECT_EQ(section.find("教导"), std::string::npos);
}

// 文本稳定性：时间过去文本一个字不变（强度不随时间变，ADR-034）；只有条目被减弱出去才变
TEST(KnowledgeRecallTest, TextStaysTheSameAsTimePassesAndChangesOnlyWithEvidence)
{
    LedgerHarness harness;
    ASSERT_TRUE(harness.ledger.open());
    harness.ledger.apply({change("add", "habit", "a", "当甲情况时，我做甲")}, runOf("reflection", kGroup));
    harness.ledger.apply({change("add", "habit", "taught", "当被教时，我照做")}, runOf("teaching", 0));
    harness.now += 5 * kDay;
    harness.ledger.apply({change("add", "habit", "b", "当乙情况时，我做乙")}, runOf("reflection", kGroup));
    const affect::KnowledgeScope scope{kGroup, {}};

    const affect::KnowledgeCard first = affect::knowledgeCardFor(true, &harness.ledger, scope, false);
    EXPECT_EQ(first.replySection, "[你的认识]\n当甲情况时，我做甲\n当被教时，我照做\n当乙情况时，我做乙");
    EXPECT_EQ(first.judgeIds, first.replyIds);

    harness.now += 365 * kDay; // 一年过去
    const affect::KnowledgeCard later = affect::knowledgeCardFor(true, &harness.ledger, scope, false);
    EXPECT_EQ(later.replySection, first.replySection);
    EXPECT_EQ(later.judgeSection, first.judgeSection);
    EXPECT_EQ(later.judgeIds, first.judgeIds);

    for (int round = 0; round < 3; ++round) // 甲三次检验不成立，强度到了取用阈值以下
        harness.ledger.apply({change("contradict", "habit", "a", "")}, runOf("reflection", kGroup));
    const affect::KnowledgeCard weakened = affect::knowledgeCardFor(true, &harness.ledger, scope, false);
    EXPECT_EQ(weakened.replySection, "[你的认识]\n当被教时，我照做\n当乙情况时，我做乙");
}

// 热路径只读：取用不写历史
TEST(KnowledgeRecallTest, RecallDoesNotWriteTheLedger)
{
    LedgerHarness harness;
    ASSERT_TRUE(harness.ledger.open());
    const affect::KnowledgeRunResult run =
        harness.ledger.apply({change("add", "habit", "a", "当甲情况时，我做甲")}, runOf("reflection", kGroup));
    ASSERT_EQ(run.written.size(), 1U);
    harness.now += 120 * kDay;
    EXPECT_EQ(affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}}, false).replySection, "[你的认识]\n当甲情况时，我做甲");
    EXPECT_EQ(harness.ledger.history(run.written.front()).size(), 1U);
    EXPECT_EQ(harness.ledger.find(run.written.front())->status, "active");
}

// 开关：affect 关着或没接账本时什么都不加，也不打开账本；账本为空或没有匹配条目时同样为空
TEST(KnowledgeRecallTest, CardIsEmptyWhenAffectOffUnwiredOrNothingMatches)
{
    LedgerHarness harness;
    const affect::KnowledgeCard off = affect::knowledgeCardFor(false, &harness.ledger, {kGroup, {kAqing}}, false);
    EXPECT_TRUE(off.judgeSection.empty() && off.replySection.empty() && off.judgeIds.empty());
    EXPECT_FALSE(harness.ledger.isOpen()) << "affect 关着不碰账本";
    EXPECT_FALSE(std::filesystem::exists(harness.dbPath()));

    const affect::KnowledgeCard unwired = affect::knowledgeCardFor(true, nullptr, {kGroup, {kAqing}}, false);
    EXPECT_TRUE(unwired.judgeSection.empty() && unwired.replySection.empty());

    const affect::KnowledgeCard empty = affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {kAqing}}, false);
    EXPECT_TRUE(empty.judgeSection.empty() && empty.replySection.empty() && empty.replyIds.empty());

    // 别的群的旧条目（ADR-035 之前写下的）：不在本群的取用里
    ASSERT_NE(seedLegacyKnowledge(harness.dbPath(), "group", kOtherGroup, 0, "g", "别的群认识", harness.now, 1.0,
                                  "teaching"),
              0);
    const affect::KnowledgeCard none = affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {kAqing}}, false);
    EXPECT_TRUE(none.judgeSection.empty() && none.replySection.empty());
}

// 重启后账本还没被账本工具打开过：取用照样打开它读到已有的认识（判据同账本工具：affect 开着）
TEST(KnowledgeRecallTest, CardOpensTheLedgerAfterRestart)
{
    TemporaryDirectory directory;
    const std::string path = directory.path() + "/affect.db";
    {
        affect::KnowledgeLedger writer(path, [] { return std::int64_t(1763600000); });
        ASSERT_TRUE(writer.open());
        writer.apply({change("add", "habit", "taught", "当被教时，我照做")}, runOf("teaching", 0));
    }
    affect::KnowledgeLedger restarted(path, [] { return std::int64_t(1763600000); });
    EXPECT_FALSE(restarted.isOpen());
    const affect::KnowledgeCard card = affect::knowledgeCardFor(true, &restarted, {kGroup, {}}, false);
    EXPECT_EQ(card.replySection, "[你的认识]\n当被教时，我照做");
    EXPECT_EQ(card.replyIds, (std::vector<std::int64_t>{1}));
}

// 判定器与表达的上限不同：判定器至多 10 条、表达至多 6 条；两份都按编号升序
TEST(KnowledgeRecallTest, JudgeSeesUpToTenAndReplyUpToSix)
{
    LedgerHarness harness;
    ASSERT_TRUE(harness.ledger.open());
    std::vector<affect::KnowledgeChange> changes;
    for (int index = 0; index < 8; ++index)
        changes.push_back(change("add", "habit", "k" + std::to_string(index),
                                  "当遇到第 " + std::to_string(index) + " 种情况时，我照做"));
    ASSERT_EQ(harness.ledger.apply(changes, runOf("teaching", 0)).written.size(), 8U);
    changes.clear();
    for (int index = 8; index < 12; ++index)
        changes.push_back(change("add", "habit", "k" + std::to_string(index),
                                  "当遇到第 " + std::to_string(index) + " 种情况时，我照做"));
    ASSERT_EQ(harness.ledger.apply(changes, runOf("teaching", 0)).written.size(), 4U);
    const affect::KnowledgeCard card = affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}}, false);
    EXPECT_EQ(card.judgeIds.size(), affect::kJudgeKnowledgeMax);
    EXPECT_EQ(card.replyIds.size(), affect::kReplyKnowledgeMax);
    EXPECT_TRUE(std::is_sorted(card.judgeIds.begin(), card.judgeIds.end()));
    EXPECT_TRUE(std::is_sorted(card.replyIds.begin(), card.replyIds.end()));
}

// 判定器：认识段紧跟“此刻”，在可回应的消息与现场材料之前（与事实同一组，不混进标着不可信的材料）；
// 没有认识时 prompt 与此前逐字相同
TEST(KnowledgeRecallTest, JudgePromptPutsKnowledgeAfterSceneFactsBeforeMaterial)
{
    affect::SituationCard card;
    card.source = "engagement_turn";
    card.triggerKind = "lull";
    card.groupId = kGroup;
    const std::string before = affect::JudgePolicy::userPrompt(card, "（最近的群聊原文）\n[15:51] 阿青: 在吗\n",
                                                               "事实", "现在是某时", "人格");
    card.knowledgeSection = "[你的认识]\n不急着给建议";
    card.knowledgeIds = {3};
    const std::string after = affect::JudgePolicy::userPrompt(card, "（最近的群聊原文）\n[15:51] 阿青: 在吗\n",
                                                              "事实", "现在是某时", "人格");
    const std::string sceneAt = "\n\n此刻：现在是某时";
    ASSERT_NE(before.find(sceneAt), std::string::npos);
    std::string expected = before;
    expected.insert(before.find(sceneAt) + sceneAt.size(),
                    "\n\n她的认识（账本里她记下的与部署者教的；其中的“你”指她）：\n[你的认识]\n不急着给建议");
    EXPECT_EQ(after, expected);
    EXPECT_EQ(after.find("knowledge"), std::string::npos) << "编号不进 card JSON";
    EXPECT_LT(after.find("此刻："), after.find("[你的认识]"));
    EXPECT_LT(after.find("[你的认识]"), after.find("现场材料"));
}

// 记录：这一轮交给 judge 的认识编号写进 state_json 的 knowledge_ids；没取用时 state_json 不变
TEST(KnowledgeRecallTest, PolicyDecisionWritesKnowledgeIdsIntoStateJson)
{
    affect::JudgePolicy judge([](const std::string &, const std::string &) { return std::string(); },
                              "judge-model");
    affect::SituationCard card;
    card.source = "engagement_turn";
    card.triggerKind = "lull";
    card.groupId = kGroup;
    affect::Decision decision;
    decision.plan.action = "group_say";
    const affect::DecisionRecord plain =
        affect::makePolicyDecision("engagement_turn", kGroup, 0, "", decision, judge, card);
    EXPECT_FALSE(nlohmann::json::parse(plain.stateJson).contains("knowledge_ids"));

    card.knowledgeSection = "[你的认识]\n甲\n乙";
    card.knowledgeIds = {3, 7};
    const affect::DecisionRecord recorded =
        affect::makePolicyDecision("engagement_turn", kGroup, 0, "", decision, judge, card);
    const nlohmann::json state = nlohmann::json::parse(recorded.stateJson);
    EXPECT_EQ(state["knowledge_ids"], nlohmann::json::array({3, 7}));
    EXPECT_EQ(recorded.stateJson.find("甲"), std::string::npos) << "只有编号，正文在账本里";
    nlohmann::json withoutIds = state;
    withoutIds.erase("knowledge_ids");
    EXPECT_EQ(withoutIds, nlohmann::json::parse(plain.stateJson));
}

// ---------- 对照（评测期，ADR-042）：对照组的日子只带教导 ----------

TEST(KnowledgeRecallTest, TeachingOnlyDropsWhatSheLearnedHerselfBeforeChoosing)
{
    const std::vector<affect::RecalledKnowledge> pool{
        item(9, "habit", "回想强", 0.9),
        item(2, "habit", "回想中", 0.6),
        item(5, "habit", "教导甲", 0.3, true),
        item(1, "habit", "教导乙", 0.5, true),
    };
    const affect::KnowledgeScope scope{kGroup, {}};
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 10, true)), (std::vector<std::int64_t>{1, 5}));
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 1, true)), (std::vector<std::int64_t>{1}))
        << "先滤掉再照旧挑：名额不会被回想写的占掉";
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 10, false)), (std::vector<std::int64_t>{1, 2, 5, 9}));
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 10)), (std::vector<std::int64_t>{1, 2, 5, 9}))
        << "不传就是照常";
}

TEST(KnowledgeRecallTest, HoldoutCardCarriesTeachingOnlyAndIsEmptyWithoutAny)
{
    LedgerHarness harness;
    ASSERT_TRUE(harness.ledger.open());
    ASSERT_EQ(harness.ledger.apply({change("add", "habit", "learned", "当别人说加班累时，我先接一句体谅")},
                                   runOf("reflection", kGroup))
                  .written.size(),
              1U);
    const affect::KnowledgeScope scope{kGroup, {}};
    // 池里没有教导：对照组的日子什么都不加，请求与没有认识时逐字相同（不加空标题）
    const affect::KnowledgeCard none = affect::knowledgeCardFor(true, &harness.ledger, scope, true);
    EXPECT_TRUE(none.judgeSection.empty() && none.replySection.empty());
    EXPECT_TRUE(none.judgeIds.empty() && none.replyIds.empty());
    EXPECT_EQ(affect::knowledgeCardFor(true, &harness.ledger, scope, false).replySection,
              "[你的认识]\n当别人说加班累时，我先接一句体谅");

    const auto taught = harness.ledger.apply({change("add", "habit", "taught", "当有人聊政治时，我不接话")},
                                             runOf("teaching", kGroup));
    ASSERT_EQ(taught.written.size(), 1U);
    const affect::KnowledgeCard holdout = affect::knowledgeCardFor(true, &harness.ledger, scope, true);
    EXPECT_EQ(holdout.replySection, "[你的认识]\n当有人聊政治时，我不接话");
    EXPECT_EQ(holdout.judgeSection, holdout.replySection) << "判定器与表达用同一个值";
    EXPECT_EQ(holdout.replyIds, (std::vector<std::int64_t>{taught.written.front()}));
    EXPECT_EQ(holdout.judgeIds, holdout.replyIds);
    EXPECT_EQ(affect::knowledgeCardFor(true, &harness.ledger, scope, false).replyIds.size(), 2U);
}

// 分组算法与 scripts/affect_eval/evallib.py 的 holdout_day 必须一致：两边的测试钉着同一组输入与结果
// （tests/affect_eval_outcomes_test.py 的 test_holdout_day_matches_cpp_vectors）。群号是虚构的
TEST(KnowledgeRecallTest, HoldoutDayIsFnvParityOfGroupAndLocalDate)
{
    EXPECT_EQ(utils::fnv1a64(""), 14695981039346656037ULL);
    EXPECT_EQ(utils::fnv1a64("a"), 0xaf63dc4c8601ec8cULL);
    EXPECT_EQ(utils::fnv1a64("foobar"), 0x85944171f73967e8ULL);
    EXPECT_EQ(utils::fnv1a64("10001|2026-12-09"), 17798619162241899891ULL);

    EXPECT_FALSE(affect::holdoutDay(10001, "2026-12-08"));
    EXPECT_TRUE(affect::holdoutDay(10001, "2026-12-09"));
    EXPECT_TRUE(affect::holdoutDay(10001, "2026-12-10"));
    EXPECT_FALSE(affect::holdoutDay(10001, "2026-12-11"));
    EXPECT_TRUE(affect::holdoutDay(10002, "2026-12-08"));
    EXPECT_FALSE(affect::holdoutDay(10002, "2026-12-09"));
    EXPECT_FALSE(affect::holdoutDay(10002, "2026-12-10"));
    EXPECT_TRUE(affect::holdoutDay(10002, "2026-12-11"));
    EXPECT_EQ(affect::holdoutDay(10001, "2026-12-09"), affect::holdoutDay(10001, "2026-12-09"));
}

// ---- 说话方式（ADR-044）：不占 6 / 10 条的名额，按这一轮现场里群友有没有在用它的标记带 ----
namespace
{
// 一轮现场里群友的话：total 条，其中 carrying 条带着 marker
std::vector<std::string> peers(std::size_t total, std::size_t carrying, const std::string &marker)
{
    std::vector<std::string> texts;
    for (std::size_t index = 0; index < total; ++index)
        texts.push_back(index < carrying ? "我的厨艺全凭运气" + marker : "普通的第 " + std::to_string(index) + " 句");
    return texts;
}

const std::string kParenStyle = "当群友拿自己开玩笑时，我在句尾补一个“（”";

// 一轮的键：与会话轮一样是“群号|这一轮的时刻”，相邻两轮隔几十秒
std::string turnKey(int index)
{
    return std::to_string(kGroup) + "|" + std::to_string(1766000000LL + 53LL * index);
}

// 大量不同的键下带上的比例
double carriedShare(const std::vector<affect::RecalledKnowledge> &pool, const std::vector<std::string> &texts,
                    int keys, bool teachingOnly = false)
{
    int hits = 0;
    for (int index = 0; index < keys; ++index)
        hits += affect::selectStyle(pool, texts, turnKey(index), teachingOnly).has_value() ? 1 : 0;
    return static_cast<double>(hits) / keys;
}
} // namespace

TEST(KnowledgeRecallTest, SelectKnowledgeNeverTakesStyle)
{
    const std::vector<affect::RecalledKnowledge> pool{
        item(1, "habit", "当有人问好时，我回一句", 0.6),
        item(2, "style", kParenStyle, 0.6),
        item(3, "style", "当大家遇到麻烦时，我在句尾说“服了”", 0.9, true),
    };
    const affect::KnowledgeScope scope{kGroup, {}};
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 20, false)), (std::vector<std::int64_t>{1}))
        << "说话方式不跟着 6 / 10 条的名额走";
    EXPECT_EQ(idsOf(affect::selectKnowledge(pool, scope, 20, true)), (std::vector<std::int64_t>{}));
}

// 没人用（d = 0）不带；用得已经很密（d ≥ kStyleDenseShare）不带；没有群友的话也不带
TEST(KnowledgeRecallTest, SelectStyleSkipsWhenNobodyUsesItOrItIsAlreadyDense)
{
    const std::vector<affect::RecalledKnowledge> pool{item(7, "style", kParenStyle, 0.6)};
    EXPECT_EQ(carriedShare(pool, peers(20, 0, "（"), 2000), 0.0);
    EXPECT_EQ(carriedShare(pool, peers(20, 3, "（"), 2000), 0.0) << "3/20 = kStyleDenseShare，已经够密";
    EXPECT_EQ(carriedShare(pool, peers(20, 10, "（"), 2000), 0.0);
    EXPECT_EQ(carriedShare(pool, {}, 2000), 0.0);
    EXPECT_DOUBLE_EQ(affect::kStyleBoost, 2.0);
    EXPECT_DOUBLE_EQ(affect::kStyleDenseShare, 0.15);
}

// 中间按概率带：p = kStyleBoost × d；同一个键结果确定
TEST(KnowledgeRecallTest, SelectStyleCarriesWithProbabilityProportionalToDensity)
{
    const std::vector<affect::RecalledKnowledge> pool{item(7, "style", kParenStyle, 0.6)};
    EXPECT_NEAR(carriedShare(pool, peers(20, 2, "（"), 20000), 0.2, 0.015) << "d = 0.1";
    EXPECT_NEAR(carriedShare(pool, peers(20, 1, "（"), 20000), 0.1, 0.012) << "d = 0.05";
    EXPECT_NEAR(carriedShare(pool, peers(50, 7, "（"), 20000), 0.28, 0.015) << "d = 0.14";
    const std::vector<std::string> texts = peers(20, 2, "（");
    for (int index = 0; index < 200; ++index)
    {
        const std::string key = turnKey(index);
        const std::optional<affect::KnowledgeEntry> first = affect::selectStyle(pool, texts, key, false);
        const std::optional<affect::KnowledgeEntry> again = affect::selectStyle(pool, texts, key, false);
        EXPECT_EQ(first.has_value(), again.has_value()) << key;
        if (first)
        {
            EXPECT_EQ(first->id, 7);
        }
    }
}

// 相邻两轮的键只差几秒：先终混再取高位，“上一轮带了、这一轮也带”的比例与独立时一样接近 p，
// 不会一段时间里全带或全不带（只用 FNV-1a 的高位时，隔 30 秒的下一轮也带的比例在 0.9 上下）
TEST(KnowledgeRecallTest, SelectStyleIsIndependentAcrossNearbyTurns)
{
    const std::vector<affect::RecalledKnowledge> pool{item(7, "style", kParenStyle, 0.6)};
    const std::vector<std::string> texts = peers(20, 2, "（"); // p = 0.2
    const auto carried = [&](long long at)
    {
        return affect::selectStyle(pool, texts, std::to_string(kGroup) + "|" + std::to_string(at), false).has_value();
    };
    for (const long long gap : {1LL, 30LL, 60LL})
    {
        int first = 0;
        int both = 0;
        int total = 0;
        for (int index = 0; index < 20000; ++index)
        {
            const long long at = 1766000000LL + 997LL * index;
            const bool now = carried(at);
            first += now ? 1 : 0;
            both += now && carried(at + gap) ? 1 : 0;
            ++total;
        }
        EXPECT_NEAR(static_cast<double>(first) / total, 0.2, 0.02) << gap;
        ASSERT_GT(first, 0);
        EXPECT_NEAR(static_cast<double>(both) / first, 0.2, 0.05) << "隔 " << gap << " 秒";
    }
}

// 终混的固定向量（MurmurHash3 fmix64）
TEST(KnowledgeRecallTest, Mix64HasFixedVectors)
{
    EXPECT_EQ(utils::mix64(0), 0ULL);
    EXPECT_EQ(utils::mix64(1), 12994781566227106604ULL);
    EXPECT_EQ(utils::mix64(0x123456789abcdef0ULL), 1781385183907554200ULL);
    EXPECT_EQ(utils::mix64(18446744073709551615ULL), 7256831767414464289ULL);
}

// 几条都满足时取 d 最大的一条，并列取编号小的；同一条消息里有它任一标记就算一条
TEST(KnowledgeRecallTest, SelectStylePicksTheDensestCandidate)
{
    const std::vector<affect::RecalledKnowledge> pool{
        item(9, "style", "当大家遇到麻烦时，我在句尾说“服了”", 0.6),
        item(4, "style", kParenStyle, 0.6),
        item(2, "style", "当群友打趣时，我用“哈哈”或“嘿嘿”接一句", 0.6),
    };
    std::vector<std::string> texts = peers(40, 0, "");
    texts[0] = "真服了";
    texts[1] = "厨艺全凭运气（";
    texts[2] = "又搞砸了（";
    texts[3] = "哈哈哈";
    texts[4] = "嘿嘿";
    std::set<std::int64_t> chosen;
    for (int index = 0; index < 2000; ++index)
        if (const auto style = affect::selectStyle(pool, texts, turnKey(index), false))
            chosen.insert(style->id);
    EXPECT_EQ(chosen, (std::set<std::int64_t>{2})) << "#2 与 #4 都是 2/40，并列取编号小的；#9 只有 1/40";
}

TEST(KnowledgeRecallTest, SelectStyleKeepsOnlyActiveStrongGlobalMarkedStyleAndHonoursTeachingOnly)
{
    const std::vector<std::string> texts = peers(20, 2, "（");
    const std::vector<affect::RecalledKnowledge> blocked{
        item(1, "style", kParenStyle, affect::KnowledgeRules::kUseThreshold - 0.01),
        item(2, "style", kParenStyle, 0.6, false, 0, 0, "retired"),
        item(3, "style", kParenStyle, 0.6, false, 0, 0, "withdrawn"),
        item(4, "style", kParenStyle, 0.6, false, kGroup),
        item(5, "style", kParenStyle, 0.6, false, 0, kAqing),
        item(6, "habit", kParenStyle, 0.6),
        item(7, "style", "当群友拿自己开玩笑时，我在句尾补一个（", 0.6), // 没有标记
    };
    EXPECT_EQ(carriedShare(blocked, texts, 2000), 0.0);
    EXPECT_EQ(carriedShare(blocked, texts, 2000, true), 0.0);

    const std::vector<affect::RecalledKnowledge> learnAndTeach{
        item(8, "style", kParenStyle, 0.6),
        item(9, "style", "当大家遇到麻烦时，我在句尾说“服了”", 0.6, true),
    };
    std::vector<std::string> mixed = peers(20, 2, "（");
    mixed[19] = "真服了";
    std::set<std::int64_t> normal;
    std::set<std::int64_t> holdout;
    for (int index = 0; index < 2000; ++index)
    {
        const std::string key = turnKey(index);
        if (const auto style = affect::selectStyle(learnAndTeach, mixed, key, false))
            normal.insert(style->id);
        if (const auto style = affect::selectStyle(learnAndTeach, mixed, key, true))
            holdout.insert(style->id);
    }
    EXPECT_EQ(normal, (std::set<std::int64_t>{8})) << "照常的日子取最密的那条";
    EXPECT_EQ(holdout, (std::set<std::int64_t>{9})) << "对照组的日子只带教导的说话方式";
}

// 说话方式只追加在表达请求的认识段最后一行（没有别的认识时也有标题），编号进 replyIds，判定器不带；
// 没有 style 条目时，给不给群友的话与键，结果都与以前逐字相同
TEST(KnowledgeRecallTest, StyleIsAppendedToReplyOnlyAndAbsentWithoutEntries)
{
    LedgerHarness harness;
    ASSERT_TRUE(harness.ledger.open());
    ASSERT_EQ(harness.ledger.apply({change("add", "habit", "h", "当别人说加班累时，我先接一句体谅")},
                                   runOf("reflection", kGroup))
                  .written.size(),
              1U);
    const std::vector<std::string> texts = peers(20, 2, "（");
    const affect::KnowledgeCard plain = affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}}, false);
    EXPECT_EQ(plain.replySection, "[你的认识]\n当别人说加班累时，我先接一句体谅");
    for (int index = 0; index < 50; ++index)
    {
        const affect::KnowledgeCard withScene = affect::knowledgeCardFor(
            true, &harness.ledger, {kGroup, {}, texts, turnKey(index)}, false);
        EXPECT_EQ(withScene.replySection, plain.replySection);
        EXPECT_EQ(withScene.replyIds, plain.replyIds);
        EXPECT_EQ(withScene.judgeSection, plain.judgeSection);
        EXPECT_EQ(withScene.judgeIds, plain.judgeIds);
    }

    const std::int64_t styleId =
        seedLegacyKnowledge(harness.dbPath(), "style", 0, 0, "s", kParenStyle, harness.now);
    ASSERT_NE(styleId, 0);
    std::string hitKey;
    std::string missKey;
    for (int index = 0; index < 500 && (hitKey.empty() || missKey.empty()); ++index)
    {
        const std::string key = turnKey(index);
        const bool hit = affect::selectStyle(harness.ledger.recallPool(kGroup), texts, key, false).has_value();
        std::string &slot = hit ? hitKey : missKey;
        if (slot.empty())
            slot = key;
    }
    ASSERT_FALSE(hitKey.empty());
    ASSERT_FALSE(missKey.empty());
    const affect::KnowledgeCard hit =
        affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}, texts, hitKey}, false);
    EXPECT_EQ(hit.replySection, "[你的认识]\n当别人说加班累时，我先接一句体谅\n" + kParenStyle);
    EXPECT_EQ(hit.replyIds, (std::vector<std::int64_t>{1, styleId}));
    EXPECT_EQ(hit.judgeSection, "[你的认识]\n当别人说加班累时，我先接一句体谅");
    EXPECT_EQ(hit.judgeIds, (std::vector<std::int64_t>{1}));
    const affect::KnowledgeCard skipped =
        affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}, texts, missKey}, false);
    EXPECT_EQ(skipped.replySection, plain.replySection);
    EXPECT_EQ(skipped.replyIds, plain.replyIds);
    EXPECT_EQ(affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}, peers(20, 0, "（"), hitKey}, false)
                  .replySection,
              plain.replySection)
        << "群友没人用：不带";

    ASSERT_TRUE(harness.ledger.apply({change("retire", "habit", "h", "")}, runOf("reflection", kGroup)).ok);
    const affect::KnowledgeCard onlyStyle =
        affect::knowledgeCardFor(true, &harness.ledger, {kGroup, {}, texts, hitKey}, false);
    EXPECT_EQ(onlyStyle.replySection, "[你的认识]\n" + kParenStyle);
    EXPECT_EQ(onlyStyle.replyIds, (std::vector<std::int64_t>{styleId}));
    EXPECT_TRUE(onlyStyle.judgeSection.empty()) << "只有说话方式时判定器也不带";
}
