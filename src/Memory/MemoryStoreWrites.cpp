// MemoryStore 的写入这一半：记下一句话、忘掉一件事、撤回对话、清除。
// 下面的私有函数都在已持 dbMutex 时调用，出错抛 SqliteError，由外层的 writeTogether 整串撤销
#include "MemoryStore.h"
#include "AliasList.h"
#include "FactHistorySql.h"
#include "PersonCard.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../Persistence/SqliteStatement.h"
#include <algorithm>

using fact_history::kTombstone;
using fact_history::saidAtColumn;

namespace
{
// 同 saidAtColumn，从还没入库的一条算
int64_t saidAt(const MemoryItem &item)
{
    return item.source_start_id > 0 ? item.source_start_id : item.source_end_id;
}

bool isCompleteFact(const MemoryItem &item)
{
    return !item.subject_key.empty() && !item.predicate.empty() && !item.value_text.empty();
}

const std::string kVersionColumns =
    "user_id, memory_key, subject_key, predicate, value_text, memory_type, canonical_text, search_text,"
    " importance, confidence, source_start_id, source_end_id, valid_from_source_id, valid_to_source_id,"
    " status, created_at, origin, has_source_rows";
} // namespace

// ---------- 记下、忘掉 ----------

MemoryWriteResult MemoryStore::upsert(const MemoryItem &item)
{
    return applyOne({"upsert", item});
}

MemoryWriteResult MemoryStore::forget(const MemoryItem &named)
{
    return applyOne({"delete", named});
}

MemoryWriteResult MemoryStore::applyOne(const MemoryMutation &mutation)
{
    const std::optional<MemoryWriteCounts> counts = apply({mutation});
    if (!counts)
        return MemoryWriteResult::Failed;
    if (counts->written > 0)
        return MemoryWriteResult::Written;
    if (counts->forgotten > 0)
        return MemoryWriteResult::Forgotten;
    return counts->notFound > 0 ? MemoryWriteResult::NotFound : MemoryWriteResult::Unchanged;
}

std::optional<MemoryWriteCounts> MemoryStore::apply(const std::vector<MemoryMutation> &mutations)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    MemoryWriteCounts counts;
    if (mutations.empty())
        return counts;
    const bool stored = writeTogether(db, "长期记忆写入", [&]
    {
        for (const MemoryMutation &mutation : mutations)
        {
            if (mutation.action == "delete")
                ++(forgetNamed(mutation.item) ? counts.forgotten : counts.notFound);
            else
                ++(writeStatement(mutation.item) ? counts.written : counts.unchanged);
        }
    });
    return stored ? std::optional<MemoryWriteCounts>(counts) : std::nullopt;
}

bool MemoryStore::writeStatement(MemoryItem item)
{
    if (item.memory_key.empty() || item.canonical_text.empty())
        return false;
    const std::optional<FactId> fact =
        isCompleteFact(item) ? FactId{item.subject_key, item.predicate} : factNamed(item);
    if (forgottenLater(item, fact))
        return false;
    if (!fact)
    {
        if (newerMemoryExists(item))
            return false;
        writeMemory(item);
        return true;
    }

    const std::string givenKey = item.memory_key;
    adoptIdentity(item, *fact);
    if (const std::optional<int64_t> currentSaidAt = newerFactSaidAt(item))
    {
        insertEarlierVersion(item, *currentSaidAt);
        return false;
    }
    // memory_key 相同不等于说的是同一项事实：这个 key 下更晚的那条可能是别的事，不盖它
    if (!newerMemoryExists(item))
        writeMemory(item);
    retireCopies(item.user_id, *fact, givenKey, item.memory_key, saidAt(item));
    upsertStructuredFact(item);
    return true;
}

bool MemoryStore::forgetNamed(const MemoryItem &named)
{
    const int64_t said = saidAt(named);
    if (const std::optional<FactId> fact = factNamed(named))
    {
        const std::size_t copies = retireCopies(named.user_id, *fact, named.memory_key, {}, said);
        const std::size_t versions = retractFact(named.user_id, *fact, said, said);
        leaveTombstone(named, fact, {});
        return copies + versions > 0;
    }

    std::string forgottenType;
    if (!named.memory_key.empty())
    {
        forgottenType = forgetMemory(named);
        leaveTombstone(named, std::nullopt, forgottenType);
    }
    // 认不出是哪一项：它给的主体与谓词也留一块，之后补来的更早说法可能用这个名字
    if (!named.subject_key.empty() && !named.predicate.empty())
        leaveTombstone(named, FactId{named.subject_key, named.predicate}, {});
    return !forgottenType.empty();
}

std::optional<MemoryStore::FactId> MemoryStore::factNamed(const MemoryItem &item)
{
    // 名字越明确越靠前：主体与谓词都给了；memory_key 写成了标签（列给模型的“主体 · 谓词”，或它改写成的
    // “主体.谓词”）；还在用的 memory_key；以前用过的 memory_key
    SqliteStatement known(
        db, "SELECT subject_key, predicate, MIN(CASE WHEN subject_key=?2 AND predicate=?3 THEN 0"
            " WHEN ?4 IN (subject_key||' · '||predicate, subject_key||'.'||predicate) THEN 1"
            " WHEN ?4='' THEN NULL" // 没给 memory_key：墓碑的也是空的，不能算对上
            " WHEN memory_key=?4 AND in_use=1 THEN 2 WHEN memory_key=?4 THEN 3 END) AS vagueness FROM ("
            "SELECT subject_key, predicate, memory_key, 1 AS in_use FROM memory_current_facts"
            " WHERE user_id=?1 AND active=1 UNION ALL "
            "SELECT subject_key, predicate, memory_key, 0 FROM memory_fact_history"
            " WHERE user_id=?1 AND status<>'removed' AND subject_key<>'') "
            "GROUP BY subject_key, predicate HAVING vagueness IS NOT NULL ORDER BY vagueness;");
    known.bind(item.user_id, item.subject_key, item.predicate, item.memory_key);
    std::vector<FactId> closest;
    int64_t vagueness = 0;
    while (known.next())
    {
        if (isPersonCardPredicate(known.text(1)))
            continue; // 人物卡只由当场写的路径动
        if (!closest.empty() && known.integer(2) > vagueness)
            break;
        vagueness = known.integer(2);
        closest.push_back({known.text(0), known.text(1)});
    }
    if (closest.empty())
        return std::nullopt;
    if (closest.size() == 1)
        return closest.front();

    // 几项事实共用这个 memory_key：memories 里那一行现在写的是哪一项，说的就是哪一项
    SqliteStatement shown(db, "SELECT c.subject_key, c.predicate FROM memories m JOIN memory_current_facts c "
                              "ON c.user_id=m.user_id AND c.memory_key=m.memory_key AND c.canonical_text=m.canonical_text "
                              "WHERE m.user_id=? AND m.memory_key=? AND m.active=1 AND c.active=1;");
    shown.bind(item.user_id, item.memory_key);
    if (!shown.next())
        return std::nullopt;
    return FactId{shown.text(0), shown.text(1)};
}

void MemoryStore::adoptIdentity(MemoryItem &item, const FactId &fact)
{
    SqliteStatement current(db, "SELECT memory_key, canonical_text, value_text FROM memory_current_facts "
                                "WHERE user_id=? AND subject_key=? AND predicate=?;");
    const bool known = current.bind(item.user_id, fact.subject, fact.predicate).next();
    if (known)
        item.memory_key = current.text(0);
    if (isCompleteFact(item))
        return;
    // 说的是一项已有的事实，却只给了一句话：这句话就是它的新值，不然旧值还会当成现在的
    item.subject_key = fact.subject;
    item.predicate = fact.predicate;
    item.value_text = known && current.text(1) == item.canonical_text ? current.text(2) : item.canonical_text;
}

// ---------- 先后 ----------

bool MemoryStore::newerMemoryExists(const MemoryItem &item)
{
    const int64_t said = saidAt(item);
    if (said == 0)
        return false; // 分不清先后，按刚说的算
    SqliteStatement newer(
        db, "SELECT 1 FROM memories WHERE user_id=? AND memory_key=? AND active=1 AND " + saidAtColumn() + ">?;");
    return newer.bind(item.user_id, item.memory_key, said).next();
}

std::optional<int64_t> MemoryStore::newerFactSaidAt(const MemoryItem &item)
{
    const int64_t said = saidAt(item);
    if (said == 0)
        return std::nullopt;
    SqliteStatement newer(db, "SELECT " + saidAtColumn() + " FROM memory_current_facts "
                              "WHERE user_id=? AND subject_key=? AND predicate=? AND active=1 AND " +
                              saidAtColumn() + ">?;");
    if (!newer.bind(item.user_id, item.subject_key, item.predicate, said).next())
        return std::nullopt;
    return newer.integer(0);
}

bool MemoryStore::forgottenLater(const MemoryItem &item, const std::optional<FactId> &fact)
{
    const int64_t said = saidAt(item);
    if (said == 0)
        return false;
    const FactId id = fact.value_or(FactId{});
    // 忘的时候认出了是哪一项，按那一项认；没认出来，墓碑上只有当时给的名字，就看这一条叫不叫那个名字
    SqliteStatement forgotten(
        db, "SELECT 1 FROM memory_fact_history WHERE user_id=?1 AND " + kTombstone + " AND " + saidAtColumn() +
                ">?2 AND ((subject_key<>'' AND subject_key=?3 AND predicate=?4) OR "
                "(subject_key='' AND memory_key IN (?5, ?3||' · '||?4, ?3||'.'||?4)));");
    return forgotten.bind(item.user_id, said, id.subject, id.predicate, item.memory_key).next();
}

void MemoryStore::leaveTombstone(const MemoryItem &named, const std::optional<FactId> &fact,
                                 const std::string &forgottenType)
{
    const FactId id = fact.value_or(FactId{});
    SqliteStatement tombstone(db, "INSERT INTO memory_fact_history (" + kVersionColumns +
                                      ") VALUES (?,?,?,?,'',?,'','',0,0,?,?,?,NULL,'retracted',?,?,?);");
    tombstone.bind(named.user_id, fact ? std::string() : named.memory_key, id.subject, id.predicate, forgottenType,
                   named.source_start_id, named.source_end_id, saidAt(named), clock(), named.origin,
                   named.has_source_rows);
    tombstone.run();
}

// ---------- memories ----------

void MemoryStore::writeMemory(const MemoryItem &item)
{
    const int64_t now = clock();
    SqliteStatement statement(
        db, "INSERT INTO memories (user_id, memory_key, memory_type, canonical_text, search_text,"
            " importance, confidence, source_start_id, source_end_id, active, created_at, updated_at,"
            " origin, has_source_rows)"
            " VALUES (?,?,?,?,?,?,?,?,?,1,?,?,?,?)"
            " ON CONFLICT(user_id, memory_key) DO UPDATE SET"
            " memory_type=excluded.memory_type, canonical_text=excluded.canonical_text,"
            " search_text=excluded.search_text, importance=excluded.importance,"
            " confidence=excluded.confidence, source_start_id=excluded.source_start_id,"
            " source_end_id=excluded.source_end_id, active=1, updated_at=excluded.updated_at,"
            " origin=excluded.origin, has_source_rows=excluded.has_source_rows;");
    statement.bind(item.user_id, item.memory_key, item.memory_type, item.canonical_text, item.search_text,
                   item.importance, item.confidence, item.source_start_id, item.source_end_id, now, now, item.origin,
                   item.has_source_rows);
    statement.run();
}

std::string MemoryStore::forgetMemory(const MemoryItem &named)
{
    const std::string which = " WHERE user_id=?1 AND memory_key=?2 AND active=1 AND (?3=0 OR " + saidAtColumn() + "<=?3)";
    SqliteStatement found(db, "SELECT memory_type FROM memories" + which + ";");
    if (!found.bind(named.user_id, named.memory_key, saidAt(named)).next())
        return {};
    const std::string type = found.text(0);
    SqliteStatement forgotten(db, "UPDATE memories SET active=0, updated_at=?4" + which + ";");
    forgotten.bind(named.user_id, named.memory_key, saidAt(named), clock()).run();
    return type.empty() ? "event" : type;
}

std::size_t MemoryStore::retireCopies(uint64_t user_id, const FactId &fact, const std::string &givenKey,
                                      const std::string &keptKey, int64_t said)
{
    SqliteStatement retire(
        db, "UPDATE memories SET active=0, updated_at=?1 WHERE user_id=?2 AND active=1 AND memory_key<>?6 "
            "AND (?7=0 OR " + saidAtColumn() + "<=?7) AND memory_key IN ("
            "SELECT memory_key FROM memory_current_facts WHERE user_id=?2 AND subject_key=?3 AND predicate=?4 UNION "
            "SELECT memory_key FROM memory_fact_history WHERE user_id=?2 AND subject_key=?3 AND predicate=?4 UNION "
            "SELECT ?5) "
            // 别的事实碰巧用同一个 memory_key，这一行现在写的是那一项：不动
            "AND NOT EXISTS (SELECT 1 FROM memory_current_facts other WHERE other.user_id=memories.user_id "
            "AND other.memory_key=memories.memory_key AND other.canonical_text=memories.canonical_text "
            "AND other.active=1 AND NOT (other.subject_key=?3 AND other.predicate=?4));");
    return retire.bind(clock(), user_id, fact.subject, fact.predicate, givenKey, keptKey, said).run();
}

// ---------- 事实：当前值与历史 ----------

void MemoryStore::upsertStructuredFact(const MemoryItem &item)
{
    upsertEntity(item);

    std::optional<std::string> currentValue; // 空 = 没有还在用的值
    {
        SqliteStatement current(db, "SELECT value_text FROM memory_current_facts "
                                    "WHERE user_id=? AND subject_key=? AND predicate=? AND active=1;");
        if (current.bind(item.user_id, item.subject_key, item.predicate).next())
            currentValue = current.text(0);
    }
    const bool changed = currentValue != item.value_text;
    if (currentValue && changed)
        SqliteStatement(db, "UPDATE memory_fact_history SET valid_to_source_id=?, status='superseded' "
                            "WHERE user_id=? AND subject_key=? AND predicate=? AND status='active';")
            .bind(saidAt(item), item.user_id, item.subject_key, item.predicate)
            .run();

    SqliteStatement fact(
        db, "INSERT INTO memory_current_facts "
            "(user_id, memory_key, subject_key, predicate, value_text, memory_type, canonical_text,"
            " search_text, importance, confidence, source_start_id, source_end_id, updated_at, active,"
            " origin, has_source_rows)"
            " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,1,?,?)"
            " ON CONFLICT(user_id, subject_key, predicate) DO UPDATE SET"
            " memory_key=excluded.memory_key, value_text=excluded.value_text,"
            " memory_type=excluded.memory_type, canonical_text=excluded.canonical_text,"
            " search_text=excluded.search_text, importance=excluded.importance,"
            " confidence=excluded.confidence, source_start_id=excluded.source_start_id,"
            " source_end_id=excluded.source_end_id, updated_at=excluded.updated_at, active=1,"
            " origin=excluded.origin, has_source_rows=excluded.has_source_rows;");
    fact.bind(item.user_id, item.memory_key, item.subject_key, item.predicate, item.value_text, item.memory_type,
              item.canonical_text, item.search_text, item.importance, item.confidence, item.source_start_id,
              item.source_end_id, clock(), item.origin, item.has_source_rows);
    fact.run();
    if (changed)
        insertFactVersion(item, std::nullopt);
}

void MemoryStore::upsertEntity(const MemoryItem &item)
{
    std::string subjectType = item.subject_type;
    if (subjectType.empty())
    {
        const std::size_t separator = item.subject_key.find(':');
        subjectType = separator == std::string::npos ? "entity" : item.subject_key.substr(0, separator);
    }
    const std::string subjectName = item.subject_name.empty() ? item.subject_key : item.subject_name;
    // 别名只增不减（S3c，ADR-038）：后来提到的叫法并进已有的别名，不覆盖；太多时留最近的
    std::vector<std::string> mergedAliases;
    {
        SqliteStatement known(db, "SELECT aliases FROM memory_entities WHERE user_id=? AND entity_key=?;");
        if (known.bind(item.user_id, item.subject_key).next())
            mergedAliases = splitAliases(known.text(0));
    }
    for (const std::string &alias : item.subject_aliases)
    {
        if (alias.empty())
            continue;
        const auto existing = std::find(mergedAliases.begin(), mergedAliases.end(), alias);
        if (existing != mergedAliases.end())
            mergedAliases.erase(existing); // 再提到一次 = 最近用过，挪到后面
        mergedAliases.push_back(alias);
    }
    if (mergedAliases.size() > MemoryWriteQualityRules::kMaxAliases)
        mergedAliases.erase(mergedAliases.begin(),
                            mergedAliases.begin() + static_cast<std::ptrdiff_t>(mergedAliases.size() -
                                                                                MemoryWriteQualityRules::kMaxAliases));

    const int64_t now = clock();
    SqliteStatement entity(
        db, "INSERT INTO memory_entities "
            "(user_id, entity_key, entity_type, canonical_name, aliases, created_at, updated_at, origin) "
            "VALUES (?,?,?,?,?,?,?,?) ON CONFLICT(user_id, entity_key) DO UPDATE SET "
            "entity_type=excluded.entity_type, "
            "canonical_name=CASE WHEN excluded.canonical_name=excluded.entity_key "
            "THEN memory_entities.canonical_name ELSE excluded.canonical_name END, "
            "aliases=CASE WHEN excluded.aliases='' THEN memory_entities.aliases ELSE excluded.aliases END, "
            "updated_at=excluded.updated_at, "
            // 名字与别名是一次次并起来的，分不清哪个从哪来：来过不止一个会话就当不知道来源
            "origin=CASE WHEN memory_entities.origin=excluded.origin THEN excluded.origin ELSE '' END;");
    entity.bind(item.user_id, item.subject_key, subjectType, subjectName, joinAliases(mergedAliases), now, now,
                item.origin);
    entity.run();
}

void MemoryStore::insertEarlierVersion(const MemoryItem &item, int64_t currentSaidAt)
{
    struct Version
    {
        int64_t id = 0;
        int64_t validFrom = 0;
        std::string value;
    };
    // 历史里紧挨着它的一版；side 说明哪一边、怎么排
    const auto nearest = [this, &item](const std::string &side) -> std::optional<Version>
    {
        SqliteStatement version(
            db, "SELECT id, valid_from_source_id, value_text FROM memory_fact_history "
                "WHERE user_id=? AND subject_key=? AND predicate=? AND status NOT IN ('removed','retracted') "
                "AND valid_from_source_id" + side + " LIMIT 1;");
        if (!version.bind(item.user_id, item.subject_key, item.predicate, saidAt(item)).next())
            return std::nullopt;
        return Version{version.integer(0), version.integer(1), version.text(2)};
    };
    const std::optional<Version> before = nearest("<=? ORDER BY valid_from_source_id DESC, id DESC");
    const std::optional<Version> after = nearest(">? ORDER BY valid_from_source_id, id");
    // 和相邻的一版说的一样：只是又说了一次，不另算一版
    if ((before && before->value == item.value_text) || (after && after->value == item.value_text))
        return;

    if (before)
        SqliteStatement(db, "UPDATE memory_fact_history SET valid_to_source_id=?, status='superseded' WHERE id=?;")
            .bind(saidAt(item), before->id)
            .run();
    insertFactVersion(item, after ? after->validFrom : currentSaidAt);
    if (after)
        return;

    // 现在的值在它之前就说过、在它之后又确认过：确认不另算一版，所以历史里只有前一次。
    // 中间插进了别的值，后一次就要另算一版，否则历史的最后一版不是现在的值
    SqliteStatement currentAgain(
        db, "INSERT INTO memory_fact_history (" + kVersionColumns +
                ") SELECT user_id, memory_key, subject_key, predicate, value_text, memory_type, canonical_text,"
                " search_text, importance, confidence, source_start_id, source_end_id, " + saidAtColumn() +
                ", NULL, 'active', ?, origin, has_source_rows FROM memory_current_facts "
                "WHERE user_id=? AND subject_key=? AND predicate=?;");
    currentAgain.bind(clock(), item.user_id, item.subject_key, item.predicate).run();
}

void MemoryStore::insertFactVersion(const MemoryItem &item, std::optional<int64_t> validTo)
{
    SqliteStatement version(db, "INSERT INTO memory_fact_history (" + kVersionColumns +
                                    ") VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?);");
    version.bind(item.user_id, item.memory_key, item.subject_key, item.predicate, item.value_text, item.memory_type,
                 item.canonical_text, item.search_text, item.importance, item.confidence, item.source_start_id,
                 item.source_end_id, saidAt(item), validTo, validTo ? "superseded" : "active", clock(), item.origin,
                 item.has_source_rows);
    version.run();
}

std::size_t MemoryStore::retractFact(uint64_t user_id, const FactId &fact, int64_t said, int64_t closedAt)
{
    SqliteStatement current(db, "UPDATE memory_current_facts SET active=0, updated_at=?1 "
                                "WHERE user_id=?2 AND subject_key=?3 AND predicate=?4 AND active=1 "
                                "AND (?5=0 OR " + saidAtColumn() + "<=?5);");
    const std::size_t stopped = current.bind(clock(), user_id, fact.subject, fact.predicate, said).run();
    // 现在的值说得更晚、留下了的话，它在历史里的那一版也留下
    SqliteStatement history(
        db, "UPDATE memory_fact_history SET status='retracted', "
            "valid_to_source_id=CASE WHEN ?1>0 THEN ?1 ELSE source_end_id END "
            "WHERE user_id=?2 AND subject_key=?3 AND predicate=?4 AND (?5=0 OR valid_from_source_id<=?5) "
            "AND (status='superseded' OR (status='active' AND NOT EXISTS (SELECT 1 FROM memory_current_facts c "
            "WHERE c.user_id=?2 AND c.subject_key=?3 AND c.predicate=?4 AND c.active=1)));");
    return stopped + history.bind(closedAt, user_id, fact.subject, fact.predicate, said).run();
}

// ---------- 撤回对话 ----------

void MemoryStore::deactivateBySourceFrom(uint64_t user_id, int64_t firstSourceId)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr || firstSourceId <= 0)
        return;
    const auto withdraw = [&]
    {
        withdrawMemoriesFrom(user_id, firstSourceId);
        const std::vector<FactId> reopened = liftTombstonesFrom(user_id, firstSourceId);
        withdrawVersionsBehindKeptFacts(user_id, firstSourceId);
        restoreStructuredFactsBefore(user_id, firstSourceId, reopened);
    };
    // 一起撤：人物卡的标注与它说的那一条是两条事实，停在中间会让标过“不能”的变成没标（ADR-052）
    if (writeTogether(db, "撤回长期记忆", withdraw))
        return;
    try
    {
        withdraw(); // 开不了事务也照样撤，能撤几步是几步，不把该撤的留下
    }
    catch (const SqliteError &error)
    {
        LOG_ERROR("撤回长期记忆没有做完：" + log_text::reasonOf(error));
    }
}

void MemoryStore::withdrawMemoriesFrom(uint64_t user_id, int64_t firstSourceId)
{
    SqliteStatement(db, "UPDATE memories SET active=0, updated_at=? "
                        "WHERE user_id=? AND source_end_id>=? AND has_source_rows=1;")
        .bind(clock(), user_id, firstSourceId)
        .run();
}

std::vector<MemoryStore::FactId> MemoryStore::liftTombstonesFrom(uint64_t user_id, int64_t firstSourceId)
{
    struct Tombstone
    {
        FactId fact;
        std::string memoryKey;
        std::string forgottenType;
        int64_t said = 0;
    };
    const std::string withdrawn = " WHERE user_id=? AND " + kTombstone + " AND source_end_id>=? AND has_source_rows=1;";
    std::vector<Tombstone> tombstones;
    {
        SqliteStatement found(db, "SELECT subject_key, predicate, memory_key, memory_type, " + saidAtColumn() +
                                      " FROM memory_fact_history" + withdrawn);
        found.bind(user_id, firstSourceId);
        while (found.next())
            tombstones.push_back({{found.text(0), found.text(1)}, found.text(2), found.text(3), found.integer(4)});
    }
    SqliteStatement(db, "UPDATE memory_fact_history SET status='removed'" + withdrawn).bind(user_id, firstSourceId).run();

    std::vector<FactId> reopened;
    for (const Tombstone &tombstone : tombstones)
    {
        if (tombstone.fact.subject.empty())
        {
            if (!tombstone.forgottenType.empty())
                reopenMemory(user_id, tombstone.memoryKey, firstSourceId);
            continue;
        }
        reopenVersions(user_id, tombstone.fact, tombstone.said);
        reopened.push_back(tombstone.fact);
    }
    return reopened;
}

void MemoryStore::reopenMemory(uint64_t user_id, const std::string &memoryKey, int64_t firstSourceId)
{
    SqliteStatement(db, "UPDATE memories SET active=1, updated_at=?1 WHERE user_id=?2 AND memory_key=?3 AND active=0 "
                        "AND (source_end_id<?4 OR has_source_rows=0) AND NOT EXISTS ("
                        "SELECT 1 FROM memory_fact_history WHERE user_id=?2 AND memory_key=?3 AND subject_key='' AND " +
                            kTombstone + " AND " + saidAtColumn() + ">=" + saidAtColumn("memories") + ");")
        .bind(clock(), user_id, memoryKey, firstSourceId)
        .run();
}

void MemoryStore::reopenVersions(uint64_t user_id, const FactId &fact, int64_t forgottenAt)
{
    // 那句话撤销的版本都停在它那里（retractFact 的 closedAt）；还有别的、更晚的墓碑压着的不动
    const std::string sameFact = "user_id=?1 AND subject_key=?2 AND predicate=?3";
    SqliteStatement(
        db, "UPDATE memory_fact_history SET status='superseded', valid_to_source_id=COALESCE(("
            "SELECT MIN(later.valid_from_source_id) FROM memory_fact_history later WHERE later." + sameFact +
            " AND later.value_text<>'' AND later.status<>'removed'"
            " AND later.valid_from_source_id>memory_fact_history.valid_from_source_id), ?4) "
            "WHERE " + sameFact + " AND status='retracted' AND value_text<>'' AND valid_to_source_id=?4 "
            "AND NOT EXISTS (SELECT 1 FROM (SELECT " + saidAtColumn() + " AS said FROM memory_fact_history WHERE " +
            sameFact + " AND " + kTombstone + ") standing WHERE standing.said>=memory_fact_history.valid_from_source_id);")
        .bind(user_id, fact.subject, fact.predicate, forgottenAt)
        .run();
}

void MemoryStore::withdrawVersionsBehindKeptFacts(uint64_t user_id, int64_t firstSourceId)
{
    // 只看当前值留下来的那些项；当前值本身要撤的，由 restoreStructuredFactsBefore 处理
    const std::string withdrawnVersion =
        " WHERE user_id=?1 AND source_end_id>=?2 AND has_source_rows=1 AND EXISTS ("
        "SELECT 1 FROM memory_current_facts c WHERE c.user_id=memory_fact_history.user_id "
        "AND c.subject_key=memory_fact_history.subject_key "
        "AND c.predicate=memory_fact_history.predicate AND c.active=1 "
        "AND (c.has_source_rows=0 OR c.source_end_id<?2))";
    const std::string statements[] = {
        // 已被取代的旧值：撤掉
        "UPDATE memory_fact_history SET status='removed', valid_to_source_id=?2" + withdrawnVersion +
            " AND status='superseded';",
        // 与当前值相同的那一版（被撤回的对话先说过，后来在别处又确认了一次）：值还作数，来源换成留下的那份
        "UPDATE memory_fact_history SET (canonical_text, search_text, source_start_id, source_end_id,"
        " valid_from_source_id, origin, has_source_rows) = ("
        "SELECT c.canonical_text, c.search_text, c.source_start_id, c.source_end_id, " +
            saidAtColumn("c") + ", c.origin, c.has_source_rows FROM memory_current_facts c "
        "WHERE c.user_id=memory_fact_history.user_id AND c.subject_key=memory_fact_history.subject_key "
        "AND c.predicate=memory_fact_history.predicate)" + withdrawnVersion + " AND status='active';"};
    for (const std::string &sql : statements)
        SqliteStatement(db, sql).bind(user_id, firstSourceId).run();
}

void MemoryStore::restoreStructuredFactsBefore(uint64_t user_id, int64_t firstSourceId,
                                               const std::vector<FactId> &reopened)
{
    const std::string sameFact = " WHERE user_id=? AND subject_key=? AND predicate=?";
    std::vector<FactId> affected;
    {
        SqliteStatement withdrawn(db, "SELECT subject_key, predicate FROM memory_current_facts "
                                      "WHERE user_id=? AND active=1 AND source_end_id>=? AND has_source_rows=1;");
        withdrawn.bind(user_id, firstSourceId);
        while (withdrawn.next())
            affected.push_back({withdrawn.text(0), withdrawn.text(1)});
    }
    // 忘掉也撤回了的，现在没有值，同样退回最近的一版
    for (const FactId &fact : reopened)
        if (!SqliteStatement(db, "SELECT 1 FROM memory_current_facts" + sameFact + " AND active=1;")
                 .bind(user_id, fact.subject, fact.predicate)
                 .next())
            affected.push_back(fact);

    for (const FactId &fact : affected)
    {
        SqliteStatement(db, "UPDATE memory_fact_history SET status='removed', valid_to_source_id=?" + sameFact +
                                " AND source_end_id>=? AND has_source_rows=1;")
            .bind(firstSourceId, user_id, fact.subject, fact.predicate, firstSourceId)
            .run();

        std::optional<int64_t> previous;
        {
            SqliteStatement latest(db, "SELECT id FROM memory_fact_history" + sameFact +
                                           " AND (source_end_id<? OR has_source_rows=0) "
                                           "AND status NOT IN ('removed','retracted') "
                                           // 借来的行号会相同，相同时后写的算新
                                           "ORDER BY valid_from_source_id DESC, id DESC LIMIT 1;");
            if (latest.bind(user_id, fact.subject, fact.predicate, firstSourceId).next())
                previous = latest.integer(0);
        }
        if (!previous)
        {
            SqliteStatement(db, "UPDATE memory_current_facts SET active=0, updated_at=?" + sameFact + ";")
                .bind(clock(), user_id, fact.subject, fact.predicate)
                .run();
            continue;
        }
        const std::string restored = "memory_key, value_text, memory_type, canonical_text, search_text, importance,"
                                     " confidence, source_start_id, source_end_id, origin, has_source_rows";
        SqliteStatement(db, "UPDATE memory_current_facts SET active=1, updated_at=?, (" + restored + ") = (SELECT " +
                                restored + " FROM memory_fact_history WHERE id=?)" + sameFact + ";")
            .bind(clock(), *previous, user_id, fact.subject, fact.predicate)
            .run();
        SqliteStatement(db, "UPDATE memory_fact_history SET status='active', valid_to_source_id=NULL WHERE id=?;")
            .bind(*previous)
            .run();
    }
}

// ---------- 当场直接写、清除 ----------

bool MemoryStore::setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr || write.subjectKey.empty() || write.predicate.empty() || write.memoryKey.empty())
        return false;
    if (write.value.empty())
        return writeTogether(db, "清掉一项事实",
                             [&] { retractFact(owner, {write.subjectKey, write.predicate}, 0, write.sourceId); });
    MemoryItem item;
    item.user_id = owner;
    item.memory_key = write.memoryKey;
    item.memory_type = "profile";
    item.canonical_text = write.canonicalText;
    item.search_text = item.canonical_text;
    item.subject_key = write.subjectKey;
    item.subject_type = write.subjectType;
    item.subject_name = write.subjectName;
    item.predicate = write.predicate;
    item.value_text = write.value;
    item.importance = 1.0;
    item.confidence = 1.0;
    item.source_start_id = write.sourceId;
    item.source_end_id = write.sourceId;
    item.origin = write.origin;
    item.has_source_rows = write.hasSourceRows;
    // 当场写的就是现在的值，不和已有的比先后
    return writeTogether(db, "写一项事实", [&] { upsertStructuredFact(item); });
}

std::optional<std::size_t> MemoryStore::clearSubject(uint64_t owner, const std::string &subjectKey)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return std::nullopt;
    std::size_t removed = 0;
    const bool cleared = writeTogether(db, "清除一个主体的事实", [&]
    {
        const std::string subject = " WHERE user_id=? AND subject_key=?;";
        removed = SqliteStatement(db, "DELETE FROM memory_current_facts" + subject).bind(owner, subjectKey).run();
        SqliteStatement(db, "DELETE FROM memory_fact_history" + subject).bind(owner, subjectKey).run();
        SqliteStatement(db, "DELETE FROM memory_entities WHERE user_id=? AND entity_key=?;").bind(owner, subjectKey).run();
    });
    return cleared ? std::optional<std::size_t>(removed) : std::nullopt;
}

bool MemoryStore::clearUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(dbMutex);
    if (db == nullptr)
        return false;
    return writeTogether(db, "清除一个人的长期记忆", [&]
    {
        for (const std::string table : {"memories", "memory_current_facts", "memory_fact_history", "memory_entities"})
            SqliteStatement(db, "DELETE FROM " + table + " WHERE user_id=?;").bind(user_id).run();
    });
}
