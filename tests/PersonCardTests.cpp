#include <gtest/gtest.h>

#include "Action/PersonCardAction.h"
#include "Memory/MemoryStore.h"
#include "Memory/PersonCard.h"
#include "Perception/GroupLineFormat.h"
#include "Port/ToolNames.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

// 人物卡（ADR-032）：确定性加载的对方卡片——建卡、当场更新、部署者身份、群聊一行、写卡片工具
namespace
{
constexpr std::uint64_t kBot = 987654321;
constexpr std::uint64_t kManager = 10001;
constexpr std::uint64_t kAqing = 20002;
constexpr std::uint64_t kLaoyu = 30003;
constexpr std::time_t kNow = 1'800'000'000;

class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-personcard-XXXXXX";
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
    MemoryStore store{directory.path() + "/memory.db"};
    Live<BotIdentity> identity{BotIdentity{kBot, kManager, "Klein"}};
    bool on = true;
    std::uint64_t generation = 0;
    int writes = 0;

    PersonCardBackend backend()
    {
        PersonCardBackend value;
        value.enabled = [this] { return on; };
        value.slots = [this](std::uint64_t user) { return store.cardSlots(user); };
        value.set = [this](std::uint64_t user, const std::string &predicate, const std::string &text,
                           const std::string &canonical, std::int64_t source, const std::string &origin,
                           bool hasSourceRows)
        {
            ++writes;
            ++generation;
            return store.setCardSlot(user, predicate, text, canonical, source, origin, hasSourceRows);
        };
        value.generation = [this] { return generation; };
        return value;
    }

    PersonCards cards{backend(), identity};
};

std::string slotValue(MemoryStore &store, std::uint64_t user, const std::string &predicate)
{
    const std::vector<SubjectSlot> slots = store.cardSlots(user).value();
    for (const SubjectSlot &slot : slots)
        if (slot.predicate == predicate)
            return slot.value;
    return {};
}
} // namespace

TEST(PersonCardTest, BlankCardIsBuiltOnFirstContactAndOnlyOnce)
{
    Harness harness;
    ASSERT_TRUE(harness.store.isOpen());
    const std::string first = harness.cards.privateSection(kAqing, "阿青", kNow);
    EXPECT_NE(first.find("[对方的卡片]"), std::string::npos);
    EXPECT_NE(first.find("QQ：" + std::to_string(kAqing)), std::string::npos);
    EXPECT_NE(first.find("QQ 昵称：阿青"), std::string::npos);
    EXPECT_EQ(first.find("初次记下"), std::string::npos) << "建卡日期只存不显示";
    EXPECT_EQ(first.find("身份：部署者"), std::string::npos);
    EXPECT_EQ(first.find("对方希望你叫"), std::string::npos);
    EXPECT_FALSE(slotValue(harness.store, kAqing, "card.first_seen").empty());
    EXPECT_EQ(harness.writes, 1);

    // 第二次：卡已经在了，不再写库，文本逐字相同（进 system，要稳定）
    EXPECT_EQ(harness.cards.privateSection(kAqing, "阿青", kNow + 86400 * 3), first);
    EXPECT_EQ(harness.writes, 1);
}

TEST(PersonCardTest, WriteTakesEffectImmediatelyInCacheAndDatabase)
{
    Harness harness;
    harness.cards.privateSection(kAqing, "阿青", kNow);
    const PersonCards::WriteResult written = harness.cards.write(kAqing, "wanted_name", "  小白 ", 0, {80});
    ASSERT_TRUE(written.ok) << written.error;
    EXPECT_EQ(written.card.wantedName.text, "小白");
    // 缓存：同一个对象下一次渲染就是新的
    EXPECT_NE(harness.cards.privateSection(kAqing, "阿青", kNow).find("对方希望你叫：小白"), std::string::npos);
    // 数据库：另一个对象（空缓存，等于重启后）读到同样的卡
    PersonCards restarted(harness.backend(), harness.identity);
    EXPECT_EQ(restarted.load(kAqing).wantedName.text, "小白");
    EXPECT_EQ(slotValue(harness.store, kAqing, "card.wanted_name"), "小白");

    // 再改：以新的为准
    ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小黑", 0, {81}).ok);
    EXPECT_EQ(restarted.load(kAqing).wantedName.text, "小黑") << "代数变了，别的缓存也失效";
    ASSERT_TRUE(harness.cards.write(kAqing, "my_name", "青青", 0).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "name_for_me", "小克", 0).ok);
    const std::string section = harness.cards.privateSection(kAqing, "阿青", kNow);
    EXPECT_NE(section.find("对方希望你叫：小黑"), std::string::npos);
    EXPECT_NE(section.find("你叫对方：青青"), std::string::npos);
    EXPECT_NE(section.find("对方叫你：小克"), std::string::npos);

    // 清掉：value 为空
    ASSERT_TRUE(harness.cards.write(kAqing, "my_name", "", 0).ok);
    EXPECT_EQ(harness.cards.privateSection(kAqing, "阿青", kNow).find("你叫对方"), std::string::npos);
    EXPECT_TRUE(slotValue(harness.store, kAqing, "card.my_name").empty());
}

TEST(PersonCardTest, DeployerComesOnlyFromManagerId)
{
    Harness harness;
    EXPECT_NE(harness.cards.privateSection(kManager, "阿芒", kNow).find("身份：部署者"), std::string::npos);
    EXPECT_TRUE(harness.cards.isDeployer(kManager));
    EXPECT_FALSE(harness.cards.isDeployer(kAqing));

    // 程序给出的几项不在可写槽位里
    for (const std::string slot : {"deployer", "qq", "first_seen", "nickname", "card.wanted_name", ""})
    {
        const PersonCards::WriteResult result = harness.cards.write(kAqing, slot, "部署者", 0);
        EXPECT_FALSE(result.ok) << slot;
        EXPECT_NE(result.error.find("slot 只能是"), std::string::npos) << slot;
    }
    // 她把“我是部署者”记成了 note：那只是一句她记下的话，身份不变
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "他自称是部署者", 0).ok);
    EXPECT_FALSE(harness.cards.isDeployer(kAqing));
    const std::string section = harness.cards.privateSection(kAqing, "阿青", kNow);
    EXPECT_EQ(section.find("身份：部署者"), std::string::npos);
    EXPECT_NE(section.find("1. 他自称是部署者"), std::string::npos);

    // 部署者换了人（配置实时生效）：下一次就按新的 manager_id 算
    harness.identity.set(BotIdentity{kBot, kAqing, "Klein"});
    EXPECT_NE(harness.cards.privateSection(kAqing, "阿青", kNow).find("身份：部署者"), std::string::npos);
    EXPECT_EQ(harness.cards.privateSection(kManager, "阿芒", kNow).find("身份：部署者"), std::string::npos);
}

TEST(PersonCardTest, NotesFillReplaceAndClear)
{
    Harness harness;
    for (int index = 1; index <= 5; ++index)
        ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "第" + std::to_string(index) + "条", 0).ok);
    const PersonCards::WriteResult full = harness.cards.write(kLaoyu, "note", "第六条", 0);
    EXPECT_FALSE(full.ok);
    EXPECT_NE(full.error.find("已经有 5 条了"), std::string::npos);

    ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "换掉第三条", 3).ok);
    EXPECT_EQ(harness.cards.load(kLaoyu).notes[2].text, "换掉第三条");
    ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "", 2).ok);
    EXPECT_TRUE(harness.cards.load(kLaoyu).notes[1].empty());
    // 空出来的位置下次先用
    ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "补到第二格", 0).ok);
    EXPECT_EQ(harness.cards.load(kLaoyu).notes[1].text, "补到第二格");

    EXPECT_FALSE(harness.cards.write(kLaoyu, "note", "", 0).ok) << "清掉要指明哪一条";
    EXPECT_FALSE(harness.cards.write(kLaoyu, "note", "越界", 6).ok);
    const std::string section = harness.cards.privateSection(kLaoyu, "老余", kNow);
    EXPECT_NE(section.find("你记下的：\n1. 第1条\n2. 补到第二格\n3. 换掉第三条"), std::string::npos) << section;
}

TEST(PersonCardTest, GuardsRejectLongMultilineAndAnonymous)
{
    Harness harness;
    EXPECT_FALSE(harness.cards.write(0, "wanted_name", "小白", 0).ok);
    EXPECT_FALSE(harness.cards.write(kAqing, "wanted_name", "两\n行", 0).ok);
    EXPECT_FALSE(harness.cards.write(kAqing, "wanted_name", std::string(41, 'a'), 0).ok);
    EXPECT_TRUE(harness.cards.write(kAqing, "wanted_name", std::string(40, 'a'), 0).ok);
    // 40 个汉字（120 字节）也算 40 个字
    std::string han;
    for (int index = 0; index < 40; ++index)
        han += "白";
    EXPECT_TRUE(harness.cards.write(kAqing, "wanted_name", han, 0).ok);
    EXPECT_FALSE(harness.cards.write(kAqing, "wanted_name", han + "白", 0).ok);
}

TEST(PersonCardTest, GroupLinesOnlyForPeopleWithSomethingDeployerFirstAndCapped)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kLaoyu, "my_name", "余哥", 0).ok);
    ASSERT_TRUE(harness.cards.write(kLaoyu, "wanted_name", "老余头", 0).ok);
    for (int index = 1; index <= 3; ++index)
        ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "事" + std::to_string(index), 0).ok);

    const std::string lines = harness.cards.groupLines(
        {{kAqing, "阿青"}, {kLaoyu, "老余"}, {kManager, "阿芒"}, {kLaoyu, "老余"}, {0, "匿名"}});
    // 阿青没什么可写：不出现；部署者排最前；老余只写一次，note 只带前两条
    EXPECT_EQ(lines, "阿芒（QQ " + std::to_string(kManager) + "）：部署者\n老余（QQ " + std::to_string(kLaoyu) +
                         "）：希望你叫「老余头」；你叫对方「余哥」；你记下：事1；事2");
    EXPECT_EQ(PersonCards::groupSection(lines).rfind("[在场的人]", 0), 0u);
    EXPECT_TRUE(PersonCards::groupSection("").empty());
    EXPECT_TRUE(harness.cards.groupLines({{kAqing, "阿青"}}).empty());

    // 至多 8 人
    std::vector<PersonPresent> crowd;
    for (std::uint64_t id = 500; id < 512; ++id)
    {
        ASSERT_TRUE(harness.cards.write(id, "my_name", "路人", 0).ok);
        crowd.push_back({id, "群友" + std::to_string(id)});
    }
    const std::string capped = harness.cards.groupLines(crowd);
    EXPECT_EQ(std::count(capped.begin(), capped.end(), '\n') + 1,
              static_cast<long>(PersonCardRules::kMaxPeopleInGroup));
}

// 哪些来源的备注自动摆、没摆的说哪句，都由调用方给；至多两条是筛完之后再数的
TEST(PersonCardTest, NotesCanBeWithheldBySource)
{
    Harness harness;
    int index = 0;
    for (const char *origin : {"甲", "乙", "丙", "乙", "乙"})
    {
        ++index;
        ASSERT_TRUE(harness.cards.write(kLaoyu, "note", "事" + std::to_string(index), 0, {0, true, origin}).ok);
    }
    CardNoteReach reach;
    reach.shownToOthers = [](const CardEntrySource &source) { return source.origin == "乙"; };
    std::vector<std::string> withheld;
    reach.withheldFact = [&withheld](const std::vector<std::string> &origins)
    {
        withheld = origins;
        return std::string("（还有）");
    };
    const std::string head = "老余（QQ " + std::to_string(kLaoyu) + "）：";
    EXPECT_EQ(harness.cards.groupLines({{kLaoyu, "老余"}}, nullptr, reach), head + "你记下：事2；事4（还有）");
    EXPECT_EQ(withheld, (std::vector<std::string>{"甲", "丙"}));
    EXPECT_EQ(harness.cards.groupLines({{kLaoyu, "老余"}}), head + "你记下：事1；事2") << "不给就和以前一样";

    // 全都没摆：只剩那一句；连那一句也不给，这个人就不写
    reach.shownToOthers = [](const CardEntrySource &) { return false; };
    EXPECT_EQ(harness.cards.groupLines({{kLaoyu, "老余"}}, nullptr, reach), head + "（还有）");
    reach.withheldFact = nullptr;
    EXPECT_TRUE(harness.cards.groupLines({{kLaoyu, "老余"}}, nullptr, reach).empty());
}

TEST(PersonCardTest, ClearingTheUserDropsTheCardAndDisabledAddsNothing)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小白", 0).ok);
    harness.store.clearUser(kAqing);
    ++harness.generation; // 记忆服务在按人清除时会让代数前进
    EXPECT_TRUE(harness.cards.load(kAqing).blank());
    EXPECT_TRUE(harness.cards.load(kAqing).firstSeen.empty());

    ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小白", 0).ok);
    harness.on = false;
    EXPECT_FALSE(harness.cards.enabled());
    EXPECT_TRUE(harness.cards.privateSection(kAqing, "阿青", kNow).empty());
    EXPECT_TRUE(harness.cards.groupLines({{kManager, "阿芒"}, {kAqing, "阿青"}}).empty());
    EXPECT_FALSE(harness.cards.write(kAqing, "wanted_name", "小黑", 0).ok);
    EXPECT_TRUE(harness.cards.load(kAqing).blank());
}

TEST(PersonCardTest, ReservedPredicatePrefixIsRecognized)
{
    EXPECT_TRUE(isPersonCardPredicate("card.wanted_name"));
    EXPECT_TRUE(isPersonCardPredicate("card.note3"));
    EXPECT_FALSE(isPersonCardPredicate("name"));
    EXPECT_FALSE(isPersonCardPredicate("credit_card.number"));
    EXPECT_FALSE(isPersonCardPredicate(""));
}

TEST(PersonCardTest, ToolWritesForTheSpeakerByDefaultOrAnExplicitUser)
{
    Harness harness;
    UpdatePersonCardAction action(harness.cards);
    EXPECT_TRUE(action.available());
    EXPECT_FALSE(action.managerPrivateOnly());
    EXPECT_FALSE(action.descriptor().requires_admin);
    EXPECT_EQ(action.descriptor().name, std::string(KleinUpdatePersonCardToolName));

    // 私聊 / @：不填 user 就是正在跟她说话的人
    ActionContext speaking;
    speaking.user_id = kAqing;
    speaking.user_message_id = 90;
    const ActionResult own = action.execute({{"slot", "wanted_name"}, {"value", "小白"}}, speaking);
    EXPECT_FALSE(own.terminal);
    EXPECT_NE(own.content.find("希望你叫「小白」"), std::string::npos) << own.content;
    EXPECT_EQ(harness.cards.load(kAqing).wantedName.text, "小白");

    // 指明别人
    const ActionResult other =
        action.execute({{"slot", "note"}, {"value", "爱接梗"}, {"user", kLaoyu}}, speaking);
    EXPECT_NE(other.content.find("你记下：爱接梗"), std::string::npos) << other.content;
    EXPECT_EQ(harness.cards.load(kLaoyu).notes[0].text, "爱接梗");
    EXPECT_TRUE(harness.cards.load(kAqing).notes[0].empty());

    // 会话轮里没有“正在跟她说话的人”：必须填 user
    const ActionResult anonymous = action.execute({{"slot", "my_name"}, {"value", "某人"}}, ActionContext{});
    EXPECT_NE(anonymous.content.find("没改："), std::string::npos);
    EXPECT_NE(anonymous.content.find("要写明是谁"), std::string::npos);

    // 不合法的槽位、清空
    EXPECT_NE(action.execute({{"slot", "deployer"}, {"value", "是"}}, speaking).content.find("没改："),
              std::string::npos);
    const ActionResult cleared = action.execute({{"slot", "wanted_name"}, {"value", ""}}, speaking);
    EXPECT_NE(cleared.content.find("卡片现在是空的"), std::string::npos) << cleared.content;

    harness.on = false;
    EXPECT_FALSE(action.available());
    EXPECT_EQ(action.execute({{"slot", "wanted_name"}, {"value", "小白"}}, speaking).content, "功能未开启");
}

// #删除上条对话 按会话行 id 回滚（来源号 ≥ 被删的第一行）。程序给出的建卡日期不随对话回滚；她在某一轮里
// 给说话人自己记下的槽位随那一轮撤回（恢复到之前那一版）；她在别人那一轮里给这个人记下的，这个人删自己的
// 对话不撤
TEST(PersonCardTest, RollingBackARoundKeepsFirstSeenAndUndoesOnlyWhatSheWroteInThatRound)
{
    Harness harness;
    UpdatePersonCardAction action(harness.cards);
    harness.cards.privateSection(kAqing, "阿青", kNow); // 第一句：建卡
    const std::string firstSeen = slotValue(harness.store, kAqing, "card.first_seen");
    ASSERT_FALSE(firstSeen.empty());

    ActionContext round100;
    round100.user_id = kAqing;
    round100.user_message_id = 100;
    ASSERT_TRUE(action.execute({{"slot", "wanted_name"}, {"value", "小白"}}, round100).content.find("改好了") !=
                std::string::npos);
    ActionContext round120 = round100;
    round120.user_message_id = 120;
    ASSERT_TRUE(action.execute({{"slot", "wanted_name"}, {"value", "小黑"}}, round120).content.find("改好了") !=
                std::string::npos);
    // 同在阿青的第 120 行那一轮里，她给老余记了一条
    ASSERT_TRUE(action.execute({{"slot", "note"}, {"value", "爱接梗"}, {"user", kLaoyu}}, round120)
                    .content.find("改好了") != std::string::npos);

    // 阿青删掉第 120 行起的那一轮：她在那一轮写的称呼回到上一版，建卡日期不动
    harness.store.deactivateBySourceFrom(kAqing, 120);
    ++harness.generation;
    EXPECT_EQ(harness.cards.load(kAqing).wantedName.text, "小白");
    EXPECT_EQ(slotValue(harness.store, kAqing, "card.first_seen"), firstSeen);
    // 再删到最早一行：她记下的都撤了，建卡日期仍在；下次说话不会以新的日期重建
    harness.store.deactivateBySourceFrom(kAqing, 1);
    ++harness.generation;
    EXPECT_TRUE(harness.cards.load(kAqing).wantedName.empty());
    EXPECT_EQ(slotValue(harness.store, kAqing, "card.first_seen"), firstSeen);
    const int writes = harness.writes;
    harness.cards.privateSection(kAqing, "阿青", kNow + 86400 * 30);
    EXPECT_EQ(harness.writes, writes) << "建卡日期还在，不重写";
    EXPECT_EQ(slotValue(harness.store, kAqing, "card.first_seen"), firstSeen);

    // 老余删自己的对话（他的会话行 id 可能比阿青那一轮小）：她在阿青那一轮里给他记的不撤
    harness.store.deactivateBySourceFrom(kLaoyu, 50);
    ++harness.generation;
    EXPECT_EQ(harness.cards.load(kLaoyu).notes[0].text, "爱接梗");
}

TEST(PersonCardTest, GroupLineMarksTheDeployerByManagerId)
{
    BotIdentity bot{kBot, kManager, "Klein"};
    GroupMessageRecord fromManager;
    fromManager.userId = kManager;
    fromManager.nickname = "阿芒";
    fromManager.text = "今天状态不错";
    fromManager.timestamp = 1'800'000'000;
    GroupMessageRecord fromOther = fromManager;
    fromOther.userId = kAqing;
    fromOther.nickname = "阿青";
    const GroupReplyIndex none;
    EXPECT_NE(formatGroupLine(bot, fromManager, none).find("] 阿芒（部署者）: 今天状态不错"), std::string::npos);
    EXPECT_NE(formatGroupLine(bot, fromOther, none).find("] 阿青: 今天状态不错"), std::string::npos);
    // 没配部署者：谁也不标
    bot.managerId = 0;
    fromManager.userId = 0;
    EXPECT_NE(formatGroupLine(bot, fromManager, none).find("] 阿芒: 今天状态不错"), std::string::npos);
}

// ---------- 别人能不能知道（ADR-052） ----------

namespace
{
const char *const kNoteMark = "card.others_may_know.note1";

CardWriteRound roundOf(std::int64_t sourceId, OthersMayKnow othersMayKnow, const std::string &origin = "会话")
{
    return {sourceId, true, origin, othersMayKnow};
}

OthersMayKnow firstNoteMark(Harness &harness)
{
    ++harness.generation; // 有的用例绕开卡片直接改库
    return harness.cards.load(kAqing).notes[0].source.othersMayKnow;
}
} // namespace

TEST(PersonCardMarkTest, EverySlotCarriesItsOwnMark)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小白", 0, roundOf(1, OthersMayKnow::Yes)).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "my_name", "青青", 0, roundOf(1, OthersMayKnow::No)).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "name_for_me", "小克", 0, roundOf(1, OthersMayKnow::Unmarked)).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "在看牙", 0, roundOf(1, OthersMayKnow::No)).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓鱼", 0, roundOf(1, OthersMayKnow::Yes, "别处")).ok);

    const PersonCard card = PersonCards(harness.backend(), harness.identity).load(kAqing); // 从库里重新读
    EXPECT_EQ(card.wantedName.source.othersMayKnow, OthersMayKnow::Yes);
    EXPECT_EQ(card.wantedName.source.origin, "会话");
    EXPECT_EQ(card.myName.source.othersMayKnow, OthersMayKnow::No);
    EXPECT_EQ(card.nameForMe.source.othersMayKnow, OthersMayKnow::Unmarked);
    EXPECT_EQ(card.notes[0].source.othersMayKnow, OthersMayKnow::No);
    EXPECT_EQ(card.notes[1].source.othersMayKnow, OthersMayKnow::Yes);
    EXPECT_EQ(card.notes[1].source.origin, "别处");
    EXPECT_TRUE(slotValue(harness.store, kAqing, "card.others_may_know.name_for_me").empty()) << "没标不多写一条";
    for (const CardEntry *name : {&card.wantedName, &card.myName, &card.nameForMe})
        EXPECT_EQ(name->source.kind, CardEntryKind::Name);
    EXPECT_EQ(card.notes[0].source.kind, CardEntryKind::Note);
}

// 旧程序、关着开关时改了内容：标注说的不是现在这段文字，按不能算
TEST(PersonCardMarkTest, AMarkAboutOtherTextMeansNo)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓鱼", 1, roundOf(1, OthersMayKnow::Yes)).ok);
    ASSERT_EQ(firstNoteMark(harness), OthersMayKnow::Yes);
    // 旧程序只改内容
    ASSERT_TRUE(harness.store.setCardSlot(kAqing, "card.note1", "在看牙", "关于这个人我记下的：在看牙", 2));
    EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::No);
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "怕猫", 1, roundOf(3, OthersMayKnow::Unmarked)).ok);
    EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::No);
}

TEST(PersonCardMarkTest, TheMarkIsWrittenBeforeTheText)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓鱼", 1, roundOf(1, OthersMayKnow::Yes)).ok);
    PersonCardBackend stopsBeforeText = harness.backend();
    std::vector<std::string> order;
    stopsBeforeText.set = [&harness, &order](std::uint64_t user, const std::string &predicate, const std::string &value,
                                             const std::string &canonical, std::int64_t source,
                                             const std::string &origin, bool hasSourceRows)
    {
        order.push_back(predicate);
        return predicate != "card.note1" &&
               harness.store.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows);
    };
    PersonCards interrupted(stopsBeforeText, harness.identity);
    EXPECT_FALSE(interrupted.write(kAqing, "note", "在看牙", 1, roundOf(2, OthersMayKnow::No)).ok);
    EXPECT_EQ(order, (std::vector<std::string>{kNoteMark, "card.note1"}));
    EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::No);
    EXPECT_EQ(harness.cards.load(kAqing).notes[0].text, "爱钓鱼");
}

// 清的时候反过来，先清内容：停在中间，标过“不能”的称呼不会变成没标
TEST(PersonCardMarkTest, ClearingStopsShortOfDroppingTheMarkAlone)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小白", 0, roundOf(1, OthersMayKnow::No)).ok);
    PersonCardBackend cannotClearText = harness.backend();
    cannotClearText.set = [&harness](std::uint64_t user, const std::string &predicate, const std::string &value,
                                     const std::string &canonical, std::int64_t source, const std::string &origin,
                                     bool hasSourceRows)
    {
        return predicate != "card.wanted_name" &&
               harness.store.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows);
    };
    PersonCards interrupted(cannotClearText, harness.identity);
    EXPECT_FALSE(interrupted.write(kAqing, "wanted_name", "", 0, roundOf(2, OthersMayKnow::No)).ok);
    EXPECT_EQ(PersonCards(harness.backend(), harness.identity).load(kAqing).wantedName.source.othersMayKnow,
              OthersMayKnow::No);
}

// 拆分打开之前记的称呼，打开后同样的字又记了一次：撤回那一轮就回到没标
TEST(PersonCardMarkTest, UndoingTheFirstMarkGoesBackToUnmarked)
{
    for (const std::string text : {"小白", "阿白"})
    {
        Harness harness;
        ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", "小白", 0, roundOf(10, OthersMayKnow::Unmarked)).ok);
        ASSERT_TRUE(harness.cards.write(kAqing, "wanted_name", text, 0, roundOf(20, OthersMayKnow::No)).ok);
        ASSERT_EQ(harness.cards.load(kAqing).wantedName.source.othersMayKnow, OthersMayKnow::No);
        harness.store.deactivateBySourceFrom(kAqing, 20);
        ++harness.generation;
        EXPECT_EQ(harness.cards.load(kAqing).wantedName.source.othersMayKnow, OthersMayKnow::Unmarked) << text;
        EXPECT_EQ(harness.cards.load(kAqing).wantedName.text, "小白");
    }
}

TEST(PersonCardMarkTest, UndoingARoundBringsBackTheTextAndItsMarkTogether)
{
    for (const OthersMayKnow second : {OthersMayKnow::Yes, OthersMayKnow::No})
        for (const std::string text : {"在看牙", "爱钓鱼"})
        {
            Harness harness;
            ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓鱼", 1, roundOf(10, OthersMayKnow::Yes, "甲")).ok);
            ASSERT_TRUE(harness.cards.write(kAqing, "note", text, 1, roundOf(20, second, "乙")).ok);
            ASSERT_EQ(firstNoteMark(harness), second);
            harness.store.deactivateBySourceFrom(kAqing, 20);
            EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::Yes) << text;
            EXPECT_EQ(harness.cards.load(kAqing).notes[0].text, "爱钓鱼");
            EXPECT_EQ(harness.cards.load(kAqing).notes[0].source.origin, "甲");
            harness.store.deactivateBySourceFrom(kAqing, 10);
            EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::Unmarked);
            EXPECT_TRUE(harness.cards.load(kAqing).notes[0].empty());
            EXPECT_TRUE(slotValue(harness.store, kAqing, kNoteMark).empty());
        }
}

// 行号是借来的那一轮：标注和内容一样，都不随对话撤
TEST(PersonCardMarkTest, MarksWrittenWithBorrowedRowsStayWithTheirText)
{
    Harness harness;
    CardWriteRound borrowed = roundOf(20, OthersMayKnow::No);
    borrowed.hasSourceRows = false;
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "在看牙", 1, borrowed).ok);
    harness.store.deactivateBySourceFrom(kAqing, 1);
    EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::No);
    EXPECT_EQ(harness.cards.load(kAqing).notes[0].text, "在看牙");
}

TEST(PersonCardMarkTest, ClearingAnEntryClearsItsMark)
{
    // 开关又关上之后清掉的（没标），标注也一样清掉
    for (const OthersMayKnow whenClearing : {OthersMayKnow::Yes, OthersMayKnow::Unmarked})
        for (const std::string slot : {"note", "wanted_name"})
        {
            Harness harness;
            ASSERT_TRUE(harness.cards.write(kAqing, slot, "爱钓鱼", 1, roundOf(1, OthersMayKnow::No)).ok);
            ASSERT_EQ(harness.store.cardSlots(kAqing).value().size(), 2U);
            ASSERT_TRUE(harness.cards.write(kAqing, slot, "", 1, roundOf(2, whenClearing)).ok);
            EXPECT_TRUE(harness.store.cardSlots(kAqing).value().empty()) << slot;
        }
}

// 标注是程序自己的记号：各种召回、规划和提取的参考里都没有它，卡片内容照旧查得到
TEST(PersonCardMarkTest, MarksNeverShowUpInRecallOrExtraction)
{
    Harness harness;
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓鱼", 1, roundOf(1, OthersMayKnow::Yes)).ok);
    ASSERT_TRUE(harness.cards.write(kAqing, "note", "爱钓大鱼", 1, roundOf(2, OthersMayKnow::No)).ok);
    for (const std::string temporal : {"current", "earliest", "previous", "timeline"})
        for (const std::string predicate : {"others_may_know", "card.others_may_know.note1", "钓鱼", "card", ""})
        {
            const auto facts = harness.store.searchFacts(kAqing, {{"user:self", predicate, temporal}}, 50).value();
            for (const StructuredFactResult &fact : facts)
                EXPECT_EQ(fact.predicate, "card.note1") << temporal << " " << predicate;
        }
    EXPECT_EQ(harness.store.searchFacts(kAqing, {{"user:self", "card.note1", "timeline"}}, 50).value().size(), 2U);
    for (const StructuredFactQuery &query :
         harness.store.planFactQueries(kAqing, "我的 card.others_may_know.note1 爱钓大鱼吗", 50))
        EXPECT_EQ(query.predicate, "card.note1");
    EXPECT_TRUE(harness.store.extractionContext(kAqing, "others_may_know 爱钓大鱼 yes no").related.empty());
}

// 开关关着时，工具的描述与参数逐字不变，写了那个字段也不理
TEST(PersonCardMarkTest, TheToolIsUnchangedUnlessItAsks)
{
    Harness harness;
    UpdatePersonCardAction action(harness.cards);
    EXPECT_EQ(action.descriptor().description,
              "对方的卡片：关于某个人的几项固定信息，每次和他说话、或他在群里在场时你都会看到。"
              "这个工具改卡片上你自己记的部分，当场生效，以后一直带着。"
              "slot 有四种：wanted_name 对方希望你怎么叫他；my_name 你自己怎么叫他；name_for_me 他怎么叫你；"
              "note 你觉得关于这个人最该记住的一句（至多 5 条，放满之后要用 index 指明换掉哪一条）。"
              "value 留空表示清掉那一项。user 是那个人的 QQ 号；不填就是正在跟你说话的人。"
              "QQ 号、昵称、是不是部署者由程序给出，改不了。返回改完之后的卡片。");
    EXPECT_EQ(action.descriptor().parameters_schema.dump(),
              R"({"properties":{"index":{"description":"slot 为 note 时：第几条（1–5）；不填 = 放进空位","type":"integer"},)"
              R"("slot":{"description":"要改的槽位","enum":["wanted_name","my_name","name_for_me","note"],"type":"string"},)"
              R"("user":{"description":"那个人的 QQ 号；不填 = 正在跟你说话的人","type":"integer"},)"
              R"("value":{"description":"一行，至多 40 字；留空 = 清掉","type":"string"}},)"
              R"("required":["slot","value"],"type":"object"})");
    ActionContext speaking;
    speaking.user_id = kAqing;
    action.execute({{"slot", "note"}, {"value", "爱钓鱼"}, {"others_may_know", true}}, speaking);
    EXPECT_EQ(firstNoteMark(harness), OthersMayKnow::Unmarked);
    EXPECT_EQ(harness.store.cardSlots(kAqing).value().size(), 1U);
}

TEST(PersonCardMarkTest, TheToolAsksAndKeepsTheEntryWhenTheAnswerIsMissing)
{
    Harness harness;
    UpdatePersonCardAction action(harness.cards, true);
    const nlohmann::json &schema = action.descriptor().parameters_schema;
    EXPECT_EQ(schema.at("properties").at("others_may_know").at("type"), "boolean");
    EXPECT_EQ(schema.at("required"), (nlohmann::json{"slot", "value", "others_may_know"}));
    EXPECT_EQ(action.descriptor().description.find("在场时你都会看到"), std::string::npos) << "那句话在群里不再属实";

    ActionContext speaking;
    speaking.user_id = kAqing;
    const auto markAfter = [&](nlohmann::json arguments)
    {
        arguments["slot"] = "note";
        arguments["index"] = 1;
        arguments["value"] = "爱钓鱼";
        action.execute(arguments, speaking);
        EXPECT_EQ(harness.cards.load(kAqing).notes[0].text, "爱钓鱼");
        return firstNoteMark(harness);
    };
    EXPECT_EQ(markAfter({{"others_may_know", true}}), OthersMayKnow::Yes);
    EXPECT_EQ(markAfter({{"others_may_know", false}}), OthersMayKnow::No);
    EXPECT_EQ(markAfter({{"others_may_know", "也许"}}), OthersMayKnow::No);
    EXPECT_EQ(markAfter({{"others_may_know", true}}), OthersMayKnow::Yes);
    EXPECT_EQ(markAfter(nlohmann::json::object()), OthersMayKnow::No);
}
