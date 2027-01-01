#include <gtest/gtest.h>

#include "Memory/MemoryOptions.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "ModelApiCaller/Dock.hpp"
#include "ModelRegistry/ModelRegistry.h"
#include "Persistence/ConversationStore.h"
#include "Port/RecallTrace.h"
#include "utils/Live.h"
#include "QuickMemoryService.h"
#include "TestTempPath.h"

#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

/*
 * 召回测试题（S3d，ADR-039）：tests/data/recall_cases.json 里一道题一条测试，改召回或写入规则时跑一遍。
 * 数据都是假的，不调模型。题目的写法见那个文件开头的 "format"；加题只改数据文件。
 *
 * 一道题：先按给定的记忆与原始对话建库（可选回滚一段），再按 ask 召回一次——queries / facts 走
 * recall_conversation 那条路（MemoryService::recall），message 走自动召回（recallForMessage）。
 * 判定看召回报出的编号（RecallTrace）：expect 里的每个 label 都要召回到（事实或记忆任一编号即可），
 * reject 里的一个都不能出现；expect_text / reject_text 再核对召回文本里的值（同一个属性的新旧值编号相同）。
 */

namespace
{
struct RecallCase
{
    std::string id;
    nlohmann::json body;
};

void PrintTo(const RecallCase &recallCase, std::ostream *out) { *out << recallCase.id; }

// 几道题共用的底子（backgrounds 里的一份）：铺在这道题自己的记忆与对话前面
void addBackground(nlohmann::json &body, const nlohmann::json &backgrounds)
{
    const nlohmann::json shared = backgrounds.value(body.value("background", std::string()), nlohmann::json::object());
    for (const char *key : {"memories", "conversations"})
    {
        nlohmann::json items = shared.value(key, nlohmann::json::array());
        for (const nlohmann::json &own : body.value(key, nlohmann::json::array()))
            items.push_back(own);
        body[key] = std::move(items);
    }
}

std::vector<RecallCase> loadCases()
{
    const std::filesystem::path file =
        std::filesystem::path(__FILE__).parent_path() / "data" / "recall_cases.json";
    std::ifstream in(file);
    std::vector<RecallCase> cases;
    if (!in)
    {
        cases.push_back({"missing_case_file", nlohmann::json::object()});
        return cases;
    }
    const nlohmann::json all = nlohmann::json::parse(in, nullptr, false);
    if (!all.is_object() || !all.contains("cases") || !all["cases"].is_array())
    {
        cases.push_back({"broken_case_file", nlohmann::json::object()});
        return cases;
    }
    const nlohmann::json backgrounds = all.value("backgrounds", nlohmann::json::object());
    for (nlohmann::json body : all["cases"])
    {
        addBackground(body, backgrounds);
        cases.push_back({body.value("id", std::string("unnamed")), body});
    }
    return cases;
}

class TempDir
{
public:
    explicit TempDir(const std::string &name)
        : dir(testTempPath("recall-bench-" + name))
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    ~TempDir()
    {
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
    std::string path(const std::string &name) const { return (dir / name).string(); }

private:
    std::filesystem::path dir;
};

// 一个 label 在库里的编号：开放记忆的 id、结构化事实的 factRef、原始对话的 id（有哪个算哪个）
struct Seeded
{
    std::uint64_t owner = 0;
    std::int64_t source = 0;
    std::int64_t memoryId = 0;
    std::string fact;
    std::int64_t conversationId = 0;
};

std::int64_t memoryIdOf(const std::string &databasePath, std::uint64_t owner, const std::string &key)
{
    sqlite3 *db = nullptr;
    std::int64_t id = 0;
    if (sqlite3_open(databasePath.c_str(), &db) == SQLITE_OK)
    {
        sqlite3_stmt *statement = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id FROM memories WHERE user_id=?1 AND memory_key=?2;", -1,
                               &statement, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(statement, 1, static_cast<sqlite3_int64>(owner));
            sqlite3_bind_text(statement, 2, key.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(statement) == SQLITE_ROW)
                id = sqlite3_column_int64(statement, 0);
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(db);
    return id;
}

bool found(const RecallTrace &trace, const Seeded &item)
{
    const auto has = [](const auto &values, const auto &value)
    { return std::find(values.begin(), values.end(), value) != values.end(); };
    return (item.memoryId != 0 && has(trace.memories, item.memoryId)) ||
           (!item.fact.empty() && has(trace.facts, item.fact)) ||
           (item.conversationId != 0 && has(trace.conversations, item.conversationId));
}

std::vector<std::string> strings(const nlohmann::json &body, const char *key)
{
    std::vector<std::string> values;
    if (body.contains(key) && body[key].is_array())
        for (const nlohmann::json &value : body[key])
            if (value.is_string())
                values.push_back(value.get<std::string>());
    return values;
}

class RecallBench : public ::testing::TestWithParam<RecallCase>
{
};
} // namespace

TEST_P(RecallBench, RecallsWhatItShould)
{
    const RecallCase &recallCase = GetParam();
    const nlohmann::json &body = recallCase.body;
    ASSERT_TRUE(body.contains("ask")) << "题目文件缺失或格式不对：tests/data/recall_cases.json";
    SCOPED_TRACE(body.value("about", std::string()));
    const std::uint64_t owner = body.value("owner", std::uint64_t{10});

    TempDir dir(recallCase.id);
    const std::string databasePath = dir.path("memory.db");
    const std::string modelPath = dir.path("models.json");
    std::ofstream(modelPath) << R"({"Models":[]})";

    // 建库：记忆的来源区间从 1000 起，避开原始对话的编号（不然会被当成彼此的证据）
    std::map<std::string, Seeded> seeded;
    std::vector<std::pair<std::uint64_t, std::string>> memoryKeys; // (主人, memory_key)，label 同序
    std::vector<std::string> memoryLabels;
    {
        MemoryStore store(databasePath);
        std::int64_t source = 1000;
        std::size_t index = 0;
        for (const nlohmann::json &memory : body.value("memories", nlohmann::json::array()))
        {
            MemoryItem item;
            item.user_id = memory.value("owner", owner);
            const std::string label = memory.value("label", "m" + std::to_string(index++));
            item.memory_key = memory.value("key", "case." + label);
            item.memory_type = memory.value("type", std::string("fact"));
            item.canonical_text = memory.value("text", std::string());
            item.search_text = memory.value("search", item.canonical_text);
            item.importance = 0.8;
            item.confidence = 0.9;
            item.source_start_id = source;
            item.source_end_id = source + 1;
            if (memory.contains("subject"))
            {
                item.subject_key = memory.value("subject", std::string());
                item.subject_type = item.subject_key.substr(0, item.subject_key.find(':'));
                item.subject_name = memory.value("name", item.subject_key);
                item.subject_aliases = strings(memory, "aliases");
                item.predicate = memory.value("predicate", std::string());
                item.value_text = memory.value("value", std::string());
            }
            store.upsert(item);
            Seeded &entry = seeded[label];
            entry.owner = item.user_id;
            entry.source = source;
            if (!item.subject_key.empty() && !item.predicate.empty())
                entry.fact = factRef(item.user_id, item.subject_key, item.predicate);
            memoryKeys.emplace_back(item.user_id, item.memory_key);
            memoryLabels.push_back(label);
            source += 2;
        }
    }
    for (std::size_t index = 0; index < memoryLabels.size(); ++index)
        seeded[memoryLabels[index]].memoryId =
            memoryIdOf(databasePath, memoryKeys[index].first, memoryKeys[index].second);

    ConversationStore conversations(databasePath);
    std::int64_t when = 1700000000;
    std::size_t index = 0;
    for (const nlohmann::json &line : body.value("conversations", nlohmann::json::array()))
    {
        const std::string label = line.value("label", "c" + std::to_string(index++));
        Seeded &entry = seeded[label];
        entry.owner = line.value("owner", owner);
        entry.conversationId = conversations.append(entry.owner, line.value("role", std::string("user")),
                                                    line.value("text", std::string()), when++);
    }

    std::atomic<bool> running{true};
    Live<DockOptions> network{DockOptions{}};
    Dock dock(network, &running);
    ModelRegistry models(modelPath);
    MemoryOptions options;
    options.enabled = true;
    options.model = "unused";
    options.idleMinutes = 60;
    Live<MemoryOptions> liveOptions(options);
    QuickMemoryService service(databasePath, conversations, dock, models, liveOptions);

    // 回滚（#撤回 一类）：这个 label 起的记忆都不该再被召回
    if (body.contains("rollback_from"))
    {
        const Seeded &from = seeded[body.value("rollback_from", std::string())];
        service.removeBySourceFrom(from.owner, from.source);
    }

    const nlohmann::json &ask = body["ask"];
    RecallTrace trace;
    std::string text;
    if (ask.contains("message"))
    {
        text = service.recallForMessage(owner, ask.value("message", std::string()), 0, &trace);
    }
    else
    {
        std::vector<StructuredFactQuery> factQueries;
        for (const nlohmann::json &fact : ask.value("facts", nlohmann::json::array()))
        {
            StructuredFactQuery query;
            query.subject = fact.value("subject", std::string());
            query.predicate = fact.value("predicate", std::string());
            query.temporal = fact.value("temporal", std::string("current"));
            factQueries.push_back(query);
        }
        text = service.recall(owner, strings(ask, "queries"), ask.value("limit", std::size_t{5}),
                              factQueries, 0, &trace);
    }

    for (const std::string &label : strings(body, "expect"))
    {
        ASSERT_TRUE(seeded.count(label)) << "expect 里的 label 没建过：" << label;
        EXPECT_TRUE(found(trace, seeded[label])) << "应召回 " << label << "\n召回结果：\n" << text;
    }
    for (const std::string &label : strings(body, "reject"))
    {
        ASSERT_TRUE(seeded.count(label)) << "reject 里的 label 没建过：" << label;
        EXPECT_FALSE(found(trace, seeded[label])) << "不应召回 " << label << "\n召回结果：\n" << text;
    }
    for (const std::string &expected : strings(body, "expect_text"))
        EXPECT_NE(text.find(expected), std::string::npos) << "召回文本里应有：" << expected << "\n" << text;
    for (const std::string &rejected : strings(body, "reject_text"))
        EXPECT_EQ(text.find(rejected), std::string::npos) << "召回文本里不应有：" << rejected << "\n" << text;
    service.shutdown();
}

INSTANTIATE_TEST_SUITE_P(Cases, RecallBench, ::testing::ValuesIn(loadCases()),
                         [](const ::testing::TestParamInfo<RecallCase> &info) { return info.param.id; });
