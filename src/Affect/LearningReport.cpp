#include "LearningReport.h"

#include "KnowledgeRows.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"
#include "../Port/RecallTrace.h"
#include "../utils/LocalDate.h"
#include "../utils/StoredText.h"

#include <algorithm>
#include <map>
#include <set>
#include <utility>

namespace affect
{
namespace
{
const std::string kIsPractice = "k.kind IN ('habit','style') AND k.scope_group=0 AND k.scope_user=0";

// 几句查询看到的是同一刻的库；连接关上时事务自己结束
SqliteConnection openForReading(const std::string &path)
{
    SqliteConnection db = SqliteConnection::openExisting(path);
    executeSql(db, "PRAGMA query_only=ON; BEGIN;");
    return db;
}

// affect 从没启用过就没有这两张表
bool ledgerExists(sqlite3 *db)
{
    return hasColumn(db, "affect_knowledge", "id");
}

// 护栏立起来之前写下的正文可能带着群号、QQ 号，面板上不显示
std::string shownText(const std::string &text)
{
    return utils::hasLongNumber(text) ? "（这一句里有像号码的长数字，不在这里显示）" : text;
}

std::time_t firstMoment(std::time_t now, int days)
{
    return localDayStartBefore(now, days - 1);
}

struct StoredPractice
{
    std::string text;
    std::time_t createdAt = 0;
    bool active = false;
};

// 全部做法，包括放下与撤回的：它们的变化与检验也要数
std::map<std::int64_t, StoredPractice> readPractices(sqlite3 *db)
{
    std::map<std::int64_t, StoredPractice> practices;
    SqliteStatement rows(db, "SELECT k.id, k.text, k.created_at, k.status FROM affect_knowledge k WHERE " +
                                 kIsPractice + ";");
    while (rows.next())
        practices[rows.integer(0)] = {rows.text(1), static_cast<std::time_t>(rows.integer(2)),
                                      rows.text(3) == "active"};
    return practices;
}

// 历史从头读一遍，边读边数
class HistoryCount
{
public:
    HistoryCount(std::time_t now, int days)
        : learnedFrom(firstMoment(now, LearningSummary::kLearnedDays)),
          checkedFrom(firstMoment(now, LearningSummary::kCheckedDays))
    {
        for (int daysAgo = days - 1; daysAgo >= 0; --daysAgo)
        {
            const std::string date = localDateBefore(now, daysAgo);
            dayAt[date] = summary.days.size();
            summary.days.push_back({date});
        }
        chartFrom = firstMoment(now, days);
    }

    void read(sqlite3 *db, const std::map<std::int64_t, StoredPractice> &practices)
    {
        // 新的在前：数作者与检验次数的两个函数要这个顺序。是不是做法在这里认，不让数据库一行行去关联，快一倍
        SqliteStatement rows(db, "SELECT knowledge_id, change, origin, created_at,"
                                 " CASE origin WHEN 'rollback' THEN evidence_json ELSE '{}' END"
                                 " FROM affect_knowledge_history ORDER BY id DESC;");
        while (rows.next())
        {
            const auto practice = practices.find(rows.integer(0));
            if (practice == practices.end())
                continue;
            KnowledgeHistoryRow row;
            row.knowledgeId = practice->first;
            row.change = rows.text(1);
            row.origin = rows.text(2);
            row.createdAt = rows.integer(3);
            row.evidenceJson = rows.text(4);
            count(row);
            if (practice->second.active)
                historyOf[practice->first].push_back(std::move(row));
        }
    }

    LearningSummary summary;
    std::map<std::int64_t, std::vector<KnowledgeHistoryRow>> historyOf; // 在用的那些，新的在前

private:
    void count(const KnowledgeHistoryRow &row)
    {
        if (row.origin != "reflection")
            return;
        if (row.change == "add" && row.createdAt >= learnedFrom)
            ++summary.learnedLately;
        if (row.change == "confirm" && row.createdAt >= checkedFrom)
            ++summary.heldLately;
        if (row.change == "contradict" && row.createdAt >= checkedFrom)
            ++summary.failedLately;
        if (row.createdAt >= chartFrom)
            countOnItsDay(row);
    }

    void countOnItsDay(const KnowledgeHistoryRow &row)
    {
        const auto at = dayAt.find(localDateIsoOf(static_cast<std::time_t>(row.createdAt)));
        if (at == dayAt.end())
            return;
        LearningDay &day = summary.days[at->second];
        if (row.change == "add")
            ++day.added;
        else if (row.change == "modify")
            ++day.rewritten;
        else if (row.change == "retire" || row.change == "withdraw")
            ++day.dropped;
    }

    const std::time_t learnedFrom;
    const std::time_t checkedFrom;
    std::time_t chartFrom = 0;
    std::map<std::string, std::size_t> dayAt;
};

// 每条做法带过几次。执行表一直在长：按时间索引只读这几天的，读一行数一行
std::map<std::int64_t, int> countUses(sqlite3 *db, std::time_t now)
{
    std::map<std::int64_t, int> uses;
    // 决策库没打开过就没有这张表；很早的库里没有这一列
    if (!hasColumn(db, "affect_executions", "recall_json"))
        return uses;
    SqliteStatement rows(db, "SELECT recall_json FROM affect_executions WHERE created_at>=? AND status='sent';");
    rows.bind(static_cast<std::int64_t>(firstMoment(now, LearningSummary::kUsedDays)));
    while (rows.next())
    {
        const nlohmann::json recall = nlohmann::json::parse(rows.text(0), nullptr, false);
        if (!recall.is_object() || !recall.contains("before"))
            continue;
        const std::vector<std::int64_t> ids = RecallTrace::fromJson(recall["before"]).knowledge;
        for (const std::int64_t id : std::set<std::int64_t>(ids.begin(), ids.end()))
            ++uses[id];
    }
    return uses;
}

std::vector<LearnedPractice> practicesInUse(
    const std::map<std::int64_t, StoredPractice> &stored,
    const std::map<std::int64_t, std::vector<KnowledgeHistoryRow>> &historyOf,
    const std::map<std::int64_t, int> &uses)
{
    std::vector<LearnedPractice> practices;
    for (const auto &[id, each] : stored)
    {
        if (!each.active)
            continue;
        LearnedPractice practice;
        practice.id = id;
        practice.text = shownText(each.text);
        practice.learnedOn = localDateIsoOf(each.createdAt);
        if (const auto history = historyOf.find(id); history != historyOf.end())
        {
            knowledge_rows::tallyChecks(history->second, practice.held, practice.failed);
            practice.taught = knowledge_rows::authorFrom(history->second) == "teaching";
        }
        if (const auto used = uses.find(id); used != uses.end())
            practice.used = used->second;
        practices.push_back(std::move(practice));
    }
    return practices;
}
} // namespace

std::size_t LearningSummary::usedLately() const
{
    return static_cast<std::size_t>(std::count_if(practices.begin(), practices.end(),
                                                  [](const LearnedPractice &practice) { return practice.used > 0; }));
}

LearningReport::LearningReport(std::string dbPath) : path(std::move(dbPath)) {}

std::optional<LearningSummary> LearningReport::summary(std::time_t now, int days) const
{
    HistoryCount counted(now, days);
    const bool read = readWhole("读学习记录", [&]
    {
        const SqliteConnection db = openForReading(path);
        if (!ledgerExists(db))
            return;
        const std::map<std::int64_t, StoredPractice> practices = readPractices(db);
        counted.summary.recorded = !practices.empty();
        counted.read(db, practices);
        counted.summary.practices = practicesInUse(practices, counted.historyOf, countUses(db, now));
    });
    if (!read)
        return std::nullopt;
    return std::move(counted.summary);
}

std::optional<std::vector<PracticeChange>> LearningReport::changesOf(std::int64_t id) const
{
    std::vector<PracticeChange> changes;
    const bool read = readWhole("读一条做法的历史", [&]
    {
        const SqliteConnection db = openForReading(path);
        if (!ledgerExists(db))
            return;
        SqliteStatement rows(db, "SELECT h.created_at, h.change, h.origin, h.text FROM affect_knowledge k"
                                 " JOIN affect_knowledge_history h ON h.knowledge_id=k.id"
                                 " WHERE k.id=? AND " + kIsPractice + " ORDER BY h.id DESC;");
        rows.bind(id);
        while (rows.next())
            changes.push_back({localDateIsoOf(static_cast<std::time_t>(rows.integer(0))), rows.text(1), rows.text(2),
                               shownText(rows.text(3))});
    });
    if (!read)
        return std::nullopt;
    return changes;
}
} // namespace affect
