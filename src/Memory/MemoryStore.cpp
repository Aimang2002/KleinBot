#include "MemoryStore.h"
#include "AliasList.h"
#include "FactHistorySql.h"
#include "MemoryQueryPlanner.h"
#include "TextRecall.h"
#include "../Log/Log.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"
#include <algorithm>
#include <ctime>
#include <set>
#include <unordered_map>

namespace
{
// 写入质量（S3c）用的小工具
std::size_t codepointCount(const std::string &text)
{
    std::size_t count = 0;
    for (const unsigned char character : text)
        if ((character & 0xC0) != 0x80)
            ++count;
    return count;
}

std::string asciiLower(std::string text)
{
    for (char &character : text)
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
    return text;
}

// 能拿来认主体的名字：至少 2 个字、不是 subject_key 那样的标识（“我”“user:self”不算）
bool usableName(const std::string &name)
{
    return codepointCount(name) >= 2 && name.find(':') == std::string::npos;
}
} // namespace

namespace
{
std::string escapeLikePattern(const std::string &value)
{
    std::string escaped;
    escaped.reserve(value.size());
    for (char character : value)
    {
        if (character == '%' || character == '_' || character == '\\')
            escaped.push_back('\\');
        escaped.push_back(character);
    }
    return escaped;
}

// 来源（ADR-049）：之前建的表没有这两列。旧行补成“不知道来源、有原文行”，与它们实际的情况一致
void addOriginColumns(sqlite3 *db)
{
    for (const char *table : {"memories", "memory_current_facts", "memory_fact_history"})
    {
        addColumnIfMissing(db, table, "origin", "TEXT NOT NULL DEFAULT ''");
        addColumnIfMissing(db, table, "has_source_rows", "INTEGER NOT NULL DEFAULT 1");
    }
    // 实体没有来源行号，只需要知道名字与别名从哪来
    addColumnIfMissing(db, "memory_entities", "origin", "TEXT NOT NULL DEFAULT ''");
}

void createTables(sqlite3 *db)
{
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS memories ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " user_id INTEGER NOT NULL,"
               " memory_key TEXT NOT NULL,"
               " memory_type TEXT NOT NULL,"
               " canonical_text TEXT NOT NULL,"
               " search_text TEXT NOT NULL,"
               " importance REAL NOT NULL DEFAULT 0.5,"
               " confidence REAL NOT NULL DEFAULT 0.5,"
               " source_start_id INTEGER NOT NULL DEFAULT 0,"
               " source_end_id INTEGER NOT NULL DEFAULT 0,"
               " active INTEGER NOT NULL DEFAULT 1,"
               " created_at INTEGER NOT NULL,"
               " updated_at INTEGER NOT NULL,"
               " origin TEXT NOT NULL DEFAULT '',"
               " has_source_rows INTEGER NOT NULL DEFAULT 1,"
               " UNIQUE(user_id, memory_key));");
    executeSql(db,
               "CREATE INDEX IF NOT EXISTS idx_memories_user_active "
               "ON memories(user_id, active, updated_at);");
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS memory_entities ("
               " user_id INTEGER NOT NULL,"
               " entity_key TEXT NOT NULL,"
               " entity_type TEXT NOT NULL,"
               " canonical_name TEXT NOT NULL,"
               " aliases TEXT NOT NULL DEFAULT '',"
               " created_at INTEGER NOT NULL,"
               " updated_at INTEGER NOT NULL,"
               " origin TEXT NOT NULL DEFAULT '',"
               " PRIMARY KEY(user_id, entity_key));"
               "CREATE TABLE IF NOT EXISTS memory_current_facts ("
               " user_id INTEGER NOT NULL,"
               " memory_key TEXT NOT NULL,"
               " subject_key TEXT NOT NULL,"
               " predicate TEXT NOT NULL,"
               " value_text TEXT NOT NULL,"
               " memory_type TEXT NOT NULL,"
               " canonical_text TEXT NOT NULL,"
               " search_text TEXT NOT NULL,"
               " importance REAL NOT NULL DEFAULT 0.5,"
               " confidence REAL NOT NULL DEFAULT 0.5,"
               " source_start_id INTEGER NOT NULL DEFAULT 0,"
               " source_end_id INTEGER NOT NULL DEFAULT 0,"
               " updated_at INTEGER NOT NULL,"
               " active INTEGER NOT NULL DEFAULT 1,"
               " origin TEXT NOT NULL DEFAULT '',"
               " has_source_rows INTEGER NOT NULL DEFAULT 1,"
               " PRIMARY KEY(user_id, subject_key, predicate));"
               "CREATE TABLE IF NOT EXISTS memory_fact_history ("
               " id INTEGER PRIMARY KEY AUTOINCREMENT,"
               " user_id INTEGER NOT NULL,"
               " memory_key TEXT NOT NULL,"
               " subject_key TEXT NOT NULL,"
               " predicate TEXT NOT NULL,"
               " value_text TEXT NOT NULL,"
               " memory_type TEXT NOT NULL,"
               " canonical_text TEXT NOT NULL,"
               " search_text TEXT NOT NULL,"
               " importance REAL NOT NULL DEFAULT 0.5,"
               " confidence REAL NOT NULL DEFAULT 0.5,"
               " source_start_id INTEGER NOT NULL DEFAULT 0,"
               " source_end_id INTEGER NOT NULL DEFAULT 0,"
               " valid_from_source_id INTEGER NOT NULL DEFAULT 0,"
               " valid_to_source_id INTEGER,"
               " status TEXT NOT NULL,"
               " created_at INTEGER NOT NULL,"
               " origin TEXT NOT NULL DEFAULT '',"
               " has_source_rows INTEGER NOT NULL DEFAULT 1);"
               "CREATE INDEX IF NOT EXISTS idx_memory_current_fact_lookup "
               "ON memory_current_facts(user_id, subject_key, predicate, active);"
               "CREATE INDEX IF NOT EXISTS idx_memory_fact_history_lookup "
               "ON memory_fact_history(user_id, subject_key, predicate, valid_from_source_id);");
    addOriginColumns(db);
}

// 一项事实。查当前值与查历史的前 13 列相同，依次是主体（标识、类型、名字、别名）、谓词、值、类型、
// 两段文字、重要性、把握、来源起止。namesVisible 为假 = 够不着实体的来源，只剩 subject_key 可说，和没有实体行时一样
StructuredFactResult readFact(const SqliteStatement &row, uint64_t user_id, bool namesVisible)
{
    StructuredFactResult fact;
    fact.user_id = user_id;
    fact.subject_key = row.text(0);
    fact.subject_type = namesVisible ? row.text(1) : std::string();
    fact.subject_name = namesVisible ? row.text(2) : fact.subject_key;
    fact.subject_aliases = namesVisible ? row.text(3) : std::string();
    fact.predicate = row.text(4);
    fact.value_text = row.text(5);
    fact.memory_type = row.text(6);
    fact.canonical_text = row.text(7);
    fact.search_text = row.text(8);
    fact.importance = row.real(9);
    fact.confidence = row.real(10);
    fact.source_start_id = row.integer(11);
    fact.source_end_id = row.integer(12);
    return fact;
}
}

MemoryStore::MemoryStore(const std::string &dbPath, WallClock clock)
    : clock(orSystemClock(std::move(clock))), db(openStore(dbPath, "memory", {createTables}, "长期记忆不可用"))
{
}

bool MemoryStore::isOpen() const
{
    std::lock_guard<std::mutex> lock(dbMutex);
    return db != nullptr;
}

std::vector<SourceSpan> MemoryStore::spansAcross(uint64_t user_id, int64_t firstSourceId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr || firstSourceId <= 0)
        return {};
    const std::string across =
        " WHERE user_id=?1 AND source_start_id<?2 AND source_end_id>=?2 AND has_source_rows=1 AND ";
    const std::string columns = "SELECT source_start_id, source_end_id, origin FROM ";
    std::vector<SourceSpan> spans;
    const bool read = readWhole("查跨过撤回点的记忆", [&]
    {
        // 历史也要看：一批写下的事实可能已经被别的批取代，只剩历史里的一版；也可能只留下一块墓碑
        SqliteStatement rows(db, columns + "memories" + across + "active=1 UNION " + columns + "memory_current_facts" +
                                     across + "active=1 UNION " + columns + "memory_fact_history" + across +
                                     "(status IN ('active','superseded') OR " + fact_history::kTombstone + ");");
        rows.bind(user_id, firstSourceId);
        while (rows.next())
            spans.push_back({rows.integer(0), rows.integer(1), rows.text(2)});
    });
    if (!read)
        return {};
    return spans;
}

std::optional<std::vector<MemoryItem>> MemoryStore::search(uint64_t user_id,
                                                           const std::vector<std::string> &queries,
                                                           std::size_t limit, const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    const RecallQueryPlan plan = buildRecallQueryPlan(queries);
    if (plan.terms.empty() || limit == 0)
        return std::vector<MemoryItem>{};

    const char *sql =
        "SELECT id, memory_key, memory_type, canonical_text, search_text, importance, confidence,"
        " source_start_id, source_end_id, created_at, updated_at, origin, has_source_rows "
        "FROM memories WHERE user_id=? AND active=1 "
        "AND (canonical_text LIKE ? ESCAPE '\\' OR search_text LIKE ? ESCAPE '\\') "
        "ORDER BY updated_at DESC;";

    std::unordered_map<int64_t, MemoryItem> uniqueItems;
    const std::size_t candidateLimit = std::max<std::size_t>(32, limit * 8);
    const bool read = readWhole("搜长期记忆", [&]
    {
        for (const auto &term : plan.terms)
        {
            const std::string pattern = "%" + escapeLikePattern(term.text) + "%";
            SqliteStatement rows(db, sql);
            rows.bind(user_id, pattern, pattern);
            // 边读边数，不写成 SQL 的 LIMIT：够不着的不能占名额
            std::size_t visibleRows = 0;
            while (visibleRows < candidateLimit && rows.next())
            {
                MemoryItem item;
                item.origin = rows.text(11);
                if (!reach.canSee(item.origin))
                    continue;
                ++visibleRows;
                item.id = rows.integer(0);
                item.user_id = user_id;
                item.memory_key = rows.text(1);
                item.memory_type = rows.text(2);
                item.canonical_text = rows.text(3);
                item.search_text = rows.text(4);
                item.importance = rows.real(5);
                item.confidence = rows.real(6);
                item.source_start_id = rows.integer(7);
                item.source_end_id = rows.integer(8);
                item.created_at = rows.integer(9);
                item.updated_at = rows.integer(10);
                item.has_source_rows = rows.integer(12) != 0;
                item.relevance = scoreRecallText(
                    plan, item.canonical_text + " " + item.search_text) +
                    item.importance * 2.0 + item.confidence;
                uniqueItems[item.id] = std::move(item);
            }
        }
    });
    if (!read)
        return std::nullopt;

    std::vector<MemoryItem> result;
    result.reserve(uniqueItems.size());
    for (auto &entry : uniqueItems)
        result.push_back(std::move(entry.second));
    std::sort(result.begin(), result.end(), [](const MemoryItem &left, const MemoryItem &right) {
        if (left.relevance != right.relevance)
            return left.relevance > right.relevance;
        return left.updated_at > right.updated_at;
    });
    if (result.size() > limit)
        result.resize(limit);
    return result;
}

std::optional<std::vector<StructuredFactResult>> MemoryStore::searchFacts(
    uint64_t user_id, const std::vector<StructuredFactQuery> &queries, std::size_t limit,
    const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::vector<StructuredFactResult> results;
    if (limit == 0)
        return results;

    std::set<std::string> uniqueResults;
    for (const auto &query : queries)
    {
        const std::string temporal = query.temporal == "earliest" ||
                                             query.temporal == "previous" ||
                                             query.temporal == "timeline"
                                         ? query.temporal
                                         : "current";
        const RecallQueryPlan subjectPlan = buildRecallQueryPlan({query.subject});
        const RecallQueryPlan predicatePlan = buildRecallQueryPlan({query.predicate});
        auto relevanceFor = [&](const StructuredFactResult &fact) {
            const std::string subjectText = fact.subject_key + " " + fact.subject_type + " " +
                                            fact.subject_name + " " + fact.subject_aliases;
            double relevance = query.subject.empty() ? 10.0 : scoreRecallText(subjectPlan, subjectText);
            if (!query.subject.empty() && relevance <= 0.0)
                return 0.0;
            const std::string predicateText = fact.predicate + " " + fact.canonical_text +
                                              " " + fact.search_text;
            const double predicateRelevance = query.predicate.empty()
                                                  ? 10.0
                                                  : scoreRecallText(predicatePlan, predicateText);
            if (!query.predicate.empty() && predicateRelevance <= 0.0)
                return 0.0;
            if (query.subject == fact.subject_key || query.subject == fact.subject_name)
                relevance += 20.0;
            if (query.predicate == fact.predicate)
                relevance += 20.0;
            return relevance + predicateRelevance + fact.importance * 2.0 + fact.confidence;
        };

        std::vector<StructuredFactResult> candidates;
        if (temporal == "current")
        {
            const char *sql =
                "SELECT f.subject_key, COALESCE(e.entity_type,''),"
                " COALESCE(e.canonical_name,f.subject_key), COALESCE(e.aliases,''),"
                " f.predicate, f.value_text, f.memory_type, f.canonical_text, f.search_text,"
                " f.importance, f.confidence, f.source_start_id, f.source_end_id, f.updated_at,"
                " f.origin, f.has_source_rows, COALESCE(e.origin,'') "
                "FROM memory_current_facts f LEFT JOIN memory_entities e "
                "ON e.user_id=f.user_id AND e.entity_key=f.subject_key "
                // 没有给召回看的那一句：程序自己用的记号，不出现
                "WHERE f.user_id=? AND f.active=1 AND f.canonical_text<>'';";
            const bool read = readWhole("查现在的事实", [&]
            {
                SqliteStatement rows(db, sql);
                rows.bind(user_id);
                while (rows.next())
                {
                    if (!reach.canSee(rows.text(14)))
                        continue;
                    StructuredFactResult fact = readFact(rows, user_id, reach.canSee(rows.text(16)));
                    fact.origin = rows.text(14);
                    fact.has_source_rows = rows.integer(15) != 0;
                    fact.valid_from_source_id = fact.source_start_id;
                    fact.status = "active";
                    fact.temporal = temporal;
                    fact.relevance = relevanceFor(fact);
                    if (fact.relevance > 0.0)
                        candidates.push_back(std::move(fact));
                }
            });
            if (!read)
                return std::nullopt;
        }
        else
        {
            const char *sql =
                "SELECT h.subject_key, COALESCE(e.entity_type,''),"
                " COALESCE(e.canonical_name,h.subject_key), COALESCE(e.aliases,''),"
                " h.predicate, h.value_text, h.memory_type, h.canonical_text, h.search_text,"
                " h.importance, h.confidence, h.source_start_id, h.source_end_id,"
                " h.valid_from_source_id, COALESCE(h.valid_to_source_id,0), h.status,"
                " h.origin, h.has_source_rows, COALESCE(e.origin,'') "
                "FROM memory_fact_history h LEFT JOIN memory_entities e "
                "ON e.user_id=h.user_id AND e.entity_key=h.subject_key "
                "WHERE h.user_id=? AND h.status NOT IN ('removed','retracted') AND h.canonical_text<>'' "
                // 借来的行号会相同，相同时先写的在前
                "ORDER BY h.valid_from_source_id ASC, h.subject_key, h.predicate, h.id;";
            const bool read = readWhole("查事实的历史", [&]
            {
                SqliteStatement rows(db, sql);
                rows.bind(user_id);
                while (rows.next())
                {
                    if (!reach.canSee(rows.text(16)))
                        continue;
                    StructuredFactResult fact = readFact(rows, user_id, reach.canSee(rows.text(18)));
                    fact.origin = rows.text(16);
                    fact.has_source_rows = rows.integer(17) != 0;
                    fact.valid_from_source_id = rows.integer(13);
                    fact.valid_to_source_id = rows.integer(14);
                    fact.status = rows.text(15);
                    fact.temporal = temporal;
                    fact.relevance = relevanceFor(fact);
                    if (fact.relevance > 0.0)
                        candidates.push_back(std::move(fact));
                }
            });
            if (!read)
                return std::nullopt;

            std::unordered_map<std::string, std::vector<StructuredFactResult>> grouped;
            for (auto &candidate : candidates)
                grouped[candidate.subject_key + "\n" + candidate.predicate].push_back(std::move(candidate));
            candidates.clear();
            for (auto &entry : grouped)
            {
                auto &versions = entry.second;
                std::stable_sort(versions.begin(), versions.end(), [](const StructuredFactResult &left,
                                                                      const StructuredFactResult &right) {
                    return left.valid_from_source_id < right.valid_from_source_id;
                });
                if (temporal == "earliest" && !versions.empty())
                    candidates.push_back(std::move(versions.front()));
                else if (temporal == "previous" && versions.size() >= 2)
                    candidates.push_back(std::move(versions[versions.size() - 2]));
                else if (temporal == "timeline")
                {
                    for (auto &version : versions)
                        candidates.push_back(std::move(version));
                }
            }
        }

        for (auto &candidate : candidates)
        {
            const std::string uniqueKey = candidate.temporal + "\n" + candidate.subject_key + "\n" +
                                          candidate.predicate + "\n" + candidate.value_text + "\n" +
                                          std::to_string(candidate.source_start_id);
            if (uniqueResults.insert(uniqueKey).second)
                results.push_back(std::move(candidate));
        }
    }

    std::sort(results.begin(), results.end(), [](const StructuredFactResult &left,
                                                 const StructuredFactResult &right) {
        if (left.relevance != right.relevance)
            return left.relevance > right.relevance;
        if (left.temporal == "timeline" && right.temporal == "timeline")
            return left.valid_from_source_id < right.valid_from_source_id;
        return left.source_start_id > right.source_start_id;
    });
    if (results.size() > limit)
        results.resize(limit);
    return results;
}

std::vector<StructuredFactQuery> MemoryStore::planFactQueries(
    uint64_t user_id, const std::string &text, std::size_t limit, const RecallReach &reach)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr || text.empty() || limit == 0)
        return {};

    struct Candidate
    {
        StructuredFactQuery query;
        double score = 0.0;
    };

    const char *sql =
        "SELECT f.subject_key, f.predicate, f.canonical_text, f.search_text,"
        " COALESCE(e.canonical_name,f.subject_key), COALESCE(e.aliases,''), f.origin, COALESCE(e.origin,'') "
        "FROM memory_current_facts f LEFT JOIN memory_entities e "
        "ON e.user_id=f.user_id AND e.entity_key=f.subject_key "
        "WHERE f.user_id=? AND f.active=1 AND f.canonical_text<>'';";
    std::vector<Candidate> candidates;
    const bool read = readWhole("查这句话问的是哪项事实", [&]
    {
        SqliteStatement rows(db, sql);
        rows.bind(user_id);
        while (rows.next())
        {
            if (!reach.canSee(rows.text(6)))
                continue;
            const bool namesVisible = reach.canSee(rows.text(7));
            const std::string subjectKey = rows.text(0);
            const std::string predicate = rows.text(1);
            const std::string canonicalText = rows.text(2);
            const std::string searchText = rows.text(3);
            const std::string subjectName = namesVisible ? rows.text(4) : subjectKey;
            const std::string aliases = namesVisible ? rows.text(5) : std::string();

            const RecallQueryPlan subjectPlan = buildRecallQueryPlan(
                {subjectKey, subjectName, aliases});
            const RecallQueryPlan predicatePlan = buildRecallQueryPlan(
                {predicate, canonicalText, searchText});
            double subjectScore = scoreRecallText(subjectPlan, text);
            if (subjectKey == "user:self" &&
                (text.find("我") != std::string::npos || text.find("我的") != std::string::npos))
                subjectScore += 20.0;
            if (!subjectName.empty() && text.find(subjectName) != std::string::npos)
                subjectScore += 20.0;
            if (subjectScore <= 0.0)
                continue;

            double predicateScore = scoreRecallText(predicatePlan, text);
            if (text.find(predicate) != std::string::npos)
                predicateScore += 20.0;
            if (predicateScore <= 0.0)
                continue;

            Candidate candidate;
            candidate.query.subject = subjectKey;
            candidate.query.predicate = predicate;
            candidate.query.temporal = detectFactTemporal(text);
            candidate.score = subjectScore + predicateScore;
            candidates.push_back(std::move(candidate));
        }
    });
    if (!read)
        return {};

    std::sort(candidates.begin(), candidates.end(), [](const Candidate &left,
                                                       const Candidate &right) {
        if (left.score != right.score)
            return left.score > right.score;
        if (left.query.subject != right.query.subject)
            return left.query.subject < right.query.subject;
        return left.query.predicate < right.query.predicate;
    });
    if (candidates.empty())
        return {};

    const double minimumScore = std::max(6.0, candidates.front().score - 6.0);
    std::vector<StructuredFactQuery> result;
    std::set<std::string> uniqueQueries;
    for (const auto &candidate : candidates)
    {
        if (candidate.score < minimumScore || result.size() >= limit)
            break;
        const std::string key = candidate.query.subject + "\n" + candidate.query.predicate +
                                "\n" + candidate.query.temporal;
        if (uniqueQueries.insert(key).second)
            result.push_back(candidate.query);
    }
    return result;
}

std::optional<std::vector<SubjectSlot>> MemoryStore::cardSlots(uint64_t user_id)
{
    return subjectSlots(user_id, "user:self", "card.");
}

bool MemoryStore::setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                              const std::string &canonicalText, int64_t sourceId, const std::string &origin,
                              bool hasSourceRows)
{
    if (user_id == 0)
        return false;
    SubjectSlotWrite write;
    write.subjectKey = "user:self";
    write.subjectType = "user";
    write.subjectName = "用户本人";
    write.predicate = predicate;
    write.memoryKey = predicate; // 卡片事实的 memory_key 就是谓词
    write.value = value;
    write.canonicalText = canonicalText;
    write.sourceId = sourceId;
    write.origin = origin;
    write.hasSourceRows = hasSourceRows;
    return setSubjectSlot(user_id, write);
}

std::optional<std::vector<SubjectSlot>> MemoryStore::subjectSlots(uint64_t owner, const std::string &subjectKey,
                                                                  const std::string &predicatePrefix)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::vector<SubjectSlot> slots;
    if (subjectKey.empty())
        return slots;
    const bool read = readWhole("读一个主体的一组事实", [&]
    {
        // 前缀按字面比较（不用 LIKE：前缀里的 _ 与 % 不该当通配符）
        SqliteStatement rows(
            db, "SELECT predicate, value_text, origin FROM memory_current_facts "
                "WHERE user_id=? AND subject_key=? AND active=1 AND substr(predicate, 1, length(?))=? "
                "ORDER BY predicate;");
        rows.bind(owner, subjectKey, predicatePrefix, predicatePrefix);
        while (rows.next())
            slots.push_back({rows.text(0), rows.text(1), rows.text(2)});
    });
    if (!read)
        return std::nullopt;
    return slots;
}

std::vector<std::string> MemoryStore::predicatesInUse(uint64_t owner, const std::string &subjectPrefix,
                                                      const std::string &predicatePrefix)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return {};
    std::vector<std::string> predicates;
    const bool read = readWhole("查用过的事实名", [&]
    {
        // 前缀按字面比较（不用 LIKE：前缀里的 _ 与 % 不该当通配符）
        SqliteStatement rows(
            db, "SELECT predicate, COUNT(DISTINCT subject_key) AS used FROM memory_current_facts "
                "WHERE user_id=?1 AND active=1 AND substr(subject_key, 1, length(?2))=?2 "
                "AND substr(predicate, 1, length(?3))=?3 GROUP BY predicate ORDER BY used DESC, predicate;");
        rows.bind(owner, subjectPrefix, predicatePrefix);
        while (rows.next())
            predicates.push_back(rows.text(0));
    });
    if (!read)
        return {};
    return predicates;
}

ExtractionContext MemoryStore::extractionContext(uint64_t user_id, const std::string &text,
                                                 const RecallReach &reach)
{
    ExtractionContext context;
    if (user_id == 0 || text.empty())
        return context;
    {
        std::lock_guard<std::mutex> lock(dbMutex);
        if (db == nullptr)
            return context;
        const std::string haystack = asciiLower(text);
        std::vector<KnownSubject> mentioned;
        std::vector<KnownSubject> others;
        const bool read = readWhole("查已有的主体", [&]
        {
            SqliteStatement rows(db, "SELECT entity_key, canonical_name, aliases, origin FROM memory_entities "
                                     "WHERE user_id=? ORDER BY updated_at DESC, entity_key;");
            rows.bind(user_id);
            while (rows.next())
            {
                if (!reach.canSee(rows.text(3)))
                    continue;
                KnownSubject subject;
                subject.key = rows.text(0);
                subject.name = rows.text(1);
                subject.aliases = rows.text(2);
                std::vector<std::string> names = splitAliases(subject.aliases);
                names.push_back(subject.name);
                const bool hit = std::any_of(names.begin(), names.end(), [&haystack](const std::string &name)
                { return usableName(name) && haystack.find(asciiLower(name)) != std::string::npos; });
                (hit ? mentioned : others).push_back(std::move(subject));
            }
        });
        // 没读成就一个都不列，照样提取：至多另起一个名字；停下来的话，这一批说过的就学不到了
        if (read)
            for (std::vector<KnownSubject> *group : {&mentioned, &others})
                for (KnownSubject &subject : *group)
                    if (context.subjects.size() < MemoryWriteQualityRules::kMaxSubjects)
                        context.subjects.push_back(std::move(subject));
    }

    // 相关的已有事实与记忆：与聊天召回同一套打分；人物卡的槽位不列（批量提取不碰）；同一段话只列一次
    std::set<std::string> seen;
    const auto noteSource = [&context](const auto &listed)
    {
        if (listed.has_source_rows)
            context.latest_source_id = std::max(context.latest_source_id, listed.source_end_id);
    };
    const auto knownFacts = searchFacts(user_id, {StructuredFactQuery{"", text, "current"}},
                                        MemoryWriteQualityRules::kMaxRelatedFacts * 2, reach);
    for (const StructuredFactResult &fact : knownFacts.value_or(std::vector<StructuredFactResult>{}))
    {
        if (context.related.size() >= MemoryWriteQualityRules::kMaxRelatedFacts)
            break;
        if (fact.predicate.rfind("card.", 0) == 0 || !seen.insert(fact.canonical_text).second)
            continue;
        context.related.push_back({fact.subject_key + " · " + fact.predicate, fact.value_text});
        noteSource(fact);
    }
    const std::size_t facts = context.related.size();
    const auto knownMemories = search(user_id, {text}, MemoryWriteQualityRules::kMaxRelatedMemories * 2, reach);
    for (const MemoryItem &memory : knownMemories.value_or(std::vector<MemoryItem>{}))
    {
        if (context.related.size() - facts >= MemoryWriteQualityRules::kMaxRelatedMemories)
            break;
        if (!seen.insert(memory.canonical_text).second)
            continue;
        context.related.push_back({memory.memory_key, memory.canonical_text});
        noteSource(memory);
    }
    return context;
}

std::vector<std::string> MemoryStore::aliasExpansions(uint64_t user_id, const std::vector<std::string> &queries,
                                                      std::size_t limit, const RecallReach &reach)
{
    if (user_id == 0 || limit == 0 || queries.empty())
        return {};
    std::string haystack;
    for (const std::string &query : queries)
        haystack += asciiLower(query) + "\n";
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return {};
    std::vector<std::string> extra;
    std::set<std::string> added;
    const bool read = readWhole("查别名", [&]
    {
        SqliteStatement rows(db, "SELECT canonical_name, aliases, origin FROM memory_entities WHERE user_id=? "
                                 "ORDER BY updated_at DESC, entity_key;");
        rows.bind(user_id);
        while (extra.size() < limit && rows.next())
        {
            if (!reach.canSee(rows.text(2)))
                continue;
            std::vector<std::string> names;
            const std::string canonical = rows.text(0);
            if (usableName(canonical))
                names.push_back(canonical);
            for (const std::string &alias : splitAliases(rows.text(1)))
                if (usableName(alias))
                    names.push_back(alias);
            const bool hit = std::any_of(names.begin(), names.end(), [&haystack](const std::string &name)
            { return haystack.find(asciiLower(name)) != std::string::npos; });
            if (!hit)
                continue;
            for (const std::string &name : names)
            {
                if (extra.size() >= limit)
                    break;
                const std::string lowered = asciiLower(name);
                if (haystack.find(lowered) != std::string::npos || !added.insert(lowered).second)
                    continue;
                extra.push_back(name);
            }
        }
    });
    if (!read)
        return {};
    return extra;
}
