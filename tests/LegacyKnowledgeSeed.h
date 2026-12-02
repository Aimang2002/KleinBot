#ifndef TESTS_LEGACY_KNOWLEDGE_SEED_H
#define TESTS_LEGACY_KNOWLEDGE_SEED_H

// 旧条目：ADR-035 之前写下的认识——挂在某个群或某个人上（kind=group / person，或只在某个群的 habit），
// 正文也不是“当…时，我…”。ADR-035 起账本不再收这样的新条目，但线上还有，账本的其余机制（按 kind/scope/key
// 找旧条目、按人按群清除、取用、翻看、回想时列出）照旧要处理它们。测试用这个按旧代码写库的样子直接种进去：
// 当前表一行 + 历史表一行 add（作者 = origin）。账本须已 open（表已建）；账本不缓存，种完立即可见。

#include <sqlite3.h>

#include <cstdint>
#include <string>

inline std::int64_t seedLegacyKnowledge(const std::string &dbPath, const std::string &kind,
                                        std::uint64_t scopeGroup, std::uint64_t scopeUser,
                                        const std::string &key, const std::string &text, std::int64_t at,
                                        double strength = 0.6, const std::string &origin = "reflection")
{
    sqlite3 *db = nullptr;
    if (sqlite3_open(dbPath.c_str(), &db) != SQLITE_OK)
    {
        sqlite3_close(db);
        return 0;
    }
    sqlite3_busy_timeout(db, 2000);
    std::int64_t id = 0;
    sqlite3_stmt *entry = nullptr;
    if (sqlite3_prepare_v2(db,
                           "INSERT INTO affect_knowledge (kind, scope_group, scope_user, key, text, search_text,"
                           " strength, status, version, created_at, updated_at, last_confirmed_at)"
                           " VALUES (?1, ?2, ?3, ?4, ?5, ?5, ?6, 'active', 1, ?7, ?7, ?7);",
                           -1, &entry, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_text(entry, 1, kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(entry, 2, static_cast<sqlite3_int64>(scopeGroup));
        sqlite3_bind_int64(entry, 3, static_cast<sqlite3_int64>(scopeUser));
        sqlite3_bind_text(entry, 4, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(entry, 5, text.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(entry, 6, strength);
        sqlite3_bind_int64(entry, 7, at);
        if (sqlite3_step(entry) == SQLITE_DONE)
            id = sqlite3_last_insert_rowid(db);
    }
    sqlite3_finalize(entry);
    sqlite3_stmt *history = nullptr;
    if (id != 0 &&
        sqlite3_prepare_v2(db,
                           "INSERT INTO affect_knowledge_history (knowledge_id, version, text, search_text, strength,"
                           " status, change, origin, evidence_json, run_id, created_at)"
                           " VALUES (?1, 1, ?2, ?2, ?3, 'active', 'add', ?4, '{}', 'seed_legacy', ?5);",
                           -1, &history, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_int64(history, 1, id);
        sqlite3_bind_text(history, 2, text.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_double(history, 3, strength);
        sqlite3_bind_text(history, 4, origin.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(history, 5, at);
        sqlite3_step(history);
    }
    sqlite3_finalize(history);
    sqlite3_close(db);
    return id;
}

#endif // TESTS_LEGACY_KNOWLEDGE_SEED_H
