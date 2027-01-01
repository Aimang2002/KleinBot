#include <gtest/gtest.h>

#include "GroupCardFixture.h"
#include "Memory/MemoryExtractor.h"
#include "Memory/MemoryOptions.h"
#include "Memory/MemoryService.h"
#include "Memory/MemoryStore.h"
#include "ModelApiCaller/Dock.hpp"
#include "ModelRegistry/ModelRegistry.h"
#include "Persistence/ConversationStore.h"
#include "utils/Live.h"
#include "QuickMemoryService.h"
#include "TestTempPath.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

// 写入质量（S3c，ADR-038）：写之前先查（已有的主体与相关的已有记忆列给提取模型）、别名只增不减并在召回时
// 展开、群卡列出别的群用过的项名。数据都是假的

namespace
{
class TempDir
{
public:
    TempDir()
        : dir(testTempPath("write-quality-" + std::to_string(reinterpret_cast<std::uintptr_t>(this))))
    {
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

MemoryItem fact(std::uint64_t user, const std::string &subjectKey, const std::string &name,
                std::vector<std::string> aliases, const std::string &predicate, const std::string &value,
                std::int64_t source)
{
    MemoryItem item;
    item.user_id = user;
    item.memory_key = subjectKey + "." + predicate;
    item.memory_type = "preference";
    item.canonical_text = name + "：" + predicate + " = " + value;
    item.search_text = name + " " + value;
    for (const std::string &alias : aliases)
        item.search_text += " " + alias;
    item.subject_key = subjectKey;
    item.subject_type = subjectKey.substr(0, subjectKey.find(':'));
    item.subject_name = name;
    item.subject_aliases = std::move(aliases);
    item.predicate = predicate;
    item.value_text = value;
    item.importance = 0.8;
    item.confidence = 0.9;
    item.source_start_id = source;
    item.source_end_id = source + 1;
    return item;
}

bool contains(const std::vector<std::string> &values, const std::string &value)
{
    return std::find(values.begin(), values.end(), value) != values.end();
}
} // namespace

// 别名只增不减：同一个主体后来提到的叫法并进去，先前的不丢；查询提到其中一个叫法时补上其他叫法
TEST(WriteQualityTest, AliasesAccumulateAndExpandQueries)
{
    TempDir dir;
    MemoryStore store(dir.path("memory.db"));
    store.upsert(fact(10, "game:hsr", "崩坏：星穹铁道", {"星铁"}, "play_status", "在玩", 1));
    store.upsert(fact(10, "game:hsr", "崩坏：星穹铁道", {"崩铁"}, "favorite_character", "黄泉", 3));

    const std::vector<std::string> extra = store.aliasExpansions(10, {"星铁最近抽了谁"}, 8);
    EXPECT_TRUE(contains(extra, "崩坏：星穹铁道"));
    EXPECT_TRUE(contains(extra, "崩铁")) << "后来的叫法并进来了";
    EXPECT_FALSE(contains(extra, "星铁")) << "查询里已有的不重复补";
    EXPECT_TRUE(store.aliasExpansions(10, {"今天天气不错"}, 8).empty()) << "没提到的主体不展开";
    EXPECT_TRUE(store.aliasExpansions(20, {"星铁"}, 8).empty()) << "别人的实体不展开";
    EXPECT_EQ(store.aliasExpansions(10, {"星铁"}, 1).size(), 1u) << "至多补 limit 个";
}

// 召回时展开别名：用口语叫法问，也能找到用正式名字记下的记忆
TEST(WriteQualityTest, RecallFindsMemoriesByAlias)
{
    TempDir dir;
    const std::string databasePath = dir.path("memory.db");
    const std::string modelPath = dir.path("models.json");
    std::ofstream(modelPath) << R"({"Models":[]})";
    {
        MemoryStore seed(databasePath);
        MemoryItem item = fact(10, "game:hsr", "崩坏：星穹铁道", {"星铁"}, "play_status", "每天都玩", 1);
        item.memory_key = "preference.current_game";
        item.canonical_text = "用户每天都玩崩坏：星穹铁道";
        item.search_text = "崩坏：星穹铁道 每天 玩";
        seed.upsert(item);
    }
    ConversationStore conversations(databasePath);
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

    const std::string result = service.recall(10, {"星铁"}, 5);
    EXPECT_NE(result.find("用户每天都玩崩坏：星穹铁道"), std::string::npos) << result;
    service.shutdown();
}

// 写之前先查：这段对话提到的主体排前面；相关的已有事实与记忆列出来；人物卡与别人的不列
TEST(WriteQualityTest, ExtractionContextListsKnownSubjectsAndRelatedMemories)
{
    TempDir dir;
    MemoryStore store(dir.path("memory.db"));
    store.upsert(fact(10, "user:self", "用户本人", {"我"}, "city", "杭州", 1));
    store.upsert(fact(10, "pet:cat", "家里的猫", {"橘子"}, "breed", "橘猫", 3));
    store.upsert(fact(10, "game:hsr", "崩坏：星穹铁道", {"星铁"}, "play_status", "在玩", 5));
    store.setCardSlot(10, "card.call_name", "阿星", "称呼：阿星", 7);
    store.upsert(fact(20, "game:hsr", "崩坏：星穹铁道", {"星铁"}, "play_status", "别人的", 9));

    const ExtractionContext known = store.extractionContext(10, "我昨天星铁抽到了黄泉，猫也很乖");
    ASSERT_GE(known.subjects.size(), 3u);
    EXPECT_EQ(known.subjects.front().key, "game:hsr") << "提到名字或别名的主体排前面";
    EXPECT_EQ(known.subjects.front().aliases, "星铁");
    bool sawGame = false;
    for (const KnownMemory &memory : known.related)
    {
        EXPECT_EQ(memory.label.find("card."), std::string::npos) << "人物卡的槽位不列";
        EXPECT_NE(memory.text, "别人的");
        if (memory.label == "game:hsr · play_status")
        {
            sawGame = true;
            EXPECT_EQ(memory.text, "在玩");
        }
    }
    EXPECT_TRUE(sawGame);
    EXPECT_TRUE(store.extractionContext(30, "星铁").subjects.empty()) << "没有记忆的人什么都不列";
}

// 提取请求：已有的主体与相关记忆列在对话之前；system 里写明沿用已有的名字、本人与助手的主体统一
TEST(WriteQualityTest, ExtractionRequestListsWhatIsKnownBeforeTheConversation)
{
    TempDir dir;
    const std::string modelPath = dir.path("models.json");
    std::ofstream(modelPath) << R"({"Models":[]})";
    ModelRegistry registry(modelPath);
    MemoryExtractor extractor([](const ModelEndpointOptions &, const ChatRequest &) { return ChatResponse{}; },
                              registry);
    MemoryTurn turn;
    turn.user_text = "我昨天星铁抽到了黄泉";
    turn.assistant_text = "恭喜";
    turn.source_start_id = 1;
    turn.source_end_id = 2;
    ExtractionContext known;
    known.subjects.push_back({"game:hsr", "崩坏：星穹铁道", "星铁 崩铁"});
    known.subjects.push_back({"user:self", "用户本人", ""});
    known.related.push_back({"game:hsr · play_status", "在玩"});

    const ExtractionRequest request = extractor.buildRequest(10, {turn}, known);
    EXPECT_NE(request.userPrompt.find("- game:hsr｜崩坏：星穹铁道｜别名：星铁 崩铁\n"), std::string::npos);
    EXPECT_NE(request.userPrompt.find("- user:self｜用户本人\n"), std::string::npos);
    EXPECT_NE(request.userPrompt.find("- game:hsr · play_status：在玩\n"), std::string::npos);
    EXPECT_LT(request.userPrompt.find("这个人已有的主体"), request.userPrompt.find("待分析对话："));
    EXPECT_NE(request.systemPrompt.find("关于助手（你自己）的一律用 assistant:self"), std::string::npos);
    EXPECT_NE(request.systemPrompt.find("不要为同一件事另起新的 key 或 predicate"), std::string::npos);

    const ExtractionRequest bare = extractor.buildRequest(10, {turn});
    EXPECT_EQ(bare.userPrompt.find("这个人已有的主体"), std::string::npos) << "没有已有的就不加这两段";
    EXPECT_EQ(bare.userPrompt.find("相关的已有记忆"), std::string::npos);
}

// 群卡跨群项名：别的群用过、这个群还没有的名字，用过的群多的排前面；只有名字
TEST(WriteQualityTest, GroupCardOffersNamesOtherGroupsUse)
{
    TempDir dir;
    GroupCardFixture facts(dir.path("memory.db"));
    ASSERT_TRUE(facts.cards.write(100000001, "常玩的游戏", "原神").ok);
    ASSERT_TRUE(facts.cards.write(100000002, "常玩的游戏", "崩坏3").ok);
    ASSERT_TRUE(facts.cards.write(100000002, "群规", "不刷屏").ok);

    EXPECT_EQ(facts.cards.namesElsewhere(100000003), (std::vector<std::string>{"常玩的游戏", "群规"}));
    EXPECT_EQ(facts.cards.namesElsewhere(100000001), std::vector<std::string>{"群规"}) << "自己已有的不列";
    ASSERT_TRUE(facts.cards.write(100000002, "群规", "").ok); // 清掉的不算
    EXPECT_EQ(facts.cards.namesElsewhere(100000001), std::vector<std::string>{});
    facts.on = false;
    EXPECT_TRUE(facts.cards.namesElsewhere(100000003).empty()) << "长期记忆关着时不列";
}
