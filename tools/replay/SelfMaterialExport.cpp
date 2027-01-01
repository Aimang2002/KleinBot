#include "SelfMaterialExport.h"

#include "ReplayDump.h"

#include "Affect/KnowledgeGuard.h"
#include "Affect/KnowledgeRows.h"
#include "Memory/GroupCardShape.h"
#include "Persistence/SchemaUpgrade.h"
#include "Persistence/SqliteConnection.h"
#include "Persistence/SqliteStatement.h"
#include "utils/StoredText.h"
#include "utils/Utils.hpp"

#include <map>
#include <set>
#include <sstream>
#include <utility>

namespace replay
{
namespace
{
const std::string kGroupSubject = "group:";
const std::string kCardPrefix = "card.";

bool hasTable(sqlite3 *db, const std::string &table)
{
    SqliteStatement row(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?;");
    row.bind(table);
    return row.next();
}

// 库里还认得出的名字：群友的昵称、群名、人物卡上对别人的称呼（历史表里现在的和换掉的都有）
std::vector<std::string> knownNames(sqlite3 *db)
{
    static const std::pair<const char *, const char *> kNameQueries[] = {
        {"group_messages", "SELECT DISTINCT nickname FROM group_messages WHERE is_self=0;"},
        {"group_cache", "SELECT DISTINCT name FROM group_cache;"},
        {"memory_fact_history", "SELECT DISTINCT value_text FROM memory_fact_history"
                                " WHERE predicate IN ('card.wanted_name','card.my_name');"},
    };
    std::set<std::string> names;
    for (const auto &[table, query] : kNameQueries)
    {
        if (!hasTable(db, table))
            continue;
        SqliteStatement rows(db, query);
        while (rows.next())
            names.insert(rows.text(0));
    }
    // 有人和她同名时，人格里写着她名字的那几行不能跟着去掉
    if (hasTable(db, "group_messages"))
    {
        SqliteStatement own(db, "SELECT DISTINCT nickname FROM group_messages WHERE is_self=1;");
        while (own.next())
            names.erase(own.text(0));
    }
    return {names.begin(), names.end()};
}

// 哪些文字能写进导出的文件，顺便数去掉了几段
class PrivacyFilter
{
public:
    explicit PrivacyFilter(std::vector<std::string> names) : names(std::move(names)) {}

    bool allows(const std::string &text)
    {
        if (!utils::hasLongNumber(text) && !affect::KnowledgeGuard::mentionsNickname(text, names))
            return true;
        ++omitted;
        return false;
    }

    int omittedSoFar() const { return omitted; }

private:
    const std::vector<std::string> names;
    int omitted = 0;
};

std::string allowedLines(const std::string &text, PrivacyFilter &filter)
{
    std::string kept;
    std::istringstream lines(text);
    for (std::string line; std::getline(lines, line);)
        if (filter.allows(line))
            kept += line + "\n";
    return utils::trim(kept);
}

struct StoredPlace
{
    std::uint64_t groupId = 0;
    std::vector<affect::SpeechShape> shapes;
};

std::vector<StoredPlace> storedPlaces(sqlite3 *db)
{
    std::map<std::uint64_t, StoredPlace> places;
    SqliteStatement rows(db, "SELECT subject_key, predicate, value_text FROM memory_current_facts"
                             " WHERE user_id=0 AND active=1 AND value_text<>'' ORDER BY subject_key, predicate;");
    while (rows.next())
    {
        const std::string subject = rows.text(0);
        const std::string predicate = rows.text(1);
        if (subject.rfind(kGroupSubject, 0) != 0 || predicate.rfind(kCardPrefix, 0) != 0)
            continue;
        const std::string attribute = predicate.substr(kCardPrefix.size());
        if (!isSpeechShapeAttribute(attribute))
            continue;
        const std::uint64_t groupId = std::stoull(subject.substr(kGroupSubject.size()));
        places[groupId].groupId = groupId;
        places[groupId].shapes.push_back({attribute, rows.text(2)});
    }
    std::vector<StoredPlace> ordered;
    for (auto &[groupId, place] : places)
        ordered.push_back(std::move(place));
    return ordered;
}

// 从决策与执行记录里数。那个群一条记录都没有时不填：那是没记下来，不是她没说过话
void countPresence(sqlite3 *db, std::uint64_t groupId, affect::SpeechPlace &place)
{
    SqliteStatement span(db, "SELECT COUNT(*), MIN(created_at), MAX(created_at) FROM affect_decisions WHERE group_id=?;");
    span.bind(groupId);
    if (!span.next() || span.integer(0) == 0)
        return;
    constexpr std::int64_t kDaySeconds = 24 * 3600;
    place.days = (span.integer(2) - span.integer(1)) / kDaySeconds + 1;

    SqliteStatement said(db, "SELECT COUNT(*) FROM affect_executions e"
                             " JOIN affect_decisions d ON d.decision_id=e.decision_id"
                             " WHERE d.group_id=? AND e.status='sent' AND e.actual_text<>'';");
    said.bind(groupId);
    if (said.next())
        place.said = said.integer(0);
}

std::vector<affect::SpeechPlace> readPlaces(sqlite3 *db, const std::set<int> &wanted, PrivacyFilter &filter)
{
    const std::vector<StoredPlace> stored = storedPlaces(db);
    for (const int number : wanted)
        if (number < 1 || static_cast<std::size_t>(number) > stored.size())
            throw DumpError("没有第 " + std::to_string(number) + " 处，一共 " + std::to_string(stored.size()) + " 处");

    const bool counted = hasTable(db, "affect_decisions") && hasTable(db, "affect_executions");
    std::vector<affect::SpeechPlace> places;
    for (std::size_t index = 0; index < stored.size(); ++index)
    {
        affect::SpeechPlace place;
        place.number = static_cast<int>(index) + 1;
        if (!wanted.empty() && wanted.count(place.number) == 0)
            continue;
        for (const affect::SpeechShape &shape : stored[index].shapes)
            if (filter.allows(shape.attribute + "：" + shape.value))
                place.shapes.push_back(shape);
        if (place.shapes.empty())
            continue;
        if (counted)
            countPresence(db, stored[index].groupId, place);
        places.push_back(std::move(place));
    }
    return places;
}

std::vector<affect::KnowledgeHistoryRow> historyOf(sqlite3 *db, std::int64_t id)
{
    std::vector<affect::KnowledgeHistoryRow> history;
    // 新的在前：数作者与检验次数的两个函数要这个顺序
    SqliteStatement rows(db, "SELECT change, origin, evidence_json FROM affect_knowledge_history"
                             " WHERE knowledge_id=? ORDER BY id DESC;");
    rows.bind(id);
    while (rows.next())
    {
        affect::KnowledgeHistoryRow row;
        row.change = rows.text(0);
        row.origin = rows.text(1);
        row.evidenceJson = rows.text(2);
        history.push_back(std::move(row));
    }
    return history;
}

// 只取对哪里都算的。她学来的只取做法（habit）；部署者教的连说话方式（style）一起，都要拿来对照
void readPractices(sqlite3 *db, affect::SelfPortraitMaterial &material, PrivacyFilter &filter)
{
    SqliteStatement rows(db, "SELECT id, kind, text FROM affect_knowledge WHERE status='active'"
                             " AND kind IN ('habit','style') AND scope_group=0 AND scope_user=0 ORDER BY id;");
    while (rows.next())
    {
        const std::int64_t id = rows.integer(0);
        const std::string text = rows.text(2);
        const std::vector<affect::KnowledgeHistoryRow> history = historyOf(db, id);
        const bool taught = affect::knowledge_rows::authorFrom(history) == "teaching";
        if ((!taught && rows.text(1) != "habit") || !filter.allows(text))
            continue;
        if (taught)
        {
            material.taught.push_back({id, text});
            continue;
        }
        affect::OwnPractice practice{id, text};
        affect::knowledge_rows::tallyChecks(history, practice.held, practice.failed);
        material.practices.push_back(std::move(practice));
    }
}
} // namespace

ExportedSelfMaterial exportSelfMaterial(const std::string &dbPath, const std::string &soul, const std::set<int> &places)
{
    const SqliteConnection db = SqliteConnection::openReadOnly(dbPath);
    executeSql(db, "BEGIN;"); // 几句查询看到的是同一刻的库；连接关上时事务自己结束
    const bool hasCards = hasTable(db, "memory_current_facts");
    const bool hasLedger = hasTable(db, "affect_knowledge") && hasTable(db, "affect_knowledge_history");
    if (!hasCards && !hasLedger)
        throw DumpError("这份数据库里既没有群卡也没有认识账本，是不是拿错了文件");

    ExportedSelfMaterial result;
    PrivacyFilter filter(knownNames(db));
    result.material.soul = allowedLines(soul, filter);
    if (hasCards)
        result.material.places = readPlaces(db, places, filter);
    else
        result.notes.push_back("库里没有群卡的表，说话形态是空的");
    if (hasLedger)
        readPractices(db, result.material, filter);
    else
        result.notes.push_back("库里没有认识账本的表，做法和教导是空的");
    if (filter.omittedSoFar() > 0)
        result.notes.push_back("有 " + std::to_string(filter.omittedSoFar()) +
                               " 段带着像号码的长数字或认得出的名字，没有导出（人格按行，其余按条）");
    result.notes.push_back("说过多少句只算发出去了的回应；待了多少天是那一处从第一条决策记录到最后一条，"
                           "开始记录之前的不在里面");
    result.notes.push_back("库里还没有“自己的样子”，self 是空的；要试第二次，把上一次结果里的 self 抄进来");
    return result;
}
} // namespace replay
