#include <gtest/gtest.h>

#include "Action/KnowledgeAction.h"
#include "Affect/BehaviorPlan.h"
#include "Affect/DecisionRecord.h"
#include "Affect/DecisionRecorder.h"
#include "Affect/DecisionStore.h"
#include "Affect/InTheMoment.h"
#include "Affect/KnowledgeGuard.h"
#include "Affect/KnowledgeLedger.h"
#include "Perception/ReflectionService.h"
#include "Tool/ActionTool.h"
#include "Tool/ToolRegistry.h"
#include "utils/LocalDate.h"

#include "LegacyKnowledgeSeed.h"

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <vector>

// 经历层 E2（ADR-028）：认识账本、代码校验、当场察觉、管理员私聊里的账本工具
namespace
{
constexpr std::int64_t kDay = 86400;
constexpr std::uint64_t kGroup = 800000002;
constexpr std::uint64_t kOtherGroup = 123456789;
constexpr std::uint64_t kManager = 10001;
constexpr std::uint64_t kAqing = 20002;
constexpr std::uint64_t kLaoyu = 30003;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-knowledge-XXXXXX";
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

struct LedgerHarness
{
    TemporaryDirectory directory;
    std::int64_t now = 1763600000; // 2025-11-20 前后，具体值无关
    affect::KnowledgeLedger ledger{directory.path() + "/affect.db", [this] { return now; }};

    LedgerHarness() { EXPECT_TRUE(ledger.open()); }

    affect::KnowledgeRunContext teaching(std::uint64_t groupId = 0) const
    {
        affect::KnowledgeRunContext context;
        context.origin = "teaching";
        context.groupId = groupId;
        context.evidenceExists = [](const std::string &) { return true; };
        return context;
    }
    affect::KnowledgeRunContext reflection(std::uint64_t groupId = kGroup) const
    {
        affect::KnowledgeRunContext context;
        context.origin = "reflection";
        context.groupId = groupId;
        context.presentUsers = {kAqing};
        context.evidenceExists = [](const std::string &id) { return id != "decision:missing"; };
        return context;
    }
};

std::string repeated(const std::string &unit, int count)
{
    std::string value;
    for (int i = 0; i < count; ++i)
        value += unit;
    return value;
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

std::vector<std::string> columnsOf(const std::string &path, const std::string &table)
{
    std::vector<std::string> columns;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK)
        return columns;
    sqlite3_stmt *statement = nullptr;
    const std::string sql = "PRAGMA table_info(" + table + ");";
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK)
        while (sqlite3_step(statement) == SQLITE_ROW)
            columns.emplace_back(reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)));
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return columns;
}

// 库里所有文本（两张账本表的全部文本列），用来查有没有群友原文
std::string allLedgerText(const std::string &path)
{
    std::string all;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK)
        return all;
    for (const char *sql : {"SELECT kind || key || text || search_text || status FROM affect_knowledge;",
                            "SELECT text || search_text || change || origin || evidence_json || run_id"
                            " FROM affect_knowledge_history;"})
    {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK)
            while (sqlite3_step(statement) == SQLITE_ROW)
                all += reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    return all;
}

std::size_t historyRowCount(const std::string &path)
{
    sqlite3 *db = nullptr;
    std::size_t count = 0;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK)
        return count;
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM affect_knowledge_history;", -1, &statement,
                           nullptr) == SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW)
        count = static_cast<std::size_t>(sqlite3_column_int64(statement, 0));
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return count;
}

// 账本工具的一次调用（管理员私聊里的管理员）：只取回灌给模型的那段文字
std::string call(Action &action, const nlohmann::json &arguments)
{
    const ActionResult result = action.execute(arguments, ActionContext{kManager, 77, "原话不进账本"});
    EXPECT_FALSE(result.terminal) << "结果回灌模型，由她用自己的话回复";
    return result.content;
}

std::string ledgerPath(const LedgerHarness &harness)
{
    return harness.directory.path() + "/affect.db";
}

const Live<AffectOptions> &affectOn()
{
    static const Live<AffectOptions> live{AffectOptions{true}};
    return live;
}
} // namespace

// ---------- 表与延迟打开 ----------

TEST(KnowledgeLedgerTest, OpensLazilyAndCreatesBothTablesIdempotently)
{
    TemporaryDirectory directory;
    const std::string path = directory.path() + "/affect.db";
    affect::KnowledgeLedger ledger(path);
    EXPECT_FALSE(ledger.isOpen());
    EXPECT_FALSE(std::filesystem::exists(path)) << "构造时不碰数据库";
    EXPECT_TRUE(ledger.query({}).empty());
    EXPECT_FALSE(ledger.apply({change("add", "habit", "k", "一句")}, {}).ok) << "未打开不写";

    ASSERT_TRUE(ledger.open());
    ASSERT_TRUE(ledger.open()) << "幂等";
    affect::KnowledgeLedger second(path);
    ASSERT_TRUE(second.open()) << "再建一次表也没问题（CREATE TABLE IF NOT EXISTS）";

    EXPECT_EQ(columnsOf(path, "affect_knowledge"),
              (std::vector<std::string>{"id", "kind", "scope_group", "scope_user", "key", "text",
                                        "search_text", "strength", "status", "version", "created_at",
                                        "updated_at", "last_confirmed_at"}));
    EXPECT_EQ(columnsOf(path, "affect_knowledge_history"),
              (std::vector<std::string>{"id", "knowledge_id", "version", "text", "search_text",
                                        "strength", "status", "change", "origin", "evidence_json",
                                        "run_id", "created_at"}));
}

// ---------- 版本与历史 ----------

TEST(KnowledgeLedgerTest, EveryChangeBumpsVersionAndAppendsHistory)
{
    LedgerHarness harness;
    const affect::KnowledgeRunResult added = harness.ledger.apply(
        {change("add", "habit", "venting", "当别人倒苦水时，我只接一句体谅的话")}, harness.reflection());
    ASSERT_TRUE(added.ok);
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();
    auto entry = harness.ledger.find(id);
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->version, 1);
    EXPECT_EQ(entry->status, "active");
    EXPECT_DOUBLE_EQ(entry->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(entry->lastConfirmedAt, harness.now);

    harness.now += 60;
    ASSERT_TRUE(harness.ledger.apply({change("confirm", "habit", "venting", "")}, harness.reflection()).ok);
    EXPECT_EQ(harness.ledger.find(id)->lastConfirmedAt, harness.now) << "检验成立算一次印证";
    harness.now += 60;
    ASSERT_TRUE(harness.ledger.apply(
        {change("modify", "habit", "venting", "当别人倒苦水时，我先听着，不急着给建议")}, harness.reflection()).ok);
    harness.now += 60;
    ASSERT_TRUE(harness.ledger.apply({change("contradict", "habit", "venting", "")}, harness.reflection()).ok);

    entry = harness.ledger.find(id);
    EXPECT_EQ(entry->version, 4);
    EXPECT_EQ(entry->text, "当别人倒苦水时，我先听着，不急着给建议");
    EXPECT_NEAR(entry->strength, 0.5, 1e-9) << "0.6 → 0.7（成立 +0.1）→ 0.7（改写不降）→ 0.5（不成立 −0.2）";
    EXPECT_EQ(entry->status, "active") << "不成立只降强度";
    const auto rows = harness.ledger.history(id);
    ASSERT_EQ(rows.size(), 4U);
    EXPECT_EQ(rows[0].change, "contradict");
    EXPECT_EQ(rows[1].change, "modify");
    EXPECT_EQ(rows[2].change, "confirm");
    EXPECT_EQ(rows[3].change, "add");
    EXPECT_EQ(rows[3].text, "当别人倒苦水时，我只接一句体谅的话") << "历史保留旧正文";
    for (const auto &row : rows)
        EXPECT_EQ(row.origin, "reflection");
    EXPECT_NE(rows[0].runId, rows[1].runId) << "每次运行一个运行号";
    EXPECT_NE(rows[3].evidenceJson.find("decision:dec_1"), std::string::npos);

    // 回想“新增”已有的 key：同一句原样再写不算数（强度只随检验变，ADR-040），不同的算改写
    const auto same = harness.ledger.apply(
        {change("add", "habit", "venting", "当别人倒苦水时，我先听着，不急着给建议")}, harness.reflection());
    ASSERT_EQ(same.rejected.size(), 1U);
    EXPECT_EQ(same.rejected.front().reason, "这一条已经有了（#" + std::to_string(id) + "）");
    EXPECT_EQ(harness.ledger.history(id).size(), 4U);

    // 旧的操作名不再收；撤回是部署者的事，她自己用放下
    for (const char *op : {"strengthen", "weaken"})
        EXPECT_EQ(harness.ledger.apply({change(op, "habit", "venting", "")}, harness.reflection())
                      .rejected.front().reason,
                  "op 只能是 add / modify / retire / withdraw / confirm / contradict");
    EXPECT_EQ(harness.ledger.apply({change("withdraw", "habit", "venting", "")}, harness.reflection())
                  .rejected.front().reason,
              "撤回是部署者的事；她自己放下用 retire");
    EXPECT_EQ(harness.ledger.apply({change("retire", "habit", "venting", "")}, harness.teaching())
                  .rejected.front().reason,
              "检验与放下只在回想里做");

    // 放下之后不再检验；历史留着
    ASSERT_EQ(harness.ledger.apply({change("retire", "habit", "venting", "")}, harness.reflection()).written.size(),
              1U);
    EXPECT_EQ(harness.ledger.find(id)->status, "retired");
    EXPECT_EQ(harness.ledger.history(id).front().change, "retire");
    const auto again = harness.ledger.apply({change("confirm", "habit", "venting", "")}, harness.reflection());
    ASSERT_EQ(again.rejected.size(), 1U);
    EXPECT_EQ(again.rejected.front().reason, "这一条已经放下了");
    EXPECT_EQ(harness.ledger.history(id).size(), 5U);
}

// 理由（why）写进只增不删的历史：不能长期保存时只丢掉理由，那一条照常写入（#47）
TEST(KnowledgeLedgerTest, ReasonThatMustNotBeKeptIsDroppedAlone)
{
    LedgerHarness harness;
    affect::KnowledgeRunContext context = harness.reflection();
    context.material = {"我们部门天天没活干，被边缘化了"};
    affect::KnowledgeChange quoted = change("add", "habit", "a", "当有人抱怨工作时，我先听着");
    quoted.why = "他说部门天天没活干，被边缘化了";
    affect::KnowledgeChange numbered = change("add", "habit", "b", "当有人问好时，我回一句");
    numbered.why = "138 0013 8000 那位常问好";
    affect::KnowledgeChange fine = change("add", "habit", "c", "当有人道谢时，我说不客气");
    fine.why = "2026-12-30 那次接得自然";
    const auto result = harness.ledger.apply({quoted, numbered, fine}, context);
    ASSERT_EQ(result.written.size(), 3U) << "认识照常写入";

    const auto evidenceOf = [&harness](std::int64_t id)
    { return nlohmann::json::parse(harness.ledger.history(id).front().evidenceJson); };
    EXPECT_FALSE(evidenceOf(result.written[0]).contains("why"));
    EXPECT_FALSE(evidenceOf(result.written[1]).contains("why"));
    EXPECT_EQ(evidenceOf(result.written[2]).value("why", ""), "2026-12-30 那次接得自然");
    const std::string stored = allLedgerText(ledgerPath(harness));
    EXPECT_EQ(stored.find("边缘化"), std::string::npos);
    EXPECT_EQ(stored.find("8000"), std::string::npos);

    // 整理没有现场材料：理由至少查长数字，合并出来的和被并掉的都不带
    affect::KnowledgeChange tidy;
    tidy.op = "merge";
    tidy.kind = "habit";
    tidy.key = "m";
    tidy.text = "当有人打招呼或道谢时，我回一句";
    tidy.searchText = "招呼 道谢";
    tidy.why = "都是 1380013 8000 引出来的";
    tidy.mergeFrom = {result.written[1], result.written[2]};
    affect::KnowledgeRunContext consolidation;
    consolidation.origin = "consolidation";
    const auto merged = harness.ledger.apply({tidy}, consolidation);
    ASSERT_EQ(merged.written.size(), 1U) << merged.rejected.front().reason;
    EXPECT_FALSE(evidenceOf(merged.written.front()).contains("why"));
    EXPECT_FALSE(evidenceOf(result.written[1]).contains("why"));
}

namespace
{
const std::string kFirstWording = "当别人倒苦水时，我先接一句体谅";
const std::string kSecondWording = "当别人倒苦水时，我先听他说完";

affect::KnowledgeChange reflectedAdd(const std::string &text)
{
    return change("add", "habit", affect::reflectionKey(text), text);
}

affect::KnowledgeChange rewriteOf(std::int64_t id, const std::string &text)
{
    affect::KnowledgeChange value = change("modify", "", "", text);
    value.targetId = id;
    return value;
}

std::vector<std::string> activeTexts(const affect::KnowledgeLedger &ledger)
{
    std::vector<std::string> texts;
    for (const affect::RecalledKnowledge &item : ledger.allActive())
        texts.push_back(item.entry.text);
    return texts;
}
} // namespace

// “是不是同一句”看当前正文（#39）：改写过的条目，旧句子再来是新的一条，新句子再来认得出是它
TEST(KnowledgeLedgerTest, SameSentenceIsJudgedByTheCurrentTextAfterARewrite)
{
    LedgerHarness harness;
    const std::int64_t id = harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection()).written.front();
    ASSERT_EQ(harness.ledger.apply({rewriteOf(id, kSecondWording)}, harness.reflection()).written.size(), 1U);

    const auto second = harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.reflection());
    ASSERT_EQ(second.rejected.size(), 1U);
    EXPECT_EQ(second.rejected.front().reason, "这一条已经有了（#" + std::to_string(id) + "）");

    const auto first = harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection());
    ASSERT_EQ(first.applied, (std::vector<std::string>{"add"}));
    EXPECT_NE(first.written.front(), id);
    EXPECT_EQ(activeTexts(harness.ledger), (std::vector<std::string>{kSecondWording, kFirstWording}));
}

// 模拟旧版本留下的行：正文早已改写，key 还是旧句子的哈希。不用迁移，两句都认得对
TEST(KnowledgeLedgerTest, RowsRewrittenByOlderVersionsNeedNoMigration)
{
    LedgerHarness harness;
    const std::int64_t old = seedLegacyKnowledge(ledgerPath(harness), "habit", 0, 0,
                                                 affect::reflectionKey(kFirstWording), kSecondWording, harness.now);
    ASSERT_NE(old, 0);
    EXPECT_EQ(harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.reflection()).rejected.size(), 1U);
    const auto first = harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection());
    ASSERT_EQ(first.applied, (std::vector<std::string>{"add"})) << "key 撞上旧行也写得进去";
    EXPECT_EQ(activeTexts(harness.ledger), (std::vector<std::string>{kSecondWording, kFirstWording}));

    // 整理合成的正文碰上旧 key 也一样：不会把那一行改回旧句子
    LedgerHarness other;
    const std::int64_t rewritten = seedLegacyKnowledge(ledgerPath(other), "habit", 0, 0,
                                                       affect::reflectionKey(kFirstWording), kSecondWording, other.now);
    const std::int64_t source =
        seedLegacyKnowledge(ledgerPath(other), "habit", kGroup, 0, "scoped", "这个群里先体谅", other.now);
    affect::KnowledgeChange merge = reflectedAdd(kFirstWording);
    merge.op = "merge";
    merge.mergeFrom = {source};
    merge.evidence.clear();
    affect::KnowledgeRunContext consolidation;
    consolidation.origin = "consolidation";
    const auto merged = other.ledger.apply({merge}, consolidation);
    ASSERT_EQ(merged.written.size(), 1U) << merged.rejected.front().reason;
    EXPECT_NE(merged.written.front(), rewritten);
    EXPECT_EQ(other.ledger.find(rewritten)->text, kSecondWording);
}

// 回想与教导用同一个规则：一方写过的句子，另一方再写认得出是同一条；教导过的回想动不了
TEST(KnowledgeLedgerTest, TeachingAndReflectionRecogniseEachOthersSentences)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());
    call(remember, {{"text", kFirstWording}});
    const std::int64_t taught = harness.ledger.allActive().front().entry.id;
    const auto echoed = harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection());
    ASSERT_EQ(echoed.rejected.size(), 1U);
    EXPECT_EQ(echoed.rejected.front().reason, "教导过的认识，回想不能改");

    const std::int64_t learned =
        harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.reflection()).written.front();
    EXPECT_NE(call(remember, {{"text", kSecondWording}}).find("#" + std::to_string(learned)), std::string::npos);
    EXPECT_EQ(harness.ledger.authorOf(learned), "teaching");
    EXPECT_DOUBLE_EQ(harness.ledger.find(learned)->strength, affect::KnowledgeRules::kTeachingStrength);
    EXPECT_EQ(harness.ledger.allActive().size(), 2U);
    EXPECT_NE(taught, learned);
}

// 不在用的条目再写同一句，与改动之前一致：她放下的重新启用；部署者撤回的，回想动不了、再教一遍才回来
TEST(KnowledgeLedgerTest, WritingARetiredOrWithdrawnSentenceAgainBehavesAsBefore)
{
    LedgerHarness harness;
    const std::int64_t retired =
        harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection()).written.front();
    affect::KnowledgeChange retire = change("retire", "", "", "");
    retire.targetId = retired;
    ASSERT_EQ(harness.ledger.apply({retire}, harness.reflection()).written.size(), 1U);
    const auto back = harness.ledger.apply({reflectedAdd(kFirstWording)}, harness.reflection());
    EXPECT_EQ(back.written, (std::vector<std::int64_t>{retired}));
    EXPECT_EQ(back.applied, (std::vector<std::string>{"modify"}));
    EXPECT_EQ(harness.ledger.find(retired)->status, "active");

    const std::int64_t withdrawn =
        harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.reflection()).written.front();
    affect::KnowledgeChange withdraw = change("withdraw", "", "", "");
    withdraw.targetId = withdrawn;
    ASSERT_EQ(harness.ledger.apply({withdraw}, harness.teaching()).written.size(), 1U);
    const auto refused = harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.reflection());
    ASSERT_EQ(refused.rejected.size(), 1U);
    EXPECT_EQ(refused.rejected.front().reason, "教导过的认识，回想不能改");
    EXPECT_EQ(harness.ledger.find(withdrawn)->status, "withdrawn");
    const auto taught = harness.ledger.apply({reflectedAdd(kSecondWording)}, harness.teaching());
    EXPECT_EQ(taught.written, (std::vector<std::int64_t>{withdrawn}));
    EXPECT_EQ(harness.ledger.find(withdrawn)->status, "active");
}

// 检验（ADR-040）：一条检验对应一次经历；与她写的改动分开计数；强度有上下限
TEST(KnowledgeLedgerTest, ChecksNeedOneDecisionAreCountedApartAndStayWithinBounds)
{
    LedgerHarness harness;
    const auto added = harness.ledger.apply({change("add", "habit", "a", "当甲情况时，我做甲")}, harness.reflection());
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();

    affect::KnowledgeChange twoDecisions = change("confirm", "habit", "a", "");
    twoDecisions.evidence = {"decision:dec_1", "decision:dec_2"};
    affect::KnowledgeChange byFeedback = change("contradict", "habit", "a", "");
    byFeedback.evidence = {"feedback:f_1"};
    const auto shaped = harness.ledger.apply({twoDecisions, byFeedback}, harness.reflection());
    ASSERT_EQ(shaped.rejected.size(), 2U);
    EXPECT_EQ(shaped.rejected[0].reason, "检验要指明是哪一次经历");
    EXPECT_EQ(shaped.rejected[1].reason, "检验要指明是哪一次经历");

    // 8 条她写的改动之外，检验照收
    std::vector<affect::KnowledgeChange> batch;
    affect::KnowledgeChange byId;
    byId.op = "confirm";
    byId.targetId = id;
    byId.evidence = {"decision:dec_1"};
    batch.push_back(byId);
    batch.push_back(byId);
    for (int i = 0; i < 8; ++i)
        batch.push_back(change("add", "habit", "n" + std::to_string(i),
                               "当遇到第 " + std::to_string(i) + " 种情况时，我照第 " + std::to_string(i) + " 种做"));
    const auto mixed = harness.ledger.apply(batch, harness.reflection());
    EXPECT_TRUE(mixed.rejected.empty());
    EXPECT_EQ(mixed.written.size(), 10U);
    EXPECT_NEAR(harness.ledger.find(id)->strength, 0.8, 1e-9);

    // 上限 1.0、下限 0.1
    for (int round = 0; round < 5; ++round)
        harness.ledger.apply({byId}, harness.reflection());
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, affect::KnowledgeRules::kMaxStrength);
    byId.op = "contradict";
    for (int round = 0; round < 8; ++round)
        harness.ledger.apply({byId}, harness.reflection());
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, affect::KnowledgeRules::kMinStrength);
    EXPECT_EQ(harness.ledger.find(id)->status, "active");

    // 取用池带检验记录；改写不清零，强度也不抬回初始值（ADR-042：改几个字不该把不成立的记录洗掉）
    auto pool = harness.ledger.recallPool(kGroup);
    auto found = std::find_if(pool.begin(), pool.end(), [id](const auto &item) { return item.entry.id == id; });
    ASSERT_NE(found, pool.end());
    EXPECT_EQ(found->held, 7);
    EXPECT_EQ(found->failed, 8);
    ASSERT_EQ(harness.ledger.apply({change("modify", "habit", "a", "当甲情况且人少时，我做甲")}, harness.reflection())
                  .written.size(),
              1U);
    pool = harness.ledger.recallPool(kGroup);
    found = std::find_if(pool.begin(), pool.end(), [id](const auto &item) { return item.entry.id == id; });
    ASSERT_NE(found, pool.end());
    EXPECT_EQ(found->held, 7);
    EXPECT_EQ(found->failed, 8);
    EXPECT_DOUBLE_EQ(found->entry.strength, affect::KnowledgeRules::kMinStrength);
    EXPECT_EQ(found->entry.text, "当甲情况且人少时，我做甲");
}

// ---------- 整理（S5，ADR-041）：合并成一条全局模板，旧的放下并记下去向 ----------

namespace
{
affect::KnowledgeRunContext consolidation()
{
    affect::KnowledgeRunContext context;
    context.origin = "consolidation";
    return context;
}

affect::KnowledgeChange merge(std::vector<std::int64_t> from, const std::string &text)
{
    affect::KnowledgeChange value;
    value.op = "merge";
    value.kind = "habit";
    value.key = "m_" + std::to_string(from.empty() ? 0 : from.front());
    value.text = text;
    value.searchText = text;
    value.mergeFrom = std::move(from);
    return value;
}
} // namespace

TEST(KnowledgeLedgerTest, MergeWritesOneGlobalEntryRetiresTheSourcesAndRollsBackAsOneRun)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    // 两条说的是一件事的旧条目：一条挂在某个群上、不是模板；一条全局
    const std::int64_t scoped =
        seedLegacyKnowledge(path, "habit", kGroup, 0, "old_scoped", "我在群里发长段分析时多半没人接", harness.now, 0.8);
    const std::int64_t global =
        seedLegacyKnowledge(path, "habit", 0, 0, "old_global", "抛出的分析多数没人接，说完放着就行", harness.now, 0.6);
    ASSERT_NE(scoped, 0);
    ASSERT_NE(global, 0);
    harness.ledger.apply({change("confirm", "habit", "old_global", "")}, harness.reflection()); // 0.6 → 0.7
    harness.now += 60;

    const auto result = harness.ledger.apply({merge({scoped, global}, "当我想发长段分析时，我先说短的一句")},
                                             consolidation());
    ASSERT_TRUE(result.ok);
    ASSERT_TRUE(result.rejected.empty()) << result.rejected.front().reason;
    ASSERT_EQ(result.written.size(), 1U);
    EXPECT_EQ(result.applied.front(), "merge");
    const std::int64_t merged = result.written.front();

    const auto entry = harness.ledger.find(merged);
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->kind, "habit");
    EXPECT_EQ(entry->scopeGroup, 0U) << "合并出来的一律全局";
    EXPECT_EQ(entry->scopeUser, 0U);
    EXPECT_EQ(entry->status, "active");
    EXPECT_NEAR(entry->strength, 0.8, 1e-9) << "强度取被合并条目里最高的";
    EXPECT_EQ(harness.ledger.authorOf(merged), "consolidation");
    const auto mergedHistory = harness.ledger.history(merged);
    ASSERT_EQ(mergedHistory.size(), 1U);
    EXPECT_EQ(mergedHistory.front().change, "merge");
    EXPECT_EQ(mergedHistory.front().origin, "consolidation");
    EXPECT_EQ(nlohmann::json::parse(mergedHistory.front().evidenceJson).value("merged_from", std::vector<std::int64_t>{}),
              (std::vector<std::int64_t>{scoped, global}));

    for (const std::int64_t source : {scoped, global})
    {
        EXPECT_EQ(harness.ledger.find(source)->status, "retired");
        const auto rows = harness.ledger.history(source);
        EXPECT_EQ(rows.front().change, "retire");
        EXPECT_EQ(rows.front().runId, result.runId);
        EXPECT_EQ(nlohmann::json::parse(rows.front().evidenceJson).value("merged_into", std::int64_t{0}), merged);
    }
    // 取用池里只剩新的一条，检验记录从零数
    const auto pool = harness.ledger.recallPool(kGroup);
    ASSERT_EQ(pool.size(), 1U);
    EXPECT_EQ(pool.front().entry.id, merged);
    EXPECT_EQ(pool.front().held, 0);
    // 她之后照常检验、改写这一条
    EXPECT_EQ(harness.ledger.apply({change("confirm", "habit", "m_" + std::to_string(scoped), "")}, harness.reflection())
                  .written.size(),
              1U);

    // 整理之后别处照常有新的改动：撤回这次整理时不该被带着倒回去
    harness.now += 60;
    const auto later = harness.ledger.apply({change("add", "habit", "later", "当有人问好时，我回一句")}, harness.reflection());
    ASSERT_EQ(later.written.size(), 1U);

    // 只撤这一次运行动过的条目（undoRun）：旧的回来，新的记为撤回，别的不动
    harness.now += 60;
    const auto undone = harness.ledger.undoRun(result.runId);
    ASSERT_TRUE(undone.ok);
    EXPECT_TRUE(undone.runFound);
    EXPECT_EQ(undone.changed, 3U);
    EXPECT_EQ(harness.ledger.find(scoped)->status, "active");
    EXPECT_EQ(harness.ledger.find(scoped)->text, "我在群里发长段分析时多半没人接");
    EXPECT_EQ(harness.ledger.find(global)->status, "active");
    EXPECT_NEAR(harness.ledger.find(global)->strength, 0.7, 1e-9);
    EXPECT_EQ(harness.ledger.find(merged)->status, "withdrawn");
    EXPECT_EQ(harness.ledger.find(later.written.front())->status, "active") << "整理之后别处的改动不受影响";
    EXPECT_EQ(harness.ledger.history(scoped).front().change, "rollback") << "撤回也只是追加一行";
    EXPECT_EQ(harness.ledger.history(later.written.front()).size(), 1U);
    // 没有这次运行：如实说
    const auto missing = harness.ledger.undoRun("tidy_nope");
    EXPECT_TRUE(missing.ok);
    EXPECT_FALSE(missing.runFound);
    EXPECT_EQ(missing.changed, 0U);
}

TEST(KnowledgeLedgerTest, MergeLeavesFactsTeachingAndInactiveEntriesAlone)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    const std::int64_t habit = seedLegacyKnowledge(path, "habit", kGroup, 0, "h", "这个群里晚上少说话", harness.now);
    const std::int64_t person = seedLegacyKnowledge(path, "person", kGroup, kAqing, "p", "阿青说话直", harness.now);
    const std::int64_t group = seedLegacyKnowledge(path, "group", kGroup, 0, "g", "这个群爱复读", harness.now);
    const std::int64_t taught =
        seedLegacyKnowledge(path, "habit", 0, 0, "t", "当有人聊政治时，我不接话", harness.now, 1.0, "teaching");
    const std::int64_t gone = seedLegacyKnowledge(path, "habit", 0, 0, "x", "放下的那条", harness.now);
    ASSERT_EQ(harness.ledger.apply({change("retire", "habit", "x", "")}, harness.reflection()).written.size(), 1U);
    const std::string text = "当群里夜深了时，我少说几句";

    std::vector<affect::KnowledgeChange> changes{
        merge({habit, person}, text),  // 0 关于人的
        merge({habit, group}, text),   // 1 关于群的
        merge({habit, taught}, text),  // 2 教导的
        merge({habit, gone}, text),    // 3 已经放下的
        merge({habit, 9999}, text),    // 4 没有这一条
        merge({}, text),               // 5 没写合并哪几条
        merge({habit, habit}, text),   // 6 同一条写了两遍
        merge({habit}, "夜深了少说话"), // 7 不是模板
    };
    affect::KnowledgeChange add = change("add", "habit", "new", "当有人问好时，我回一句");
    changes.push_back(add);            // 8 整理里不新增
    const auto result = harness.ledger.apply(changes, consolidation());
    ASSERT_TRUE(result.ok);
    EXPECT_TRUE(result.written.empty());
    ASSERT_EQ(result.rejected.size(), 9U);
    EXPECT_EQ(result.rejected[0].reason, "#" + std::to_string(person) + " 是关于群或人的，这次不动");
    EXPECT_EQ(result.rejected[1].reason, "#" + std::to_string(group) + " 是关于群或人的，这次不动");
    EXPECT_EQ(result.rejected[2].reason, "#" + std::to_string(taught) + " 是教导的，不参与合并");
    EXPECT_EQ(result.rejected[3].reason, "#" + std::to_string(gone) + " 现在不在用");
    EXPECT_EQ(result.rejected[4].reason, "没有 #9999 这一条");
    EXPECT_EQ(result.rejected[5].reason, "合并要写明合并哪几条，至多 12 条，不能重复");
    EXPECT_EQ(result.rejected[6].reason, "合并要写明合并哪几条，至多 12 条，不能重复");
    EXPECT_EQ(result.rejected[7].reason, "行为要写成“当…时，我…”");
    EXPECT_EQ(result.rejected[8].reason, "整理只做合并与放下");
    EXPECT_EQ(harness.ledger.find(habit)->status, "active") << "一条都没动";

    // 合并只在整理里做；回想、教导写了不收
    EXPECT_EQ(harness.ledger.apply({merge({habit}, text)}, harness.reflection()).rejected.front().reason,
              "合并只在整理里做");
    EXPECT_EQ(harness.ledger.apply({merge({habit}, text)}, harness.teaching()).rejected.front().reason,
              "合并只在整理里做");

    // 整理里的放下：不用依据，也不分群；教导的照样动不了
    affect::KnowledgeChange retire;
    retire.op = "retire";
    retire.targetId = habit;
    affect::KnowledgeChange retireTaught = retire;
    retireTaught.targetId = taught;
    const auto retired = harness.ledger.apply({retire, retireTaught}, consolidation());
    EXPECT_EQ(retired.written, (std::vector<std::int64_t>{habit}));
    ASSERT_EQ(retired.rejected.size(), 1U);
    EXPECT_EQ(retired.rejected.front().reason, "教导过的认识，回想不能改");
    EXPECT_EQ(harness.ledger.find(habit)->status, "retired");
    EXPECT_EQ(harness.ledger.history(habit).front().origin, "consolidation");
}

// 合并出的正文和已有的某条一字不差时：那条不在用（上次整理被撤回留下的）就重新启用；
// 那条就是被合并的之一就留下它、并掉其余的；是别的在用条目才不收（线上 2026-12-05 撤回后再整理会碰到）
TEST(KnowledgeLedgerTest, MergeReusesAnEntryWithTheSameTextInsteadOfRefusing)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    const std::int64_t old = seedLegacyKnowledge(path, "habit", kGroup, 0, "old", "这个群里晚上少说话", harness.now, 0.8);
    affect::KnowledgeChange rewrite = merge({old}, "当群里夜深了时，我少说几句");
    rewrite.key = "same_text";

    // 整理一次再撤回：新的那条留在账本里，状态是撤回
    const auto first = harness.ledger.apply({rewrite}, consolidation());
    ASSERT_EQ(first.written.size(), 1U);
    const std::int64_t merged = first.written.front();
    ASSERT_TRUE(harness.ledger.undoRun(first.runId).ok);
    ASSERT_EQ(harness.ledger.find(merged)->status, "withdrawn");
    ASSERT_EQ(harness.ledger.find(old)->status, "active");

    // 再整理，写出一样的正文：重新启用那一条，不另起一条、也不拒收
    harness.now += 60;
    const auto again = harness.ledger.apply({rewrite}, consolidation());
    ASSERT_TRUE(again.rejected.empty()) << again.rejected.front().reason;
    EXPECT_EQ(again.written, (std::vector<std::int64_t>{merged}));
    EXPECT_EQ(harness.ledger.find(merged)->status, "active");
    EXPECT_NEAR(harness.ledger.find(merged)->strength, 0.8, 1e-9);
    EXPECT_EQ(harness.ledger.history(merged).front().change, "merge");
    EXPECT_EQ(harness.ledger.find(old)->status, "retired");
    EXPECT_EQ(nlohmann::json::parse(harness.ledger.history(old).front().evidenceJson).value("merged_into", std::int64_t{0}),
              merged);
    // 这一次同样能单独撤回
    ASSERT_TRUE(harness.ledger.undoRun(again.runId).ok);
    EXPECT_EQ(harness.ledger.find(merged)->status, "withdrawn");
    EXPECT_EQ(harness.ledger.find(old)->status, "active");

    // 合成之后的正文就是被合并的其中一条：留下它，只并掉其余的
    const auto kept = harness.ledger.apply({change("add", "habit", "keep", "当有人喊累时，我先接一句体谅")}, harness.reflection());
    const auto dup = harness.ledger.apply({change("add", "habit", "dup", "当别人说加班累时，我先体谅一句")}, harness.reflection());
    ASSERT_EQ(kept.written.size() + dup.written.size(), 2U);
    harness.ledger.apply({change("confirm", "habit", "dup", "")}, harness.reflection()); // 0.7：比留下的那条强
    affect::KnowledgeChange into = merge({kept.written.front(), dup.written.front()}, "当有人喊累时，我先接一句体谅");
    into.key = "keep";
    const auto folded = harness.ledger.apply({into}, consolidation());
    ASSERT_TRUE(folded.rejected.empty()) << folded.rejected.front().reason;
    EXPECT_EQ(folded.written, (std::vector<std::int64_t>{kept.written.front()}));
    EXPECT_EQ(harness.ledger.find(kept.written.front())->status, "active");
    EXPECT_NEAR(harness.ledger.find(kept.written.front())->strength, 0.7, 1e-9) << "强度取最高的";
    EXPECT_EQ(harness.ledger.find(dup.written.front())->status, "retired");

    // 和别的在用条目一字不差：不收
    affect::KnowledgeChange clash = merge({old}, "当有人喊累时，我先接一句体谅");
    clash.key = "keep";
    const auto refused = harness.ledger.apply({clash}, consolidation());
    ASSERT_EQ(refused.rejected.size(), 1U);
    EXPECT_EQ(refused.rejected.front().reason, "已经有一样的一条（#" + std::to_string(kept.written.front()) + "）");
    EXPECT_EQ(harness.ledger.find(old)->status, "active");
}

// 一次整理要动的条目远多于一次回想：上限单独算
TEST(KnowledgeLedgerTest, ConsolidationRunsMayCarryManyChanges)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    std::vector<affect::KnowledgeChange> changes;
    for (int i = 0; i < 30; ++i)
    {
        const std::int64_t id = seedLegacyKnowledge(path, "habit", kGroup, 0, "k" + std::to_string(i),
                                                    "旧的第 " + std::to_string(i) + " 条", harness.now);
        affect::KnowledgeChange one = merge({id}, "当遇到第 " + std::to_string(i) + " 种情况时，我照第 " +
                                                      std::to_string(i) + " 种做");
        changes.push_back(one);
    }
    const auto result = harness.ledger.apply(changes, consolidation());
    EXPECT_TRUE(result.rejected.empty());
    EXPECT_EQ(result.written.size(), 30U);
    EXPECT_EQ(harness.ledger.recallPool(0).size(), 30U);
}

// ---------- 代码校验 ----------

TEST(KnowledgeGuardTest, RejectsLengthScopeEvidenceAndQuotesButKeepsTheRest)
{
    LedgerHarness harness;
    affect::KnowledgeRunContext context = harness.reflection();
    context.material = {"[15:51] 老余: 我们部门天天没活干，被边缘化了"};

    // 按 kind/scope/key 找旧条目的操作照旧核对作用域（新增的作用域规则见下一个测试）
    std::vector<affect::KnowledgeChange> changes;
    changes.push_back(change("add", "habit", "ok", "当有人抱怨工作时，我不急着给建议"));            // 0 合格
    changes.push_back(change("add", "habit", "long", "当" + repeated("字", 78) + "时，我"));        // 1 超长
    changes.push_back(change("retire", "group", "other", "", kOtherGroup));                         // 2 别的群
    changes.push_back(change("retire", "person", "laoyu", "", kGroup, kLaoyu));                     // 3 不在材料里
    changes.push_back(change("retire", "habit", "global", "", kOtherGroup));                        // 4 habit 别的群
    affect::KnowledgeChange noEvidence = change("add", "habit", "noev", "当有人问好时，我回一句");
    noEvidence.evidence.clear();
    changes.push_back(noEvidence);                                                                    // 5 没依据
    affect::KnowledgeChange missing = change("add", "habit", "missing", "当有人问好时，我回一句");
    missing.evidence = {"decision:missing"};
    changes.push_back(missing);                                                                       // 6 依据不存在
    changes.push_back(change("add", "habit", "quote", "当有人说部门天天没活干，被边缘化了时，我接一句")); // 7 照抄
    changes.push_back(change("add", "habit", "direct", "当别人说话直时，我不用绕弯"));                // 8 合格但超 8 条
    const affect::KnowledgeRunResult result = harness.ledger.apply(changes, context);
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.written.size(), 1U) << "只有第一条合格";
    ASSERT_EQ(result.rejected.size(), 8U);
    EXPECT_EQ(result.rejected[0].reason, "正文超过 80 个字");
    EXPECT_EQ(result.rejected[1].reason, "群认识只能写本群");
    EXPECT_EQ(result.rejected[2].reason, "这个人不在本次材料里");
    EXPECT_EQ(result.rejected[3].reason, "习惯只能是全局的或本群的");
    EXPECT_EQ(result.rejected[4].reason, "回想的改动必须带依据");
    EXPECT_EQ(result.rejected[5].reason, "依据不存在");
    EXPECT_EQ(result.rejected[6].reason, "照抄了群聊原文");
    EXPECT_EQ(result.rejected[7].reason, "每次至多 8 条改动");
    EXPECT_EQ(result.rejected[7].index, 8U);

    std::string reason;
    affect::KnowledgeChange twoLines = change("add", "habit", "k", "当第一行时，我\n第二行");
    EXPECT_FALSE(affect::KnowledgeGuard::check(twoLines, context, reason));
    affect::KnowledgeChange spacedKey = change("add", "habit", "a key", "当有人问好时，我回一句");
    EXPECT_FALSE(affect::KnowledgeGuard::check(spacedKey, context, reason));
    affect::KnowledgeChange badKind = change("add", "rule", "k", "当有人问好时，我回一句");
    EXPECT_FALSE(affect::KnowledgeGuard::check(badKind, context, reason));
    affect::KnowledgeChange badEvidence = change("add", "habit", "k", "当有人问好时，我回一句");
    badEvidence.evidence = {"message:1"};
    EXPECT_FALSE(affect::KnowledgeGuard::check(badEvidence, context, reason));
    // 恰好 80 个字可以
    EXPECT_TRUE(affect::KnowledgeGuard::check(change("add", "habit", "k", "当" + repeated("字", 76) + "时，我"),
                                              context, reason))
        << reason;
}

// 结构上的每一种不合格都说得出自己的原因（上面只看收不收）
TEST(KnowledgeGuardTest, EachStructuralProblemNamesItsOwnReason)
{
    LedgerHarness harness;
    const affect::KnowledgeRunContext context = harness.reflection();
    const affect::KnowledgeChange good = change("add", "habit", "k", "当有人问好时，我回一句");
    const auto why = [&](const affect::KnowledgeChange &value, const affect::KnowledgeRunContext &where)
    {
        std::string reason;
        EXPECT_FALSE(affect::KnowledgeGuard::check(value, where, reason));
        return reason;
    };

    affect::KnowledgeRunContext stranger = context;
    stranger.origin = "someone";
    EXPECT_EQ(why(good, stranger), "来源只能是回想、教导或整理");

    affect::KnowledgeChange value = good;
    value.kind = "rule";
    EXPECT_EQ(why(value, context), "kind 只能是 habit / style / group / person");

    const std::string badKey = "key 不能为空、不能含空白、不超过 64 字节";
    for (const std::string &key : {std::string(), std::string("a key"), std::string(65, 'k')})
    {
        value = good;
        value.key = key;
        EXPECT_EQ(why(value, context), badKey) << key;
    }

    value = good;
    value.text = "当有人问好时，我\n回一句";
    EXPECT_EQ(why(value, context), "正文只能是一行");

    const std::string badSearch = "检索词只能是一行、不超过 120 个字";
    value = good;
    value.searchText = "问好\n招呼";
    EXPECT_EQ(why(value, context), badSearch);
    value.searchText = repeated("词", 121);
    EXPECT_EQ(why(value, context), badSearch);
    value.searchText = repeated("词", 120);
    std::string reason;
    EXPECT_TRUE(affect::KnowledgeGuard::check(value, context, reason)) << reason;

    value = good;
    value.evidence = {"message:1"};
    EXPECT_EQ(why(value, context), "依据只能是 decision:<id> 或 feedback:<id>");

    EXPECT_EQ(why(change("retire", "person", "p", "", kGroup), context),
              "对人的认识要写明是谁，且只能是全局的或本群的");
    EXPECT_EQ(why(change("retire", "person", "p", "", kOtherGroup, kAqing), context),
              "对人的认识要写明是谁，且只能是全局的或本群的");
}

// 行为模板化（ADR-035）：新条目一律是全局的习惯，正文写成“当…时，我…”，必须写检索词；正文与检索词里
// 不写群号、QQ 号、在场的人的昵称。按编号改写旧条目时也要写成模板，范围保持它自己的
TEST(KnowledgeGuardTest, NewEntriesAreGlobalTemplatedHabitsWithSearchWords)
{
    LedgerHarness harness;
    affect::KnowledgeRunContext context = harness.reflection();
    context.presentNicknames = {"阿青", " 老余 ", "小"};
    std::string reason;
    const auto rejects = [&](const affect::KnowledgeChange &value)
    {
        reason.clear();
        EXPECT_FALSE(affect::KnowledgeGuard::check(value, context, reason)) << value.text;
        return reason;
    };
    const auto accepts = [&](const affect::KnowledgeChange &value)
    {
        reason.clear();
        EXPECT_TRUE(affect::KnowledgeGuard::check(value, context, reason)) << value.text << "：" << reason;
    };

    // 不挂群、不挂人：kind 只能是 habit / style，范围只能是全局
    const std::string global = "新的认识一律是全局的习惯或说话方式，不挂群和人";
    EXPECT_EQ(rejects(change("add", "group", "g", "当大家斗图时，我也发一张", kGroup)), global);
    EXPECT_EQ(rejects(change("add", "person", "p", "当别人说话直时，我不绕弯", kGroup, kAqing)), global);
    EXPECT_EQ(rejects(change("add", "habit", "h", "当夜深了时，我少说话", kGroup)), global);
    EXPECT_EQ(harness.ledger.apply({change("add", "habit", "h", "当夜深了时，我少说话", kGroup)},
                                   harness.teaching(kGroup))
                  .rejected.front()
                  .reason,
              global)
        << "教导也一样";
    accepts(change("add", "habit", "h", "当夜深了时，我少说话"));

    // 形状：“当…时，我…”，可选“例：…”
    const std::string shape = "行为要写成“当…时，我…”";
    EXPECT_EQ(rejects(change("add", "habit", "a", "别人倒苦水时，我只接一句")), shape);
    EXPECT_EQ(rejects(change("add", "habit", "b", "当别人倒苦水，我只接一句")), shape);
    EXPECT_EQ(rejects(change("add", "habit", "c", "这个群爱斗图")), shape);
    accepts(change("add", "habit", "d", "当别人倒苦水时，我只接一句。例：辛苦了，先歇会儿"));
    EXPECT_EQ(rejects(change("add", "habit", "e", "当别人倒苦水时，我只接一句。例：")), "“例：”后面要有例子");
    EXPECT_EQ(rejects(change("add", "habit", "f", "当别人倒苦水时，我只接一句。例：" + repeated("字", 41))),
              "例子超过 40 个字");
    affect::KnowledgeChange longest = change("add", "habit", "g", "当" + repeated("字", 75) + "时，我。例：" + repeated("字", 40));
    longest.searchText = "字";
    accepts(longest);

    // 检索词：新增必须写
    affect::KnowledgeChange noSearch = change("add", "habit", "s", "当有人问好时，我回一句");
    noSearch.searchText = " ";
    EXPECT_EQ(rejects(noSearch), "新的认识要写检索词");
    affect::KnowledgeChange modifyNoSearch = change("modify", "habit", "s", "当有人问好时，我回一句");
    modifyNoSearch.searchText.clear();
    accepts(modifyNoSearch);

    // 群号、QQ 号：连续 5 个以上的数字
    EXPECT_EQ(rejects(change("add", "habit", "n", "当有人提到 12345 时，我不接")), "不能写群号或 QQ 号");
    affect::KnowledgeChange numberInSearch = change("add", "habit", "n", "当有人报数字时，我不接");
    numberInSearch.searchText = "1234567 报数";
    EXPECT_EQ(rejects(numberInSearch), "不能写群号或 QQ 号");
    accepts(change("add", "habit", "y", "当 2026 年的活动开始时，我先看公告"));

    // 在场的人的昵称（去空白后至少 2 个字才算）
    EXPECT_EQ(rejects(change("add", "habit", "q", "当阿青说话直时，我不绕弯")), "不能写在场的人的昵称");
    affect::KnowledgeChange nicknameInSearch = change("add", "habit", "q", "当别人说话直时，我不绕弯");
    nicknameInSearch.searchText = "直 老余";
    EXPECT_EQ(rejects(nicknameInSearch), "不能写在场的人的昵称");
    accepts(change("add", "habit", "x", "当有小事发生时，我顺手帮一把"));

    // 旧条目按编号改写：要写成模板，范围保持它自己的
    const std::int64_t legacy =
        seedLegacyKnowledge(ledgerPath(harness), "group", kGroup, 0, "memes", "这个群晚上斗图", harness.now);
    affect::KnowledgeChange rewrite;
    rewrite.op = "modify";
    rewrite.targetId = legacy;
    rewrite.text = "这个群晚上爱斗图";
    rewrite.searchText = "斗图";
    rewrite.evidence = {"decision:dec_1"};
    auto result = harness.ledger.apply({rewrite}, harness.reflection());
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason, shape);
    rewrite.text = "当大家晚上斗图时，我也发一张";
    result = harness.ledger.apply({rewrite}, harness.reflection());
    ASSERT_EQ(result.written.size(), 1U);
    EXPECT_EQ(harness.ledger.find(legacy)->kind, "group");
    EXPECT_EQ(harness.ledger.find(legacy)->text, "当大家晚上斗图时，我也发一张");
}

// ---- 说话方式（ADR-044）：标记、多人证据、照抄、按已有条目自己的 kind 选规则 ----
namespace
{
// 本次材料里群友说的话（带说话人、消息号）
affect::KnowledgeUtterance said(const std::string &key, std::uint64_t speaker, const std::string &text)
{
    return {key, speaker, text};
}

// 一次回想的上下文：材料里有这些群友的话（material 与 utterances 同一批）
affect::KnowledgeRunContext heard(const LedgerHarness &harness, const std::vector<affect::KnowledgeUtterance> &lines)
{
    affect::KnowledgeRunContext context = harness.reflection();
    std::vector<affect::KnowledgeUtterance> utterances;
    for (const affect::KnowledgeUtterance &line : lines)
    {
        context.material.push_back(line.text);
        utterances.push_back(line);
    }
    context.utterances = utterances;
    return context;
}

// 两个人、三条消息都用过“（”：够说话方式的证据
std::vector<affect::KnowledgeUtterance> parenLines()
{
    return {said("m1", kAqing, "我的厨艺全凭运气（"), said("m2", kLaoyu, "又迟到了（"),
            said("m3", kAqing, "这次真不怪我（"), said("m4", kLaoyu, "今天又加班到十点")};
}

const std::string kParenStyle = "当群友拿自己开玩笑时，我在句尾补一个“（”";
} // namespace

// 标记：正文“例：”之前用中文引号括起的词或符号（1 到 7 个字），按出现顺序去重；只有半个引号、
// 引号里是空白或一整句（8 个字以上）的都不算
TEST(KnowledgeGuardTest, StyleMarkersAreShortQuotedFormsBeforeTheExample)
{
    using affect::KnowledgeGuard;
    const KnowledgeGuard::MarkerSpan kBody = KnowledgeGuard::MarkerSpan::BeforeExample;
    EXPECT_EQ(KnowledgeGuard::styleMarkers(kParenStyle, kBody), (std::vector<std::string>{"（"}));
    EXPECT_EQ(KnowledgeGuard::styleMarkers("当群友打趣时，我用“哈哈”或“嘿嘿”接，不用“哈哈”以外的", kBody),
              (std::vector<std::string>{"哈哈", "嘿嘿"}));
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我笑一下", kBody).empty());
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我用“哈哈接一句", kBody).empty()) << "只有左引号";
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我用哈哈”接一句", kBody).empty()) << "只有右引号";
    EXPECT_EQ(KnowledgeGuard::styleMarkers("当群友打趣时，我用“哈“嘿嘿”接一句", kBody), (std::vector<std::string>{"嘿嘿"}))
        << "两个左引号之间没有右引号：从后一个算";
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我用“ ”接一句", kBody).empty());
    EXPECT_EQ(KnowledgeGuard::styleMarkers("当群友打趣时，我用“七个字的口头禅”接", kBody),
              (std::vector<std::string>{"七个字的口头禅"}));
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我说“今天的晚饭真好吃呀”", kBody).empty())
        << "8 个字以上是一句话，不是标记";
    EXPECT_TRUE(KnowledgeGuard::styleMarkers("当群友打趣时，我也打趣。例：“绝了”", kBody).empty())
        << "认识正文：例子里的引号不算";
    EXPECT_EQ(KnowledgeGuard::styleMarkers("句子短。例：“绝了”", KnowledgeGuard::MarkerSpan::Whole),
              (std::vector<std::string>{"绝了"}))
        << "群卡的值整段都看";
}

// 证据：每个标记要在至少 2 个不同的群友、合计至少 3 条不同的消息里出现；同一条消息装进材料几次都只算一条；
// 不知道材料是谁说的（旧积压）就不收；教导不核对群聊证据
TEST(KnowledgeGuardTest, StyleNeedsAMarkerUsedBySeveralPeople)
{
    LedgerHarness harness;
    std::string reason;
    const auto verdict = [&](const affect::KnowledgeChange &value, const affect::KnowledgeRunContext &context)
    {
        reason.clear();
        return affect::KnowledgeGuard::check(value, context, reason);
    };
    const affect::KnowledgeChange style = change("add", "style", "s", kParenStyle);

    // 2 人 3 条：收
    EXPECT_TRUE(verdict(style, heard(harness, parenLines()))) << reason;

    // 1 人 5 条：不收
    std::vector<affect::KnowledgeUtterance> onePerson;
    for (int index = 0; index < 5; ++index)
        onePerson.push_back(said("p" + std::to_string(index), kAqing, "第 " + std::to_string(index) + " 句（"));
    EXPECT_FALSE(verdict(style, heard(harness, onePerson)));
    EXPECT_EQ(reason, "“（”只有一个人说或只出现一两次，不算群里的说话方式");

    // 两个人，但只有两条不同的消息：同一条被装进材料三次也只算一条
    std::vector<affect::KnowledgeUtterance> repeatedMessage{said("r1", kAqing, "我的厨艺全凭运气（"),
                                                            said("r2", kLaoyu, "又迟到了（"),
                                                            said("r2", kLaoyu, "又迟到了（"),
                                                            said("r2", kLaoyu, "又迟到了（")};
    EXPECT_FALSE(verdict(style, heard(harness, repeatedMessage)));
    EXPECT_EQ(reason, "“（”只有一个人说或只出现一两次，不算群里的说话方式");

    // 她自己说的不算（装配方本来就不给，说话人为 0 的也不数）
    std::vector<affect::KnowledgeUtterance> withHer = repeatedMessage;
    withHer.push_back(said("self", 0, "我也补一个（"));
    EXPECT_FALSE(verdict(style, heard(harness, withHer)));

    // 几个标记都要各自够数
    affect::KnowledgeChange two = change("add", "style", "t", "当群友拿自己开玩笑时，我在句尾补一个“（”或“草”");
    EXPECT_FALSE(verdict(two, heard(harness, parenLines())));
    EXPECT_EQ(reason, "“草”只有一个人说或只出现一两次，不算群里的说话方式");

    // 旧积压没有说话人：核对不了，不收；同一次的 habit 照旧收
    affect::KnowledgeRunContext unknown = heard(harness, parenLines());
    unknown.utterances.reset();
    EXPECT_FALSE(verdict(style, unknown));
    EXPECT_EQ(reason, "不知道材料里的话是谁说的，说话方式核对不了");
    EXPECT_TRUE(verdict(change("add", "habit", "h", "当别人说加班累时，我先接一句体谅"), unknown)) << reason;

    // 没有标记：不收
    EXPECT_FALSE(verdict(change("add", "style", "n", "当群友拿自己开玩笑时，我在句尾补一个左括号"),
                         heard(harness, parenLines())));
    EXPECT_EQ(reason, "说话方式要把那个词或符号原样写出来，用引号“”括起（不超过 7 个字）");

    // 教导：不核对群聊证据，但同样要有标记
    EXPECT_TRUE(verdict(style, harness.teaching())) << reason;
    EXPECT_FALSE(verdict(change("add", "style", "n", "当群友拿自己开玩笑时，我笑一下"), harness.teaching()));

    // 形状、长度与全局：同 habit
    const affect::KnowledgeRunContext context = heard(harness, parenLines());
    EXPECT_FALSE(verdict(change("add", "style", "f", "群友开玩笑时，我补一个“（”"), context));
    EXPECT_EQ(reason, "行为要写成“当…时，我…”");
    EXPECT_FALSE(verdict(change("add", "style", "l", "当" + repeated("字", 75) + "“（”时，我"), context));
    EXPECT_EQ(reason, "正文超过 80 个字");
    EXPECT_FALSE(verdict(change("add", "style", "g", kParenStyle, kGroup), context));
    EXPECT_EQ(reason, "新的认识一律是全局的习惯或说话方式，不挂群和人");
    EXPECT_FALSE(verdict(change("add", "style", "u", kParenStyle, 0, kAqing), context));
    EXPECT_EQ(reason, "新的认识一律是全局的习惯或说话方式，不挂群和人");
}

// 照抄：与 habit 同一条规则查原文，再去掉引号符号查一次。复读（几个人发完全相同的一整句）时，那句话
// 够不上标记，整句抄不进正文——拆成几个相邻的标记也不行；habit 的照抄检查一点不放宽
TEST(KnowledgeGuardTest, StyleCopyCheckIsNoLooserThanHabit)
{
    LedgerHarness harness;
    std::string reason;
    const std::string echo = "今天的晚饭真好吃呀哈哈";
    const affect::KnowledgeRunContext context =
        heard(harness, {said("e1", kAqing, echo), said("e2", kLaoyu, echo), said("e3", 40004, echo),
                        said("e4", kAqing, "哈哈")});
    const auto verdict = [&](const affect::KnowledgeChange &value)
    {
        reason.clear();
        return affect::KnowledgeGuard::check(value, context, reason);
    };
    // 引号里放整句：不是标记，正文没有标记
    EXPECT_FALSE(verdict(change("add", "style", "a", "当大家复读时，我也跟一句“" + echo + "”")));
    EXPECT_EQ(reason, "说话方式要把那个词或符号原样写出来，用引号“”括起（不超过 7 个字）");
    // 标记够数，但正文其余部分抄了那一整句
    EXPECT_FALSE(verdict(change("add", "style", "b", "当大家复读时，我说“哈哈”，例如" + echo)));
    EXPECT_EQ(reason, "照抄了群聊原文");
    // 拆成两个相邻的标记：各自不超过 7 个字、各自有多人证据，拼起来仍是那一整句
    EXPECT_FALSE(verdict(change("add", "style", "s", "当大家复读时，我也说“今天的晚饭”“真好吃呀哈哈”")));
    EXPECT_EQ(reason, "照抄了群聊原文");
    // 只写标记：收
    affect::KnowledgeChange ok = change("add", "style", "c", "当大家复读时，我也跟着说“哈哈”");
    ok.searchText = "复读 哈哈";
    EXPECT_TRUE(verdict(ok)) << reason;
    // habit 原样不变：正文里同样带着引号，照抄一样挡
    EXPECT_FALSE(verdict(change("add", "habit", "d", "当大家复读时，我说“哈哈”，例如" + echo)));
    EXPECT_EQ(reason, "照抄了群聊原文");

    // 材料本身带着中文引号：说话方式与 habit 一样挡
    const affect::KnowledgeRunContext quoted =
        heard(harness, {said("q1", kAqing, "他说“绝了”真是绝了绝了"), said("q2", kLaoyu, "绝了"),
                        said("q3", 40004, "这也太绝了")});
    for (const std::string &kind : {std::string("style"), std::string("habit")})
    {
        reason.clear();
        EXPECT_FALSE(affect::KnowledgeGuard::check(
            change("add", kind, "q", "当大家夸东西时，我说“绝了”真是绝了绝了"), quoted, reason))
            << kind;
        EXPECT_EQ(reason, "照抄了群聊原文") << kind;
    }
    // 去掉引号才对得上的：说话方式也挡（habit 只查原文）
    reason.clear();
    EXPECT_FALSE(affect::KnowledgeGuard::check(
        change("add", "style", "r", "当大家夸东西时，我说“绝了”真是好东西"),
        heard(harness, {said("r1", kAqing, "说绝了真是好东西"), said("r2", kLaoyu, "绝了"), said("r3", 40004, "绝了")}),
        reason));
    EXPECT_EQ(reason, "照抄了群聊原文");
    reason.clear();
    EXPECT_TRUE(affect::KnowledgeGuard::check(
        change("add", "habit", "r", "当大家夸东西时，我说“绝了”真是好东西"),
        heard(harness, {said("r1", kAqing, "说绝了真是好东西")}), reason))
        << "habit 只查原文，不变";
}

// 对已有条目的改动按那一条自己的 kind 选规则：写 kind=style 不能让 habit 换一套检查；
// 改已有的 style 不写 kind 也按说话方式查
TEST(KnowledgeLedgerTest, ChangesToExistingEntriesUseTheEntrysOwnKind)
{
    LedgerHarness harness;
    const std::vector<affect::KnowledgeUtterance> lines{
        said("m1", kAqing, "加班加到我服了服了服了服了"), said("m2", kLaoyu, "地铁又停了，我服了服了服了服了"),
        said("m3", kAqing, "我服了服了服了服了"), said("m4", kLaoyu, "又迟到了（"), said("m5", kAqing, "运气不好（"),
        said("m6", kLaoyu, "算了算了（")};
    const auto added =
        harness.ledger.apply({change("add", "habit", "h", "当别人说加班累时，我先接一句体谅")}, harness.reflection());
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t habit = added.written.front();

    // habit 的改写写成 kind=style：仍按 habit 查照抄（这句在材料里出现过好几次也一样）
    affect::KnowledgeChange disguised;
    disguised.op = "modify";
    disguised.kind = "style";
    disguised.targetId = habit;
    disguised.text = "当大家遇到麻烦时，我说服了服了服了服了";
    disguised.searchText = "麻烦";
    disguised.evidence = {"decision:dec_1"};
    auto result = harness.ledger.apply({disguised}, heard(harness, lines));
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason, "照抄了群聊原文");
    EXPECT_EQ(harness.ledger.find(habit)->text, "当别人说加班累时，我先接一句体谅");
    EXPECT_EQ(harness.ledger.find(habit)->kind, "habit");

    // 已有的 style：改写不写 kind，也按说话方式查（要有标记、要有证据）
    const auto style = harness.ledger.apply({change("add", "style", "s", kParenStyle)}, heard(harness, lines));
    ASSERT_EQ(style.written.size(), 1U) << (style.rejected.empty() ? "" : style.rejected.front().reason);
    affect::KnowledgeChange rewrite;
    rewrite.op = "modify";
    rewrite.targetId = style.written.front();
    rewrite.text = "当群友拿自己开玩笑时，我在句尾补一个左括号";
    rewrite.evidence = {"decision:dec_1"};
    result = harness.ledger.apply({rewrite}, heard(harness, lines));
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason, "说话方式要把那个词或符号原样写出来，用引号“”括起（不超过 7 个字）");
    rewrite.text = "当群友拿自己开玩笑时，我在句尾补一个“嘿”";
    result = harness.ledger.apply({rewrite}, heard(harness, lines));
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason, "“嘿”只有一个人说或只出现一两次，不算群里的说话方式");
    rewrite.text = "当群友抱怨倒霉时，我在句尾补一个“（”";
    result = harness.ledger.apply({rewrite}, heard(harness, lines));
    ASSERT_EQ(result.written.size(), 1U);
    EXPECT_EQ(harness.ledger.find(style.written.front())->kind, "style");
}

// 锁外核对用的 kind 与事务里读到的不一致（核对期间有人改了库）：这一条不收。正常写入不会改 kind，这里借
// 依据核对器（在锁外调用）直接改库来造出这段窗口
TEST(KnowledgeLedgerTest, KindChangedBetweenGuardAndTransactionIsRejected)
{
    LedgerHarness harness;
    const auto added =
        harness.ledger.apply({change("add", "habit", "h", "当别人说加班累时，我先接一句体谅")}, harness.reflection());
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();
    affect::KnowledgeRunContext context = harness.reflection();
    const std::string path = ledgerPath(harness);
    context.evidenceExists = [path, id](const std::string &)
    {
        sqlite3 *db = nullptr;
        if (sqlite3_open(path.c_str(), &db) == SQLITE_OK)
        {
            sqlite3_busy_timeout(db, 2000);
            const std::string sql = "UPDATE affect_knowledge SET kind='style' WHERE id=" + std::to_string(id) + ";";
            sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
        }
        sqlite3_close(db);
        return true;
    };
    affect::KnowledgeChange rewrite;
    rewrite.op = "modify";
    rewrite.targetId = id;
    rewrite.text = "当熟人说加班累时，我先接一句体谅";
    rewrite.evidence = {"decision:dec_1"};
    const auto result = harness.ledger.apply({rewrite}, context);
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason, "#" + std::to_string(id) + " 在核对之后变了种类，这次不改");
    EXPECT_EQ(harness.ledger.find(id)->text, "当别人说加班累时，我先接一句体谅");
}

// 说话方式只能全局；回想 add 成功，强度与 habit 一样随检验加减
TEST(KnowledgeLedgerTest, StyleKnowledgeIsGlobalAndCanBeChecked)
{
    LedgerHarness harness;
    const affect::KnowledgeRunContext context = heard(harness, parenLines());
    const auto added = harness.ledger.apply({change("add", "style", "style_h", kParenStyle)}, context);
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();
    const auto entry = harness.ledger.find(id);
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->kind, "style");
    EXPECT_EQ(entry->scopeGroup, 0U);
    EXPECT_EQ(entry->scopeUser, 0U);
    EXPECT_DOUBLE_EQ(entry->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(harness.ledger.authorOf(id), "reflection");

    ASSERT_EQ(harness.ledger.apply({change("confirm", "style", "style_h", "")}, harness.reflection()).written.size(),
              1U);
    EXPECT_NEAR(harness.ledger.find(id)->strength, 0.7, 1e-9);
    ASSERT_EQ(
        harness.ledger.apply({change("contradict", "style", "style_h", "")}, harness.reflection()).written.size(),
        1U);
    EXPECT_NEAR(harness.ledger.find(id)->strength, 0.5, 1e-9);

    const auto scoped = harness.ledger.apply({change("add", "style", "style_g", kParenStyle, kGroup)}, context);
    EXPECT_EQ(scoped.rejected.front().reason, "新的认识一律是全局的习惯或说话方式，不挂群和人");
}

// 整理（ADR-041）只收 habit；说话方式不进合并
TEST(KnowledgeLedgerTest, MergeRefusesStyleKnowledge)
{
    LedgerHarness harness;
    const auto style = harness.ledger.apply({change("add", "style", "s", kParenStyle)}, heard(harness, parenLines()));
    ASSERT_EQ(style.written.size(), 1U);
    const auto habit =
        harness.ledger.apply({change("add", "habit", "h", "当别人说加班累时，我先接一句体谅")}, harness.reflection());
    ASSERT_EQ(habit.written.size(), 1U);
    const auto result = harness.ledger.apply(
        {merge({habit.written.front(), style.written.front()}, "当有人聊久了时，我少说一句")}, consolidation());
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().reason,
              "#" + std::to_string(style.written.front()) + " 是说话方式，不参与整理");
    EXPECT_TRUE(result.written.empty());
    EXPECT_EQ(harness.ledger.find(style.written.front())->status, "active");
}

// 依据核对器：decision:<id> 查决策表，feedback:<id> 查反馈表
TEST(KnowledgeGuardTest, EvidenceCheckerLooksUpDecisionsAndFeedback)
{
    TemporaryDirectory directory;
    affect::DecisionStore store(directory.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, affectOn());
    const std::string decisionId =
        recorder.recordDecision(affect::makeBaselineDecision("engagement_turn", kGroup, 0, "", "group_say"));
    ASSERT_FALSE(decisionId.empty());
    affect::FeedbackRecord feedback;
    feedback.feedbackId = "fbk_1";
    feedback.decisionId = decisionId;
    feedback.source = "in_the_moment";
    feedback.status = "known";
    ASSERT_TRUE(recorder.recordFeedback(feedback));

    const auto exists = affect::evidenceCheckerFor(store);
    EXPECT_TRUE(exists("decision:" + decisionId));
    EXPECT_TRUE(exists("feedback:fbk_1"));
    EXPECT_FALSE(exists("decision:dec_nope"));
    EXPECT_FALSE(exists("feedback:fbk_nope"));
    EXPECT_FALSE(exists(decisionId));
}

// 锁序（技术设计 §20.2，卷22 §4）：依据核对器会读决策库（取 DecisionStore.mutex），apply 必须在取账本锁、
// 开写事务之前调用它——否则账本锁 → 决策库锁、库文件写锁 → 决策库锁，与写决策的线程（先持决策库锁、
// 再要库文件写锁）顺序相反。假核对器在被调用时探测：账本锁是否被占着（另一线程取同一把锁）、库文件的
// 写锁是否被占着（另一连接不等待地 BEGIN IMMEDIATE）；校验结果与原来一样
TEST(KnowledgeLedgerTest, EvidenceCheckerRunsOutsideTheLedgerLockAndWriteTransaction)
{
    LedgerHarness harness;
    const std::string path = harness.directory.path() + "/affect.db";
    std::vector<std::future<bool>> lockProbes; // apply 返回之后才析构：旧代码下探测线程要等锁放开
    int calls = 0;
    int ledgerLockHeld = 0;
    int writeLockHeld = 0;
    affect::KnowledgeRunContext context = harness.reflection();
    context.evidenceExists = [&](const std::string &id)
    {
        ++calls;
        lockProbes.push_back(std::async(std::launch::async, [&harness] { return harness.ledger.isOpen(); }));
        if (lockProbes.back().wait_for(std::chrono::milliseconds(300)) != std::future_status::ready)
            ++ledgerLockHeld;
        sqlite3 *probe = nullptr;
        if (sqlite3_open(path.c_str(), &probe) == SQLITE_OK)
        {
            sqlite3_busy_timeout(probe, 0);
            if (sqlite3_exec(probe, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK)
                sqlite3_exec(probe, "ROLLBACK;", nullptr, nullptr, nullptr);
            else
                ++writeLockHeld;
        }
        sqlite3_close(probe);
        return id != "decision:missing";
    };

    std::vector<affect::KnowledgeChange> changes;
    changes.push_back(change("add", "habit", "ok", "当有人抱怨工作时，我不急着给建议"));
    affect::KnowledgeChange missing = change("add", "habit", "missing", "当有人问好时，我回一句");
    missing.evidence = {"decision:missing"};
    changes.push_back(missing);
    const affect::KnowledgeRunResult result = harness.ledger.apply(changes, context);
    for (std::future<bool> &probe : lockProbes)
        EXPECT_TRUE(probe.get());

    EXPECT_EQ(calls, 2);
    EXPECT_EQ(ledgerLockHeld, 0) << "核对依据时账本锁不该被占着";
    EXPECT_EQ(writeLockHeld, 0) << "核对依据时不该开着写事务";
    ASSERT_TRUE(result.ok);
    ASSERT_EQ(result.written.size(), 1U);
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected[0].index, 1U);
    EXPECT_EQ(result.rejected[0].reason, "依据不存在");

    // 超过 8 条的部分不做校验（与原来一样直接按“每次至多 8 条”丢弃），核对器也不为它们调用
    calls = 0;
    std::vector<affect::KnowledgeChange> many;
    for (int index = 0; index < 9; ++index)
        many.push_back(change("add", "habit", "k" + std::to_string(index),
                              "当遇到第 " + std::to_string(index) + " 种情况时，我照做"));
    const affect::KnowledgeRunResult capped = harness.ledger.apply(many, context);
    for (std::future<bool> &probe : lockProbes)
        if (probe.valid())
            probe.get();
    EXPECT_EQ(calls, 8);
    EXPECT_EQ(ledgerLockHeld, 0);
    EXPECT_EQ(writeLockHeld, 0);
    ASSERT_EQ(capped.rejected.size(), 1U);
    EXPECT_EQ(capped.rejected[0].reason, "每次至多 8 条改动");
}

// ---------- 教导不可被回想改写 ----------

TEST(KnowledgeLedgerTest, ReflectionCannotChangeWhatTeachingWrote)
{
    LedgerHarness harness;
    const auto taught = harness.ledger.apply(
        {change("add", "habit", "venting", "当别人倒苦水时，我只接一句体谅的话")}, harness.teaching(kGroup));
    ASSERT_EQ(taught.written.size(), 1U);
    const std::int64_t id = taught.written.front();
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, affect::KnowledgeRules::kTeachingStrength);
    EXPECT_EQ(harness.ledger.authorOf(id), "teaching");

    // add 认的是同一句（#39）；其余按 key 找到那一条
    for (const std::string op : {"add", "modify", "retire", "confirm", "contradict"})
    {
        const auto attempt = harness.ledger.apply(
            {change(op, "habit", "venting",
                    op == "add" ? "当别人倒苦水时，我只接一句体谅的话" : "当别人倒苦水时，我给三条建议")},
            harness.reflection());
        ASSERT_EQ(attempt.rejected.size(), 1U) << op;
        EXPECT_EQ(attempt.rejected.front().reason, "教导过的认识，回想不能改") << op;
    }
    EXPECT_EQ(harness.ledger.find(id)->version, 1) << "一次都没动";

    // 120 天后仍有效、强度 1.0；回想仍不能动
    harness.now += 120 * kDay;
    EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, 1.0);
    EXPECT_EQ(harness.ledger.authorOf(id), "teaching");
    EXPECT_EQ(harness.ledger.apply({change("contradict", "habit", "venting", "")}, harness.reflection())
                  .rejected.size(),
              1U);

    // 新的教导可以改（按编号），也能让它恢复
    affect::KnowledgeChange edit;
    edit.op = "modify";
    edit.targetId = id;
    edit.text = "当别人倒苦水时，我先听着";
    const auto edited = harness.ledger.apply({edit}, harness.teaching());
    ASSERT_EQ(edited.written.size(), 1U);
    EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_EQ(harness.ledger.find(id)->text, "当别人倒苦水时，我先听着");

    // 回滚到教导之前：这一条记为撤回，作者变成回滚，回想可以重新写这个 key
    const auto rolled = harness.ledger.rollbackBefore(taught.runId);
    ASSERT_TRUE(rolled.ok);
    EXPECT_EQ(harness.ledger.find(id)->status, "withdrawn");
    EXPECT_EQ(harness.ledger.authorOf(id), "rollback");
    EXPECT_EQ(harness.ledger.apply({change("add", "habit", "venting", "当别人倒苦水时，我回一句")},
                                   harness.reflection())
                  .written.size(),
              1U);

    // 回滚到教导那一版：作者恢复为教导，回想又不能动
    const auto restore = harness.ledger.rollbackBefore(edited.runId);
    ASSERT_TRUE(restore.ok);
    EXPECT_EQ(harness.ledger.find(id)->text, "当别人倒苦水时，我只接一句体谅的话");
    EXPECT_EQ(harness.ledger.authorOf(id), "teaching");
    EXPECT_EQ(harness.ledger.apply({change("retire", "habit", "venting", "")}, harness.reflection())
                  .rejected.size(),
              1U);
}

// ---------- 回滚 ----------

TEST(KnowledgeLedgerTest, RollbackToATimeOrBeforeARunOnlyAppendsHistory)
{
    LedgerHarness harness;
    const std::int64_t t1 = harness.now;
    const auto first = harness.ledger.apply({change("add", "habit", "a", "当有人问起时，我答第一版")},
                                            harness.reflection());
    const std::int64_t a = first.written.front();
    harness.now += 3600;
    const auto second = harness.ledger.apply({change("modify", "habit", "a", "当有人问起时，我答第二版")},
                                             harness.reflection());
    harness.now += 3600;
    const auto third = harness.ledger.apply({change("add", "habit", "b", "当大家斗图时，我也发一张")},
                                            harness.reflection());
    const std::int64_t b = third.written.front();
    const std::size_t before = historyRowCount(ledgerPath(harness));

    harness.now += 3600;
    const auto toT1 = harness.ledger.rollbackTo(t1);
    ASSERT_TRUE(toT1.ok);
    EXPECT_EQ(toT1.changed, 2U);
    EXPECT_EQ(harness.ledger.find(a)->text, "当有人问起时，我答第一版");
    EXPECT_EQ(harness.ledger.find(a)->status, "active");
    EXPECT_EQ(harness.ledger.find(a)->version, 3);
    EXPECT_EQ(harness.ledger.find(a)->lastConfirmedAt, t1) << "上次印证回到那一版的时刻";
    EXPECT_EQ(harness.ledger.find(b)->status, "withdrawn") << "那时还没有的，不删，记为撤回";
    const auto rows = harness.ledger.history(a);
    EXPECT_EQ(rows.front().change, "rollback");
    EXPECT_EQ(rows.front().origin, "rollback");
    EXPECT_EQ(rows.front().runId, toT1.runId);
    EXPECT_NE(rows.front().evidenceJson.find("\"to_version\":1"), std::string::npos);
    EXPECT_EQ(historyRowCount(ledgerPath(harness)), before + 2) << "历史只增不删";

    // 再回滚到第二次运行之前 = 同一状态：没有改动
    EXPECT_EQ(harness.ledger.rollbackBefore(second.runId).changed, 0U);
    // 回到第三次运行之前：a 是第二版，b 仍不存在（已是撤回，不再写）
    const auto beforeThird = harness.ledger.rollbackBefore(third.runId);
    EXPECT_EQ(beforeThird.changed, 1U);
    EXPECT_EQ(harness.ledger.find(a)->text, "当有人问起时，我答第二版");
    // 没有这次运行
    const auto unknown = harness.ledger.rollbackBefore("run_nope");
    EXPECT_TRUE(unknown.ok);
    EXPECT_FALSE(unknown.runFound);
    EXPECT_EQ(unknown.changed, 0U);
    (void)first;
}

// ---------- 永久：强度不随时间变（ADR-034） ----------

TEST(KnowledgeLedgerTest, StrengthNeverChangesWithTimeOnlyWithEvidence)
{
    LedgerHarness harness;
    const auto added = harness.ledger.apply({change("add", "habit", "a", "当有人问好时，我回一句")},
                                            harness.reflection());
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();
    const auto taught = harness.ledger.apply({change("add", "habit", "taught", "当被人教时，我记下来")},
                                             harness.teaching());
    ASSERT_EQ(taught.written.size(), 1U);

    // 一年过去：回想写的与教导的都还在、强度不变、取用照常、没有任何新历史
    harness.now += 365 * kDay;
    EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, affect::KnowledgeRules::kReflectionStrength);
    EXPECT_EQ(harness.ledger.candidatesFor(kGroup, {}).size(), 2U);
    EXPECT_EQ(harness.ledger.history(id).size(), 1U);
    EXPECT_EQ(harness.ledger.history(taught.written.front()).size(), 1U);

    // 只有检验会改它：不成立只降强度（0.6 → 0.4 → 0.2 → 0.1 到底），低于取用阈值就不再取用，状态不变（ADR-040）
    for (int round = 0; round < 3; ++round)
        ASSERT_EQ(harness.ledger.apply({change("contradict", "habit", "a", "")}, harness.reflection()).written.size(),
                  1U);
    EXPECT_EQ(harness.ledger.find(id)->status, "active");
    EXPECT_DOUBLE_EQ(harness.ledger.find(id)->strength, affect::KnowledgeRules::kMinStrength);
    EXPECT_EQ(harness.ledger.candidatesFor(kGroup, {}).size(), 1U);
    // 检验成立：回升到阈值以上又取用
    ASSERT_EQ(harness.ledger.apply({change("confirm", "habit", "a", "")}, harness.reflection())
                  .written.size(),
              1U);
    EXPECT_EQ(harness.ledger.candidatesFor(kGroup, {}).size(), 2U);
    // 她自己放下：不再取用
    ASSERT_EQ(harness.ledger.apply({change("retire", "habit", "a", "")}, harness.reflection()).written.size(), 1U);
    EXPECT_EQ(harness.ledger.find(id)->status, "retired");
    EXPECT_EQ(harness.ledger.candidatesFor(kGroup, {}).size(), 1U);
}

// ---------- 规模上限：满了拒绝新增，不淡掉旧的（ADR-034） ----------

TEST(KnowledgeLedgerTest, FullScopeRejectsNewEntriesAndKeepsTheOldOnes)
{
    LedgerHarness harness;
    int added = 0;
    while (added < static_cast<int>(affect::KnowledgeRules::kMaxActivePerScope))
    {
        std::vector<affect::KnowledgeChange> batch;
        for (int i = 0; i < 8 && added < static_cast<int>(affect::KnowledgeRules::kMaxActivePerScope); ++i, ++added)
            batch.push_back(change("add", "habit", "k" + std::to_string(added),
                                   "当遇到第 " + std::to_string(added) + " 种情况时，我照第 " +
                                       std::to_string(added) + " 种做"));
        const auto result = harness.ledger.apply(batch, harness.reflection());
        ASSERT_TRUE(result.ok);
        ASSERT_TRUE(result.rejected.empty()) << result.rejected.front().reason;
    }
    const auto full = harness.ledger.apply({change("add", "habit", "extra", "当多出一种情况时，我多做一件事"),
                                            change("confirm", "habit", "k0", "")},
                                           harness.reflection());
    ASSERT_EQ(full.rejected.size(), 1U);
    EXPECT_EQ(full.rejected.front().index, 0U);
    EXPECT_EQ(full.rejected.front().reason, "这一类认识已满 200 条，先整理再加");
    EXPECT_EQ(full.written.size(), 1U) << "已有的照常检验";

    affect::KnowledgeQuery filter;
    filter.kind = "habit";
    filter.scopeGroup = 0;
    std::size_t active = 0;
    for (const auto &entry : harness.ledger.query(filter))
        active += entry.status == "active" ? 1 : 0;
    EXPECT_EQ(active, affect::KnowledgeRules::kMaxActivePerScope) << "旧的一条都没淡";

    // 放下一条腾出位置后可以新增；满了也不能靠改写放下的那条挤回来
    harness.ledger.apply({change("retire", "habit", "k1", "")}, harness.reflection());
    EXPECT_EQ(harness.ledger.apply({change("add", "habit", "extra", "当多出一种情况时，我多做一件事")},
                                   harness.reflection())
                  .written.size(),
              1U);
    EXPECT_EQ(harness.ledger.apply({change("modify", "habit", "k1", "当遇到第 1 种情况时，我换一种做法")},
                                   harness.reflection())
                  .rejected.size(),
              1U)
        << "又满了：放下的那条不能恢复";

    // 其他作用域不受影响：本群的旧条目照常检验
    seedLegacyKnowledge(ledgerPath(harness), "habit", kGroup, 0, "here", "这个群里晚上少说话", harness.now);
    EXPECT_EQ(harness.ledger.apply({change("confirm", "habit", "here", "", kGroup)}, harness.reflection())
                  .written.size(),
              1U);
}

// 满了的时候还能整理：并掉的条目本来就占着名额就够放；占的是别处的名额就放不下
TEST(KnowledgeLedgerTest, MergingIntoAFullScopeNeedsASourceThatFreesAPlace)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    std::int64_t global = 0;
    for (std::size_t i = 0; i < affect::KnowledgeRules::kMaxActivePerScope; ++i)
        global = seedLegacyKnowledge(path, "habit", 0, 0, "k" + std::to_string(i),
                                     "第 " + std::to_string(i) + " 种情况照旧", harness.now);
    const std::int64_t scoped =
        seedLegacyKnowledge(path, "habit", kGroup, 0, "here", "这个群里晚上少说话", harness.now);

    const auto refused = harness.ledger.apply({merge({scoped}, "当群里夜深了时，我少说几句")}, consolidation());
    ASSERT_EQ(refused.rejected.size(), 1U);
    EXPECT_EQ(refused.rejected.front().reason, "这一类认识已满 200 条，先整理再加");
    EXPECT_EQ(harness.ledger.find(scoped)->status, "active") << "没合成就不动原来的";

    const auto merged = harness.ledger.apply({merge({scoped, global}, "当群里夜深了时，我少说几句")}, consolidation());
    ASSERT_TRUE(merged.rejected.empty()) << merged.rejected.front().reason;
    EXPECT_EQ(harness.ledger.find(global)->status, "retired");
}

// 一次至多 40 条检验：多出来的不收，前面的照常记
TEST(KnowledgeLedgerTest, ChecksBeyondTheLimitAreRefused)
{
    LedgerHarness harness;
    const std::int64_t id =
        harness.ledger.apply({change("add", "habit", "k", "当有人问好时，我回一句")}, harness.reflection()).written.front();
    const std::vector<affect::KnowledgeChange> checks(affect::KnowledgeRules::kMaxChecksPerRun + 1,
                                                      change("confirm", "habit", "k", ""));
    const auto result = harness.ledger.apply(checks, harness.reflection());
    EXPECT_EQ(result.written.size(), affect::KnowledgeRules::kMaxChecksPerRun);
    ASSERT_EQ(result.rejected.size(), 1U);
    EXPECT_EQ(result.rejected.front().index, affect::KnowledgeRules::kMaxChecksPerRun);
    EXPECT_EQ(result.rejected.front().reason, "每次至多 40 条检验");
    EXPECT_NEAR(harness.ledger.find(id)->strength, affect::KnowledgeRules::kMaxStrength, 1e-9);
}

// ---------- 按人、按群清除 ----------

TEST(KnowledgeLedgerTest, ForgetPersonOrGroupRemovesEntriesWithTheirHistory)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    seedLegacyKnowledge(path, "person", kGroup, kAqing, "aqing", "阿青说话直", harness.now);
    seedLegacyKnowledge(path, "group", kGroup, 0, "memes", "这个群晚上斗图", harness.now);
    ASSERT_EQ(harness.ledger.apply({change("add", "habit", "night", "当夜深了时，我少说话")}, harness.reflection())
                  .written.size(),
              1U);
    seedLegacyKnowledge(path, "person", kOtherGroup, kAqing, "aqing2", "阿青在那个群也在", harness.now);
    ASSERT_EQ(harness.ledger.query({}).size(), 4U);

    EXPECT_EQ(harness.ledger.forgetPerson(kAqing), 2U);
    EXPECT_EQ(harness.ledger.forgetGroup(kGroup), 1U);
    const auto left = harness.ledger.query({});
    ASSERT_EQ(left.size(), 1U);
    EXPECT_EQ(left.front().key, "night");
    EXPECT_EQ(historyRowCount(path), 1U) << "历史一起删";
    EXPECT_EQ(harness.ledger.forgetPerson(kAqing), 0U);
}

// 写到一半抛异常（理由里有坏字节，转 JSON 时抛）：整次撤销。事务要是还开着，之后每次写都会失败
TEST(KnowledgeLedgerTest, AnExceptionHalfwayUndoesTheRunAndLeavesTheLedgerWritable)
{
    LedgerHarness harness;
    const affect::KnowledgeChange fine = change("add", "habit", "a", "当有人抱怨工作时，我先听着");
    affect::KnowledgeChange broken = change("add", "habit", "b", "当有人道谢时，我说不客气");
    broken.why = "半个字\xE5\x86";

    EXPECT_THROW(harness.ledger.apply({fine, broken}, harness.reflection()), nlohmann::json::exception);
    EXPECT_TRUE(harness.ledger.query({}).empty()) << "先写进去的那一条也要撤掉";

    const affect::KnowledgeRunResult next = harness.ledger.apply({fine}, harness.reflection());
    EXPECT_TRUE(next.ok) << next.error;
    EXPECT_EQ(historyRowCount(ledgerPath(harness)), 1U);
}

TEST(KnowledgeLedgerTest, AFailedForgetSaysSoAndChangesNothing)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    seedLegacyKnowledge(path, "person", kGroup, kAqing, "aqing", "阿青说话直", harness.now);
    sqlite3 *other = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &other), SQLITE_OK);
    const auto run = [other](const char *sql) { return sqlite3_exec(other, sql, nullptr, nullptr, nullptr); };
    ASSERT_EQ(run("CREATE TRIGGER no_forget BEFORE DELETE ON affect_knowledge"
                  " BEGIN SELECT RAISE(ABORT, 'blocked'); END;"),
              SQLITE_OK);
    EXPECT_FALSE(harness.ledger.forgetPerson(kAqing).has_value());
    EXPECT_FALSE(harness.ledger.forgetGroup(kGroup).has_value());
    ForgetGuidanceAction forget(harness.ledger, affectOn());
    EXPECT_EQ(call(forget, {{"scope", "user:20002"}}),
              "关于 20002 的条目没删掉：库出错了，条目都还在。再说一次可以重试。");
    EXPECT_TRUE(forget.execute({{"scope", "user:20002"}}, ActionContext{kManager, 77, ""}).failed) << "工具记录里不算办成";
    EXPECT_EQ(historyRowCount(path), 1U) << "历史与条目同一个事务，一起撤销";

    ASSERT_EQ(run("DROP TRIGGER no_forget;"), SQLITE_OK);
    sqlite3_close(other);
    EXPECT_EQ(harness.ledger.forgetPerson(kAqing), 1U);
}

// ---------- 取用候选（E4 的读接口） ----------

TEST(KnowledgeLedgerTest, CandidatesAreGlobalHabitsThisGroupAndPresentPeopleActiveOnly)
{
    LedgerHarness harness;
    const std::string path = ledgerPath(harness);
    // 挂群、挂人的是 ADR-035 之前的旧条目（直接种进库）；取用照旧按作用域读它们
    affect::KnowledgeRunContext here = harness.teaching(kGroup);
    seedLegacyKnowledge(path, "habit", 0, 0, "global", "全局习惯", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "habit", kGroup, 0, "here", "本群习惯", harness.now, 0.8, "teaching");
    seedLegacyKnowledge(path, "group", kGroup, 0, "group", "本群认识", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "person", kGroup, kAqing, "aqing", "阿青", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "person", 0, kLaoyu, "laoyu", "老余", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "habit", 0, 0, "gone", "撤回的", harness.now, 1.0, "teaching");
    harness.ledger.apply({change("withdraw", "habit", "gone", "")}, here);
    seedLegacyKnowledge(path, "habit", kOtherGroup, 0, "there", "别的群习惯", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "group", kOtherGroup, 0, "there", "别的群认识", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "person", kOtherGroup, kAqing, "aqing", "阿青在别的群", harness.now, 1.0, "teaching");

    std::vector<std::string> texts;
    for (const auto &entry : harness.ledger.candidatesFor(kGroup, {kAqing}))
        texts.push_back(entry.text);
    EXPECT_EQ(texts, (std::vector<std::string>{"本群认识", "全局习惯", "阿青", "本群习惯"}))
        << "强的在前（一样强按 kind、范围、编号）；别的群、撤回的、不在场的人都不在";

    texts.clear();
    for (const auto &entry : harness.ledger.candidatesFor(kGroup, {kAqing, kLaoyu}))
        texts.push_back(entry.text);
    EXPECT_EQ(texts.size(), 5U) << "老余的全局认识在他在场时也取";

    texts.clear();
    for (const auto &entry : harness.ledger.candidatesFor(0, {}))
        texts.push_back(entry.text);
    EXPECT_EQ(texts, (std::vector<std::string>{"全局习惯"})) << "私聊只有全局习惯";
}

// ---------- 隐私 ----------

TEST(KnowledgeLedgerTest, LedgerHoldsOnlyDerivedTextAndEvidenceIds)
{
    LedgerHarness harness;
    affect::KnowledgeRunContext context = harness.reflection();
    const std::string original = "我们部门天天没活干被边缘化了真烦";
    context.material = {"[10:47] 阿青: " + original};
    affect::KnowledgeChange derived = change("add", "habit", "venting", "当有人抱怨工作时，我只接一句");
    derived.why = "上次接了一句体谅的话，她接着说下去了";
    affect::KnowledgeChange quoted = change("add", "habit", "quoted", "当有人说" + original + "时，我接一句");
    affect::KnowledgeChange quotedSearch = change("add", "habit", "q2", "当有人抱怨时，我听着");
    quotedSearch.searchText = "部门天天没活干被边缘化";
    const auto result = harness.ledger.apply({derived, quoted, quotedSearch}, context);
    ASSERT_EQ(result.written.size(), 1U);
    const std::string all = allLedgerText(ledgerPath(harness));
    EXPECT_EQ(all.find("没活干"), std::string::npos) << all;
    EXPECT_EQ(all.find("边缘化"), std::string::npos);
    EXPECT_NE(all.find("decision:dec_1"), std::string::npos) << "依据只存 id";
}

// ---------- 当场察觉 ----------

TEST(InTheMomentTest, ReadingBecomesFeedbackOnThePreviousDecision)
{
    affect::BehaviorPlan plan;
    plan.schemaVersion = affect::BehaviorPlan::kSchemaVersionV2;
    plan.action = "no_reply";
    plan.occasion = "群友在聊别的";
    plan.reactionToLast = "  我上一句之后阿青接着说了下去，算接住了 ";

    const auto feedback = affect::inTheMomentFeedback("dec_prev", "dec_now", plan);
    ASSERT_TRUE(feedback);
    EXPECT_EQ(feedback->decisionId, "dec_prev");
    EXPECT_EQ(feedback->source, "in_the_moment");
    EXPECT_EQ(feedback->status, "known");
    EXPECT_DOUBLE_EQ(feedback->confidence, 0.0) << "代码不打分";
    EXPECT_EQ(nlohmann::json::parse(feedback->evidenceJson),
              (nlohmann::json{{"reading", "我上一句之后阿青接着说了下去，算接住了"},
                              {"observed_in", "dec_now"}}));
    EXPECT_FALSE(feedback->evidenceJson.find("label") != std::string::npos) << "不冒充 #好/#坏";

    EXPECT_FALSE(affect::inTheMomentFeedback("", "dec_now", plan)) << "她这次会话还没开过口";
    EXPECT_FALSE(affect::inTheMomentFeedback("dec_now", "dec_now", plan));
    affect::BehaviorPlan empty = plan;
    empty.reactionToLast = "  ";
    EXPECT_FALSE(affect::inTheMomentFeedback("dec_prev", "dec_now", empty));
    affect::BehaviorPlan v1 = plan;
    v1.schemaVersion = 1;
    EXPECT_FALSE(affect::inTheMomentFeedback("dec_prev", "dec_now", v1));
}

// ---------- 账本工具（管理员私聊） ----------

// 三个工具只在管理员私聊开放：群里、别人的私聊里工具表没有它们；场合按会话与 bot.manager_id 判定
TEST(KnowledgeToolTest, OfferedOnlyInTheManagersPrivateChat)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());
    ReviewGuidanceAction review(harness.ledger, affectOn());
    ForgetGuidanceAction forget(harness.ledger, affectOn());
    ToolRegistry registry;
    registry.registerTool(std::make_unique<ActionTool>(remember));
    registry.registerTool(std::make_unique<ActionTool>(review));
    registry.registerTool(std::make_unique<ActionTool>(forget));

    const std::vector<std::string> all{"remember_guidance", "review_guidance", "forget_guidance"};
    EXPECT_EQ(registry.namesIn(ToolVenue::ManagerPrivate), all);
    EXPECT_TRUE(registry.namesIn(ToolVenue::Private).empty()) << "别人的私聊里没有";
    EXPECT_TRUE(registry.namesIn(ToolVenue::Group).empty()) << "群里没有";

    EXPECT_EQ(venueOf(0, kManager, kManager), ToolVenue::ManagerPrivate);
    EXPECT_EQ(venueOf(0, kAqing, kManager), ToolVenue::Private);
    EXPECT_EQ(venueOf(kGroup, kManager, kManager), ToolVenue::Group) << "管理员在群里也不算";
    EXPECT_EQ(venueOf(0, 0, 0), ToolVenue::Private) << "没配管理员就没有管理员私聊";

    for (const Action *action : std::vector<const Action *>{&remember, &review, &forget})
    {
        EXPECT_TRUE(action->descriptor().expose_as_tool);
        EXPECT_TRUE(action->descriptor().requires_admin) << "工具循环再按调用者挡一道";
        EXPECT_TRUE(action->usageGuidance(GuidanceScene::Conversation, {}).empty())
            << "不往 system prompt 里加规则";
    }
    // 一般工具在两种私聊里一样开放
    struct Plain : Action
    {
        const ActionDescriptor &descriptor() const override
        {
            static const ActionDescriptor value{"plain", "", {{"type", "object"}}, true, false};
            return value;
        }
        ActionResult execute(const nlohmann::json &, const ActionContext &) override { return {}; }
    } plain;
    ActionTool plainTool(plain);
    EXPECT_TRUE(plainTool.offeredIn(ToolVenue::Private));
    EXPECT_TRUE(plainTool.offeredIn(ToolVenue::ManagerPrivate));
    EXPECT_TRUE(plainTool.offeredIn(ToolVenue::Group));
}

// affect.enabled=false：工具表里没有（而不是给了再回“未开启”），账本不打开；开关一开下一次就有
TEST(KnowledgeToolTest, AffectOffHidesThemAndLeavesTheLedgerUntouched)
{
    TemporaryDirectory directory;
    const std::string path = directory.path() + "/affect.db";
    affect::KnowledgeLedger ledger(path);
    Live<AffectOptions> live{AffectOptions{}};
    RememberGuidanceAction remember(ledger, live);
    ReviewGuidanceAction review(ledger, live);
    ForgetGuidanceAction forget(ledger, live);
    ToolRegistry registry;
    registry.registerTool(std::make_unique<ActionTool>(remember));
    registry.registerTool(std::make_unique<ActionTool>(review));
    registry.registerTool(std::make_unique<ActionTool>(forget));

    EXPECT_TRUE(registry.namesIn(ToolVenue::ManagerPrivate).empty());
    EXPECT_FALSE(registry.schemaFor("remember_guidance").has_value());
    // 工具循环按“未开放”拒绝；直接调用也不碰账本
    EXPECT_EQ(call(remember, {{"text", "当夜深了时，我少说话"}}), "功能未开启");
    EXPECT_EQ(call(review, nlohmann::json::object()), "功能未开启");
    EXPECT_EQ(call(forget, {{"id", 1}}), "功能未开启");
    EXPECT_FALSE(ledger.isOpen());
    EXPECT_FALSE(std::filesystem::exists(path));

    live.set(AffectOptions{true});
    EXPECT_EQ(registry.namesIn(ToolVenue::ManagerPrivate).size(), 3U);
    EXPECT_EQ(call(remember, {{"text", "当夜深了时，我少说话"}}), "记下了（#1｜全局）：当夜深了时，我少说话");
    EXPECT_TRUE(ledger.isOpen());
}

TEST(KnowledgeToolTest, RememberGoesThroughTeachingAndDoesNotFade)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());

    EXPECT_EQ(call(remember, {{"text", "  当别人倒苦水时，我只接一句体谅的话 "}, {"search_text", "倒苦水 抱怨 诉苦"}}),
              "记下了（#1｜全局）：当别人倒苦水时，我只接一句体谅的话");
    const auto first = harness.ledger.find(1);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->kind, "habit");
    EXPECT_EQ(first->scopeGroup, 0U);
    EXPECT_EQ(first->searchText, "倒苦水 抱怨 诉苦");
    EXPECT_DOUBLE_EQ(first->strength, affect::KnowledgeRules::kTeachingStrength);
    EXPECT_EQ(harness.ledger.authorOf(1), "teaching");
    const auto rows = harness.ledger.history(1);
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows[0].change, "add");
    EXPECT_EQ(rows[0].origin, "teaching");
    const nlohmann::json evidence = nlohmann::json::parse(rows[0].evidenceJson);
    EXPECT_EQ(evidence["by"], kManager);
    EXPECT_EQ(evidence["via"], "tool");
    EXPECT_EQ(allLedgerText(ledgerPath(harness)).find("原话不进账本"), std::string::npos)
        << "只存她写下的那一句";

    EXPECT_EQ(call(remember, {{"text", "当别人倒苦水时，我只接一句体谅的话"}, {"scope", "global"}}),
              "这句本来就记着，算再确认一次（#1｜全局）：当别人倒苦水时，我只接一句体谅的话");
    // 新记的一律全局（ADR-035）：不收挂群、挂人的范围，也不悄悄当成全局记
    EXPECT_EQ(call(remember, {{"text", "当夜深了时，我少说话"}, {"scope", "group:800000002"}}),
              "新记的一律对哪里都算，不分群、不分人；关于某个群、某个人的事实记在群卡、人物卡上。");
    EXPECT_EQ(call(remember, {{"text", "当别人说话直时，我不用绕弯"}, {"scope", "user：20002"}}),
              "新记的一律对哪里都算，不分群、不分人；关于某个群、某个人的事实记在群卡、人物卡上。");
    EXPECT_EQ(harness.ledger.query({}).size(), 1U);
    // 没给检索词时用正文
    EXPECT_EQ(call(remember, {{"text", "当夜深了时，我少说话"}}), "记下了（#2｜全局）：当夜深了时，我少说话");
    EXPECT_EQ(harness.ledger.find(2)->searchText, "当夜深了时，我少说话");
    // 带例子时默认检索词不含例子：最长的正文加例子也不会超过检索词的上限
    const std::string longest = "当" + repeated("字", 75) + "时，我。例：" + repeated("例", 40);
    EXPECT_EQ(call(remember, {{"text", longest}}).rfind("记下了（#3｜全局）", 0), 0U);
    EXPECT_EQ(harness.ledger.find(3)->searchText, "当" + repeated("字", 75) + "时，我。");

    // 旧条目（挂在群上）可以按编号改写成模板；范围保持它自己的
    const std::int64_t legacy =
        seedLegacyKnowledge(ledgerPath(harness), "habit", kGroup, 0, "t_old", "这个群里晚上少说话", harness.now, 1.0,
                            "teaching");
    harness.now += 60;
    EXPECT_EQ(call(remember, {{"text", "当大家晚上斗图时，我插不上话就不出声"}, {"replaces", "#" + std::to_string(legacy)}}),
              "改好了（#" + std::to_string(legacy) + "｜群 800000002）：当大家晚上斗图时，我插不上话就不出声");
    EXPECT_EQ(harness.ledger.find(legacy)->version, 2);

    EXPECT_EQ(call(remember, {{"text", "别人倒苦水时只接一句"}}), "没记下：行为要写成“当…时，我…”。");
    EXPECT_EQ(call(remember, {{"text", "当" + repeated("字", 80) + "时，我"}}), "没记下：正文超过 80 个字。");
    EXPECT_EQ(call(remember, {{"text", "当有人问好时，我回一句"}, {"scope", "群里"}}),
              "新记的一律对哪里都算，不分群、不分人；关于某个群、某个人的事实记在群卡、人物卡上。");
    EXPECT_EQ(call(remember, {{"text", "当有人问好时，我回一句"}, {"replaces", 99}}), "没记下：没有这一条。");
    EXPECT_EQ(call(remember, {{"text", "当有人问好时，我回一句"}, {"replaces", "第二条"}}), "replaces 要填条目编号。");

    // 120 天后：仍有效、强度不变；回想也改不了
    harness.now += 120 * kDay;
    EXPECT_EQ(harness.ledger.find(1)->status, "active");
    EXPECT_DOUBLE_EQ(harness.ledger.find(1)->strength, 1.0);
    affect::KnowledgeChange reflected = change("contradict", "habit", first->key, first->text);
    const affect::KnowledgeRunResult result = harness.ledger.apply({reflected}, harness.reflection());
    EXPECT_TRUE(result.written.empty());
}

TEST(KnowledgeToolTest, ReviewListsEntriesWithScopeStrengthOriginAndTime)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());
    ReviewGuidanceAction review(harness.ledger, affectOn());
    EXPECT_EQ(call(review, nlohmann::json::object()), "认识账本里还没有条目。");

    // 挂人、挂群的是旧条目（ADR-035 之前写下的），翻看照旧按范围列出
    const std::string path = ledgerPath(harness);
    seedLegacyKnowledge(path, "person", 0, kAqing, "t_a", "阿青说话直", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "habit", kGroup, 0, "t_b", "这个群里晚上少说话", harness.now, 1.0, "teaching");
    call(remember, {{"text", "当别人倒苦水时，我只接一句"}});
    const std::string when = [&harness]
    {
        const std::tm local = localTimeOf(static_cast<std::time_t>(harness.now));
        char buffer[32];
        std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &local);
        return std::string(buffer);
    }();

    const std::string everything = call(review, nlohmann::json::object());
    EXPECT_EQ(everything, "认识账本（3 条）：\n"
                          "#3｜全局｜当别人倒苦水时，我只接一句｜强度 1.00｜教导｜最后确认 " + when + "\n"
                          "#2｜群 800000002｜这个群里晚上少说话｜强度 1.00｜教导｜最后确认 " + when + "\n"
                          "#1｜关于 20002｜阿青说话直｜强度 1.00｜教导｜最后确认 " + when)
        << "全局在前，再按群、按人";
    EXPECT_EQ(call(review, {{"scope", "global"}}),
              "全局（1 条）：\n#3｜全局｜当别人倒苦水时，我只接一句｜强度 1.00｜教导｜最后确认 " + when);
    EXPECT_NE(call(review, {{"scope", "user:20002"}}).find("阿青说话直"), std::string::npos);
    EXPECT_EQ(call(review, {{"scope", "user:30003"}}), "关于 30003：没有条目。");
    const std::string one = call(review, {{"id", 2}});
    EXPECT_NE(one.find("#2｜群 800000002｜这个群里晚上少说话"), std::string::npos) << one;
    EXPECT_NE(one.find("新增·教导｜这个群里晚上少说话"), std::string::npos) << one;
    EXPECT_EQ(call(review, {{"id", 99}}), "没有这一条。");
}

// 说话方式（ADR-044）：翻看时标明“说话方式”，全局范围也列得出来；可按编号改写、撤回，改写后仍是 style
TEST(KnowledgeToolTest, StyleEntriesCanBeReviewedRewrittenAndWithdrawn)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());
    ReviewGuidanceAction review(harness.ledger, affectOn());
    ForgetGuidanceAction forget(harness.ledger, affectOn());
    const auto added = harness.ledger.apply(
        {change("add", "style", "s", "当群友在句尾带“（”时，我也带一个“（”")}, heard(harness, parenLines()));
    ASSERT_EQ(added.written.size(), 1U);
    const std::int64_t id = added.written.front();

    const std::string everything = call(review, nlohmann::json::object());
    EXPECT_NE(everything.find("#" + std::to_string(id) + "｜说话方式｜当群友在句尾带“（”时，我也带一个“（”"),
              std::string::npos);
    const std::string global = call(review, {{"scope", "global"}});
    EXPECT_NE(global.find("全局（1 条）：\n#" + std::to_string(id) + "｜说话方式｜"), std::string::npos)
        << "scope=global 也列说话方式";

    // 部署者按编号改写：不核对群聊证据（教导不经群聊材料），只要仍有标记
    const std::string rewritten =
        call(remember, {{"text", "当群友句尾带“（”时，我也在句尾补一个“（”"},
                        {"replaces", "#" + std::to_string(id)}});
    EXPECT_EQ(rewritten.rfind("改好了（#" + std::to_string(id) + "｜说话方式）：", 0), 0U) << rewritten;
    EXPECT_EQ(harness.ledger.find(id)->kind, "style");
    EXPECT_EQ(harness.ledger.find(id)->text, "当群友句尾带“（”时，我也在句尾补一个“（”");

    EXPECT_EQ(call(forget, {{"id", id}}),
              "#" + std::to_string(id) + " 不作数了（变化记录还在）：当群友句尾带“（”时，我也在句尾补一个“（”");
    EXPECT_EQ(harness.ledger.find(id)->status, "withdrawn");
}

TEST(KnowledgeToolTest, ForgetWithdrawsWithHistoryOrClearsAWholeScope)
{
    LedgerHarness harness;
    RememberGuidanceAction remember(harness.ledger, affectOn());
    ForgetGuidanceAction forget(harness.ledger, affectOn());
    std::vector<std::uint64_t> erasedGroups;
    forget.setGroupEraser([&](std::uint64_t groupId)
                          {
                              erasedGroups.push_back(groupId);
                              return affect::GroupForgetResult{harness.ledger.forgetGroup(groupId), 2, 3, false};
                          });
    call(remember, {{"text", "当夜深了时，我少说话"}});
    const std::string path = ledgerPath(harness);
    seedLegacyKnowledge(path, "person", 0, kAqing, "t_a", "阿青说话直", harness.now, 1.0, "teaching");
    seedLegacyKnowledge(path, "habit", kGroup, 0, "t_b", "这个群爱斗图", harness.now, 1.0, "teaching");

    harness.now += 60;
    EXPECT_EQ(call(forget, {{"id", 1}}), "#1 不作数了（变化记录还在）：当夜深了时，我少说话");
    EXPECT_EQ(harness.ledger.find(1)->status, "withdrawn");
    const auto rows = harness.ledger.history(1);
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0].change, "withdraw");
    EXPECT_EQ(rows[0].origin, "teaching");
    EXPECT_EQ(call(forget, {{"id", 1}}), "没忘掉：这一条已经撤回了。");
    EXPECT_EQ(call(forget, {{"id", 99}}), "没忘掉：没有这一条。");

    EXPECT_EQ(call(forget, {{"scope", "global"}}), "全局的只能按 id 一条一条撤回。");
    EXPECT_EQ(call(forget, {{"id", 2}, {"scope", "user:20002"}}), "id 和 scope 只给一个。");
    EXPECT_EQ(call(forget, nlohmann::json::object()), "id 和 scope 只给一个。");
    EXPECT_EQ(call(forget, {{"scope", "user:20002"}}), "关于 20002 的 1 条删了（连同变化记录）。");
    EXPECT_FALSE(harness.ledger.find(2));
    EXPECT_TRUE(harness.ledger.history(2).empty());
    EXPECT_TRUE(erasedGroups.empty()) << "按人忘掉不动群卡";
    EXPECT_EQ(call(forget, {{"scope", "user:20002"}}), "关于 20002 本来就没有条目。");
    // 按群忘掉时，那个群的群卡与等着重发的回想一起删（ADR-036、ADR-037）
    EXPECT_EQ(call(forget, {{"scope", "group:800000002"}}),
              "群 800000002 的 1 条删了（连同变化记录）。群卡 2 项也删了。等着重新回想的 3 份旧群聊也删了。");
    EXPECT_EQ(erasedGroups, (std::vector<std::uint64_t>{kGroup}));
}
