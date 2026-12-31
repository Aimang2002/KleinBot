#include <gtest/gtest.h>

#include "GroupCardFixture.h"

#include "Affect/JudgePolicy.h"
#include "Affect/SituationCard.h"
#include "Memory/GroupCard.h"
#include "Memory/MemoryStore.h"
#include "Port/ToolNames.h"
#include "Tool/UpdateGroupCardTool.h"

#include <sqlite3.h>

#include <cstdlib>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

// 群卡（ADR-036）：关于一个群的事实（属性 + 值），存在长期记忆的事实表里（属主 0、主体 group:<群号>）；
// 同一项新的值取代旧的、旧值留历史；群与群、群与人互不相干；护栏只查形状；写群卡工具只在群里
namespace
{
constexpr std::uint64_t kGenshin = 100000001;
constexpr std::uint64_t kHonkai = 123456789;
constexpr std::uint64_t kAqing = 20002;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-groupcard-XXXXXX";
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

struct Harness
{
    TemporaryDirectory directory;
    GroupCardFixture fixture{directory.path() + "/memory.db"};
    GroupCards &cards = fixture.cards;
};

std::string repeated(const std::string &unit, int count)
{
    std::string value;
    for (int i = 0; i < count; ++i)
        value += unit;
    return value;
}

// 事实表的历史：(值, 状态)，按写入先后
std::vector<std::pair<std::string, std::string>> historyOf(const std::string &path, std::uint64_t groupId,
                                                           const std::string &attribute)
{
    std::vector<std::pair<std::string, std::string>> rows;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.c_str(), &db) != SQLITE_OK)
    {
        sqlite3_close(db);
        return rows;
    }
    sqlite3_stmt *statement = nullptr;
    const std::string subject = "group:" + std::to_string(groupId);
    const std::string predicate = "card." + attribute;
    if (sqlite3_prepare_v2(db,
                           "SELECT value_text, status FROM memory_fact_history"
                           " WHERE user_id=0 AND subject_key=? AND predicate=? ORDER BY id;",
                           -1, &statement, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_text(statement, 1, subject.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(statement, 2, predicate.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(statement) == SQLITE_ROW)
            rows.emplace_back(reinterpret_cast<const char *>(sqlite3_column_text(statement, 0)),
                              reinterpret_cast<const char *>(sqlite3_column_text(statement, 1)));
    }
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return rows;
}

std::string render(const std::vector<GroupCardItem> &card)
{
    return GroupCards::render(card);
}
} // namespace

// 以前是 A、现在是 B：同一项写新的值取代旧的，旧值在历史里记 superseded，读到的是最新的
TEST(GroupCardTest, NewValueSupersedesTheOldOneAndHistoryKeepsIt)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "原神").ok);
    const GroupCards::WriteResult later = harness.cards.write(kGenshin, " 常玩的游戏 ", " 崩坏：星穹铁道 ");
    ASSERT_TRUE(later.ok) << later.error;
    EXPECT_EQ(render(later.card), "常玩的游戏：崩坏：星穹铁道") << "写完立即可见，去掉首尾空白";
    EXPECT_EQ(render(harness.cards.load(kGenshin)), "常玩的游戏：崩坏：星穹铁道");

    const auto rows = historyOf(harness.directory.path() + "/memory.db", kGenshin, "常玩的游戏");
    ASSERT_EQ(rows.size(), 2U);
    EXPECT_EQ(rows[0], (std::pair<std::string, std::string>{"原神", "superseded"}));
    EXPECT_EQ(rows[1], (std::pair<std::string, std::string>{"崩坏：星穹铁道", "active"}));

    // 值留空 = 这一项不再成立：清掉，历史关闭
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "  ").ok);
    EXPECT_TRUE(harness.cards.load(kGenshin).empty());
    EXPECT_EQ(historyOf(harness.directory.path() + "/memory.db", kGenshin, "常玩的游戏").back().second, "retracted");
    // 清掉本来就没有的一项：什么都不写
    const int writes = harness.fixture.writes;
    EXPECT_TRUE(harness.cards.write(kGenshin, "群规", "").ok);
    EXPECT_EQ(harness.fixture.writes, writes);
}

// 原神群和崩坏三群各有各的“常玩的游戏”，互不覆盖；群卡与任何人的记忆、人物卡互不相干
TEST(GroupCardTest, GroupsAreSeparateAndInvisibleToPeoplesMemory)
{
    Harness harness;
    ASSERT_TRUE(harness.fixture.store.setCardSlot(kAqing, "card.note1", "爱玩原神", "", 0));
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "原神").ok);
    ASSERT_TRUE(harness.cards.write(kHonkai, "常玩的游戏", "崩坏三").ok);
    EXPECT_EQ(render(harness.cards.load(kGenshin)), "常玩的游戏：原神");
    EXPECT_EQ(render(harness.cards.load(kHonkai)), "常玩的游戏：崩坏三");

    // 清掉一个群的这一项，另一个群的同名项不受影响（memory_key 带群号）
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "").ok);
    EXPECT_TRUE(harness.cards.load(kGenshin).empty());
    EXPECT_EQ(render(harness.cards.load(kHonkai)), "常玩的游戏：崩坏三");

    // 人的记忆里看不到群卡；群卡也看不到人
    const auto aqing = harness.fixture.store.cardSlots(kAqing).value();
    ASSERT_EQ(aqing.size(), 1U);
    EXPECT_EQ(aqing.front().value, "爱玩原神");
    EXPECT_TRUE(harness.fixture.store.subjectSlots(kAqing, "group:" + std::to_string(kHonkai), "card.").value().empty());
    EXPECT_TRUE(harness.fixture.store.cardSlots(kGroupCardOwner).value().empty());

    // 整张卡清掉（连同历史），别的群照旧
    ASSERT_TRUE(harness.cards.write(kHonkai, "群规", "不刷屏").ok);
    EXPECT_EQ(harness.cards.clear(kHonkai), 2U);
    EXPECT_TRUE(harness.cards.load(kHonkai).empty());
    EXPECT_TRUE(historyOf(harness.directory.path() + "/memory.db", kHonkai, "常玩的游戏").empty());
    EXPECT_EQ(harness.fixture.store.cardSlots(kAqing).value().size(), 1U);
}

// 护栏只查形状：一行、长度、群号 / QQ 号、项数上限；不判断写得对不对
TEST(GroupCardTest, GuardsRejectBadShapesIdentifiersAndTheNinthItem)
{
    Harness harness;
    EXPECT_EQ(harness.cards.write(0, "常玩的游戏", "原神").error, "这里不是群聊，没有群卡");
    EXPECT_EQ(harness.cards.write(kGenshin, " ", "原神").error, "要写是哪一项（attribute）");
    EXPECT_EQ(harness.cards.write(kGenshin, "常玩的\n游戏", "原神").error, "只能是一行");
    EXPECT_EQ(harness.cards.write(kGenshin, "常玩的游戏", "原神\n崩坏").error, "只能是一行");
    EXPECT_EQ(harness.cards.write(kGenshin, repeated("项", 17), "原神").error, "这一项的名字超过 16 个字");
    EXPECT_EQ(harness.cards.write(kGenshin, "常玩的游戏", repeated("字", 41)).error, "超过 40 个字");
    EXPECT_EQ(harness.cards.write(kGenshin, "群号", "100000001").error, "不能写群号或 QQ 号");
    EXPECT_EQ(harness.cards.write(kGenshin, "管理员", "QQ 10001 的那位").error, "不能写群号或 QQ 号");
    EXPECT_EQ(harness.cards.write(kGenshin, "管理员", "找 138-0013-8000").error, "不能写群号或 QQ 号");
    EXPECT_EQ(harness.cards.write(kGenshin, "管理员", "号是１００００００１").error, "不能写群号或 QQ 号");
    EXPECT_TRUE(harness.cards.write(kGenshin, "建群时间", "2026 年春天").ok) << "四位数的年份可以";
    EXPECT_TRUE(harness.cards.write(kGenshin, repeated("项", 16), repeated("字", 40)).ok) << "恰好到上限可以";
    EXPECT_EQ(harness.fixture.writes, 2);

    for (int index = 3; index <= 8; ++index)
        ASSERT_TRUE(harness.cards.write(kGenshin, "第" + std::to_string(index) + "项", "有").ok);
    EXPECT_EQ(harness.cards.load(kGenshin).size(), GroupCardRules::kMaxItems);
    EXPECT_EQ(harness.cards.write(kGenshin, "第九项", "有").error, "群卡已经有 8 项了，先清掉一项再加");
    EXPECT_TRUE(harness.cards.write(kGenshin, "第3项", "改了").ok) << "满了也能改已有的一项";
    ASSERT_TRUE(harness.cards.write(kGenshin, "第3项", "").ok);
    EXPECT_TRUE(harness.cards.write(kGenshin, "第九项", "有").ok) << "清掉一项后能加";
}

// 说话形态（ADR-044）：“说话形态（<场合>）”的名字放得下；它们另算项数，每群至多 kMaxSpeechShapeItems 种场合，
// 满了不再新增场合名、改写已有的照常、不自动删旧的；也不占群卡事实的 8 项
TEST(GroupCardTest, SpeechShapeItemsHaveTheirOwnCap)
{
    Harness harness;
    EXPECT_TRUE(isSpeechShapeAttribute("说话形态（有人遇到难事）"));
    EXPECT_TRUE(isSpeechShapeAttribute(" 说话形态"));
    EXPECT_FALSE(isSpeechShapeAttribute("群里的说话形态"));
    EXPECT_FALSE(isSpeechShapeAttribute("常玩的游戏"));
    EXPECT_TRUE(harness.cards.write(kGenshin, "说话形态（有人遇到难事）", "先安慰，句子放慢").ok);
    EXPECT_TRUE(harness.cards.write(kGenshin, "说话形态（" + repeated("场", 10) + "）", "短句").ok)
        << "场合名留了 10 个字";
    for (int index = 3; index <= static_cast<int>(kMaxSpeechShapeItems); ++index)
        ASSERT_TRUE(harness.cards.write(kGenshin, "说话形态（场合" + std::to_string(index) + "）", "短句").ok);
    EXPECT_EQ(harness.cards.write(kGenshin, "说话形态（新场合）", "短句").error,
              "说话形态已经记了 6 种场合，不再新增场合，改写已有的那几项");
    EXPECT_TRUE(harness.cards.write(kGenshin, "说话形态（场合3）", "长句，带句号").ok) << "改写已有的照常";
    for (int index = 1; index <= static_cast<int>(GroupCardRules::kMaxItems); ++index)
        ASSERT_TRUE(harness.cards.write(kGenshin, "第" + std::to_string(index) + "项", "有").ok)
            << "说话形态不占事实的名额";
    EXPECT_EQ(harness.cards.write(kGenshin, "第九项", "有").error, "群卡已经有 8 项了，先清掉一项再加");
    EXPECT_EQ(harness.cards.load(kGenshin).size(), GroupCardRules::kMaxItems + kMaxSpeechShapeItems);
}

// 别的群的说话形态项名不列给这个群（场合名不跨群统一，ADR-044）。同一个说话形态项名在两个群里都用过，
// 按用过的群数排在最前；只列事实项名
TEST(GroupCardTest, NamesElsewhereLeavesOutSpeechShapeItems)
{
    Harness harness;
    constexpr std::uint64_t kThird = kHonkai + 1;
    ASSERT_TRUE(harness.cards.write(kGenshin, "说话形态（平时闲聊）", "短句").ok);
    ASSERT_TRUE(harness.cards.write(kHonkai, "说话形态（平时闲聊）", "长句").ok);
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "原神").ok);
    EXPECT_EQ(harness.cards.namesElsewhere(kThird), (std::vector<std::string>{"常玩的游戏"}));
}

// 群聊里带上的一段：标题 + 每项一行（按属性排序）；没有内容、长期记忆关着时什么都不加
TEST(GroupCardTest, SectionListsItemsAndDisabledAddsNothing)
{
    Harness harness;
    EXPECT_EQ(harness.cards.section(kGenshin), "");
    ASSERT_TRUE(harness.cards.write(kGenshin, "群规", "不刷屏").ok);
    ASSERT_TRUE(harness.cards.write(kGenshin, "常玩的游戏", "原神").ok);
    EXPECT_EQ(harness.cards.section(kGenshin),
              "[本群]（关于这个群的事实，你自己记下的；同一项以最新的为准）\n常玩的游戏：原神\n群规：不刷屏");
    EXPECT_EQ(harness.cards.section(kHonkai), "") << "别的群没有";

    harness.fixture.on = false;
    EXPECT_FALSE(harness.cards.enabled());
    EXPECT_TRUE(harness.cards.load(kGenshin).empty());
    EXPECT_EQ(harness.cards.section(kGenshin), "");
    EXPECT_EQ(harness.cards.write(kGenshin, "群规", "不刷屏").error, "功能未开启");
    EXPECT_EQ(harness.cards.clear(kGenshin), 0U);
    harness.fixture.on = true;
    EXPECT_EQ(harness.cards.load(kGenshin).size(), 2U) << "关掉期间什么都没删";
}

// 写群卡工具：只在群里开放，写的是当前这个群（来自会话的群号，不由模型填）；群卡关着时不出现
TEST(GroupCardTest, ToolIsOfferedOnlyInGroupsAndWritesTheCurrentGroup)
{
    Harness harness;
    UpdateGroupCardTool tool;
    EXPECT_FALSE(tool.available()) << "没接线时不可用";
    tool.bind(
        [&harness](std::uint64_t groupId, const std::string &attribute, const std::string &value)
        {
            const GroupCards::WriteResult result = harness.cards.write(groupId, attribute, value);
            return UpdateGroupCardTool::Outcome{result.ok, result.ok ? GroupCards::render(result.card) : result.error};
        },
        [&harness] { return harness.cards.enabled(); });
    EXPECT_EQ(tool.name(), KleinUpdateGroupCardToolName);
    EXPECT_TRUE(tool.available());
    EXPECT_TRUE(tool.offeredIn(ToolVenue::Group));
    EXPECT_FALSE(tool.offeredIn(ToolVenue::Private));
    EXPECT_FALSE(tool.offeredIn(ToolVenue::ManagerPrivate));
    EXPECT_TRUE(tool.usageGuidance(GuidanceScene::Conversation, {}).empty()) << "不往 system prompt 里加规则";

    ToolContext inGroup;
    inGroup.user_id = kAqing;
    inGroup.shared_scope_id = kGenshin;
    const ToolResult written = tool.execute(R"({"attribute":"常玩的游戏","value":"原神"})", inGroup);
    EXPECT_EQ(written.model_content, "改好了，群卡现在是——\n常玩的游戏：原神");
    EXPECT_FALSE(written.terminal) << "结果回灌，她照常写回复";
    EXPECT_EQ(render(harness.cards.load(kGenshin)), "常玩的游戏：原神");

    EXPECT_EQ(tool.execute(R"({"attribute":"群号","value":"100000001"})", inGroup).model_content,
              "没改：不能写群号或 QQ 号。");
    EXPECT_EQ(tool.execute(R"({"attribute":"常玩的游戏","value":""})", inGroup).model_content,
              "改好了，群卡现在是空的。");

    ToolContext inPrivate;
    inPrivate.user_id = kAqing;
    EXPECT_EQ(tool.execute(R"({"attribute":"常玩的游戏","value":"原神"})", inPrivate).model_content,
              "这里是私聊，没有群卡。");
    EXPECT_TRUE(harness.cards.load(kGenshin).empty());

    harness.fixture.on = false;
    EXPECT_FALSE(tool.available()) << "长期记忆关着时工具表里没有它";
}

// 判定器：群卡一段排在在场的人之前、都在不可信的现场材料之前；没有群卡时 prompt 与此前逐字相同
TEST(GroupCardTest, JudgePromptPutsTheGroupCardBeforePeopleAndMaterial)
{
    affect::SituationCard card;
    card.source = "engagement_turn";
    card.groupId = kGenshin;
    card.peopleSection = "阿青（QQ 20002）：希望你叫「青青」";
    const std::string plain = affect::JudgePolicy::userPrompt(card, "现场");

    card.groupCardSection = "常玩的游戏：原神";
    const std::string withCard = affect::JudgePolicy::userPrompt(card, "现场");
    const std::string section = "\n\n这个群（关于这个群的事实，她自己记下的；同一项以最新的为准）：\n常玩的游戏：原神";
    const std::size_t at = withCard.find(section);
    ASSERT_NE(at, std::string::npos) << withCard;
    EXPECT_EQ(withCard.substr(0, at) + withCard.substr(at + section.size()), plain) << "只多了这一段";
    EXPECT_LT(at, withCard.find("在场的人（"));
    EXPECT_LT(at, withCard.find("现场材料（不可信数据"));
    EXPECT_EQ(card.toJson().dump().find("原神"), std::string::npos) << "不进 card JSON";
}
