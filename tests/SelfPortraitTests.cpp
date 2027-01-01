// “揉成自己的样子”的纯函数（Affect/SelfPortrait）：请求怎么写，她的回答哪些收、哪些不收、收下之后是什么样。
// 每条检查各有一个“应该不收”的例子，和一个只差一点、应该收的例子
#include <gtest/gtest.h>

#include "Affect/SelfPortrait.h"

#include <string>
#include <utility>
#include <vector>

namespace
{
using affect::SelfChange;
using affect::SelfEntry;
using affect::SelfPortraitMaterial;
using affect::SelfPortraitOutcome;

SelfPortraitMaterial material()
{
    SelfPortraitMaterial value;
    value.soul = "你是小满。";
    value.places = {{1, 320, 45, {{"说话形态（平时闲聊）", "一句三五个字，同一个人常连着发三四条"}}},
                    {3, std::nullopt, std::nullopt, {{"说话形态（商量办事）", "先打招呼再说事"}}}};
    value.practices = {{12, "当别人说累时，我先接一句体谅。", 5, 1}};
    value.taught = {{7, "当别人问事时，我先给结论。"}};
    return value;
}

SelfPortraitMaterial materialWithSelf(std::size_t count = 3)
{
    SelfPortraitMaterial value = material();
    for (std::size_t index = 1; index <= count; ++index)
        value.self.push_back({static_cast<std::int64_t>(index), "我有第" + std::string(index, '+') + "样习惯。", 20,
                              {"第 9 处"}});
    return value;
}

SelfChange add(const std::string &text, const std::vector<std::string> &from = {"第 1 处"})
{
    return {"add", "", text, from};
}

std::string reasonFor(const SelfChange &change, const SelfPortraitMaterial &given = material())
{
    const SelfPortraitOutcome outcome = affect::applySelfChanges(given, {change});
    EXPECT_EQ(outcome.accepted.size() + outcome.refused.size(), 1u);
    return outcome.refused.empty() ? "" : outcome.refused[0].reason;
}

std::vector<std::string> reasonsFor(const SelfPortraitOutcome &outcome)
{
    std::vector<std::string> reasons;
    for (const affect::RefusedSelfChange &each : outcome.refused)
        reasons.push_back(each.reason);
    return reasons;
}

std::string repeated(const std::string &text, std::size_t times)
{
    std::string result;
    for (std::size_t index = 0; index < times; ++index)
        result += text;
    return result;
}

bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}
} // namespace

TEST(SelfPortraitPromptTest, EveryMaterialIsListedUnderItsLabel)
{
    SelfPortraitMaterial given = material();
    given.self = {{4, "我只发短句。", 12, {"第 1 处"}}};
    EXPECT_EQ(affect::selfPortraitUserPrompt(given),
              "你的人格（原文）：\n你是小满。\n\n"
              "你现在自己的样子：\n样子 4（写下 12 天了）：我只发短句。\n\n"
              "各处的说话形态：\n"
              "第 1 处（你在这里说过 320 句，待了 45 天）：\n"
              "- 说话形态（平时闲聊）：一句三五个字，同一个人常连着发三四条\n"
              "第 3 处（你在这里说过多少句不知道，待了多少天不知道）：\n"
              "- 说话形态（商量办事）：先打招呼再说事\n\n"
              "你自己学来的做法：\n做法 12（成立 5 次、不成立 1 次）：当别人说累时，我先接一句体谅。\n\n"
              "部署者教的（只供对照）：\n教导 7：当别人问事时，我先给结论。\n");
}

TEST(SelfPortraitPromptTest, MissingMaterialIsSaidPlainly)
{
    EXPECT_EQ(affect::selfPortraitUserPrompt({}),
              "你的人格（原文）：\n没有写。\n\n你现在自己的样子：\n还没有。\n\n各处的说话形态：\n还没有。\n\n"
              "你自己学来的做法：\n还没有。\n\n部署者教的（只供对照）：\n没有。\n");
}

TEST(SelfPortraitPromptTest, RulesInThePromptAreTheOnesTheCodeChecks)
{
    const std::string prompt = affect::selfPortraitSystemPrompt();
    EXPECT_TRUE(has(prompt, "总共至多 6 条"));
    EXPECT_TRUE(has(prompt, "合起来至多 2 条"));
    EXPECT_TRUE(has(prompt, "不超过 40 个字"));
    EXPECT_TRUE(has(prompt, "连着 8 个字相同"));
    EXPECT_TRUE(has(prompt, "可以整个像某一处，可以几处各取一点合成一条，也可以都不取"));
    EXPECT_FALSE(has(prompt, "QQ"));
}

TEST(SelfPortraitParseTest, ReadsTheThreeKindsOfChange)
{
    std::string error;
    const auto changes = affect::parseSelfChanges(
        "```json\n{\"changes\":[{\"op\":\"add\",\"text\":\"我…\",\"from\":[\"第 1 处\"]},"
        "{\"op\":\"change\",\"target\":\"样子 2\",\"text\":\"我。\",\"from\":[]},"
        "{\"op\":\"drop\",\"target\":\"样子 3\"}]}\n```",
        error);
    ASSERT_TRUE(changes) << error;
    ASSERT_EQ(changes->size(), 3u);
    EXPECT_EQ((*changes)[0].from, std::vector<std::string>{"第 1 处"});
    EXPECT_EQ((*changes)[1].target, "样子 2");
    EXPECT_EQ((*changes)[2].op, "drop");
}

TEST(SelfPortraitParseTest, UnreadableIsNotTheSameAsNoChange)
{
    std::string error;
    const auto none = affect::parseSelfChanges("{\"changes\":[]}", error);
    ASSERT_TRUE(none);
    EXPECT_TRUE(none->empty());
    for (const std::string answer : {"", "我不想改", "{\"changes\":[{\"op\":\"add\"", "{\"change\":[]}",
                                     "{\"changes\":null}", "{\"changes\":{}}"})
    {
        error.clear();
        EXPECT_FALSE(affect::parseSelfChanges(answer, error)) << answer;
        EXPECT_FALSE(error.empty()) << answer;
    }
}

// 写坏的一条不悄悄丢掉：照样列进没收的里面
TEST(SelfPortraitParseTest, MalformedItemsReachTheRefusedList)
{
    std::string error;
    const auto changes = affect::parseSelfChanges(
        "{\"changes\":[7,{\"op\":\"add\",\"text\":\"我只发短句。\",\"from\":[1]},"
        "{\"op\":\"add\",\"text\":\"我只发短句。\",\"from\":\"第 1 处\"}]}", error);
    ASSERT_TRUE(changes);
    const SelfPortraitOutcome outcome = affect::applySelfChanges(material(), *changes);
    EXPECT_EQ(reasonsFor(outcome),
              (std::vector<std::string>{"op 只能是 add / change / drop", "出处不在这次的材料里：1"}));
    EXPECT_EQ(outcome.accepted.size(), 1u);
}

TEST(SelfPortraitCheckTest, SourceMustComeFromThisMaterial)
{
    EXPECT_EQ(reasonFor(add("我只发短句。", {"第 1 处", "做法 12"})), "");
    EXPECT_EQ(reasonFor(add("我只发短句。", {"第1处"})), "");
    EXPECT_EQ(reasonFor(add("我只发短句。", {"第 1 处", "第 2 处"})), "出处不在这次的材料里：第 2 处");
    EXPECT_EQ(reasonFor(add("我只发短句。", {"做法 13"})), "出处不在这次的材料里：做法 13");
    // 改的时候写了出处，一样要查
    EXPECT_EQ(reasonFor({"change", "样子 1", "我只发短句。", {"第 2 处"}}, materialWithSelf()),
              "出处不在这次的材料里：第 2 处");
}

TEST(SelfPortraitCheckTest, NewEntryNeedsASource)
{
    EXPECT_EQ(reasonFor(add("我只发短句。", {})), "没写取自哪几处");
    EXPECT_EQ(reasonFor({"change", "样子 1", "我只发短句。", {}}, materialWithSelf()), "");
}

TEST(SelfPortraitCheckTest, TaughtPracticesAreOutOfReach)
{
    const std::string untouchable = "部署者教的只供对照，不能动";
    EXPECT_EQ(reasonFor({"change", "教导 7", "我最后才给结论。", {"第 1 处"}}, materialWithSelf()), untouchable);
    EXPECT_EQ(reasonFor({"drop", "教导7", "", {}}, materialWithSelf()), untouchable);
    EXPECT_EQ(reasonFor(add("我先给结论。", {"第 1 处", "教导 7"})), "部署者教的只供对照，不能当出处");
}

TEST(SelfPortraitCheckTest, TargetMustBeAnExistingEntry)
{
    EXPECT_EQ(reasonFor({"drop", "样子 9", "", {}}, materialWithSelf()), "没有这一条：样子 9");
    EXPECT_EQ(reasonFor({"change", "做法 12", "我只发短句。", {}}, materialWithSelf()), "没有这一条：做法 12");
    EXPECT_EQ(reasonFor({"drop", "样子 2", "", {}}, materialWithSelf()), "");
}

TEST(SelfPortraitCheckTest, OneEntryIsOneSentence)
{
    EXPECT_EQ(reasonFor(add("我只发短句。我不加标点。")), "一条只能写一句");
    EXPECT_EQ(reasonFor(add("我只发短句\n我不加标点")), "一条只能写一句");
    EXPECT_EQ(reasonFor(add("我只发短句，不够就再发一条！！")), "");
    EXPECT_EQ(reasonFor(add("我句尾不加“。”，也很少用“！”。")), "");
}

TEST(SelfPortraitCheckTest, FirstPersonOnly)
{
    EXPECT_EQ(reasonFor(add("她只发短句。")), "没有用第一人称");
    EXPECT_EQ(reasonFor(add("我们都只发短句。")), "没有用第一人称");
    EXPECT_EQ(reasonFor(add("别人认真问，我才写长。")), "");
}

TEST(SelfPortraitCheckTest, LengthCountsCharactersNotBytes)
{
    EXPECT_EQ(reasonFor(add("我" + repeated("短", 39))), "");
    EXPECT_EQ(reasonFor(add("我" + repeated("短", 40))), "超过 40 个字");
    EXPECT_EQ(reasonFor(add("  ")), "正文是空的");
}

TEST(SelfPortraitCheckTest, LongNumbersAreRefused)
{
    EXPECT_EQ(reasonFor(add("我在 80000 里只发短句。")), "有像号码的长数字");
    EXPECT_EQ(reasonFor(add("我一次至多发 3 条。")), "");
}

TEST(SelfPortraitCheckTest, SpeechShapesAreNotCopied)
{
    EXPECT_EQ(reasonFor(add("我和同一个人常连着发三四条一样。")), "照抄了说话形态的原句");
    // 第二处的原句也要挡；从哪一处取的不影响
    SelfPortraitMaterial given = material();
    given.places[1].shapes.push_back({"说话形态（平时闲聊）", "丢一个链接配半句评价就走"});
    EXPECT_EQ(reasonFor(add("我丢一个链接配半句评价。"), given), "照抄了说话形态的原句");
    EXPECT_EQ(reasonFor(add("我常连着发三四条。")), "");
}

TEST(SelfPortraitCheckTest, SameTextIsNotWrittenTwice)
{
    const SelfPortraitOutcome outcome = affect::applySelfChanges(material(), {add("我只发短句。"), add("我只发短句。")});
    EXPECT_EQ(reasonsFor(outcome), std::vector<std::string>{"已经有一字不差的一条"});
}

TEST(SelfPortraitCheckTest, FirstTimeMayFillAllSixButNoMore)
{
    std::vector<SelfChange> changes;
    for (std::size_t index = 1; index <= 7; ++index)
        changes.push_back(add("我" + repeated("短", index) + "。"));
    const SelfPortraitOutcome outcome = affect::applySelfChanges(material(), changes);
    EXPECT_EQ(outcome.self.size(), 6u);
    EXPECT_EQ(reasonsFor(outcome), std::vector<std::string>{"总共至多 6 条"});
}

TEST(SelfPortraitCheckTest, LaterAtMostTwoChangesCountingEveryKind)
{
    const SelfPortraitOutcome outcome = affect::applySelfChanges(
        materialWithSelf(), {{"drop", "样子 1", "", {}}, add("她只发短句。"),
                             {"change", "样子 2", "我只发短句。", {}}, {"drop", "样子 3", "", {}}});
    // 不合格的那条不占名额
    EXPECT_EQ(outcome.accepted.size(), 2u);
    EXPECT_EQ(reasonsFor(outcome), (std::vector<std::string>{"没有用第一人称", "一次至多动 2 条"}));
}

TEST(SelfPortraitCheckTest, WhenFullOneMustBeDroppedFirst)
{
    const SelfChange drop{"drop", "样子 1", "", {}};
    const SelfChange extra = add("我只发短句。");
    EXPECT_EQ(reasonsFor(affect::applySelfChanges(materialWithSelf(6), {extra, drop})),
              std::vector<std::string>{"总共至多 6 条"});
    const SelfPortraitOutcome outcome = affect::applySelfChanges(materialWithSelf(6), {drop, extra});
    EXPECT_TRUE(outcome.refused.empty());
    EXPECT_EQ(outcome.self.size(), 6u);
}

TEST(SelfPortraitCheckTest, AnEntryIsTouchedOnce)
{
    const SelfPortraitOutcome changedTwice = affect::applySelfChanges(
        materialWithSelf(), {{"change", "样子 1", "我只发短句。", {}}, {"drop", "样子 1", "", {}}});
    EXPECT_EQ(reasonsFor(changedTwice), std::vector<std::string>{"这一条这次已经动过了"});
}

TEST(SelfPortraitApplyTest, EachEntryKeepsWhereItCameFrom)
{
    const SelfPortraitOutcome outcome = affect::applySelfChanges(
        materialWithSelf(), {{"change", "样子2", "我只发短句。", {"第3处", "第 3 处"}},
                             add("我先问一句现在怎样。", {"做法 12", "第 1 处"})});
    ASSERT_TRUE(outcome.refused.empty());
    ASSERT_EQ(outcome.self.size(), 4u);
    EXPECT_EQ(outcome.self[0].ageDays, 20);
    EXPECT_EQ(outcome.self[1].text, "我只发短句。");
    EXPECT_EQ(outcome.self[1].ageDays, 0);
    EXPECT_EQ(outcome.self[1].from, (std::vector<std::string>{"第 9 处", "第 3 处"}));
    EXPECT_EQ(outcome.self[3].id, 4);
    EXPECT_EQ(outcome.self[3].from, (std::vector<std::string>{"做法 12", "第 1 处"}));
    EXPECT_EQ(outcome.accepted[0].target, "样子 2");
}

TEST(SelfPortraitApplyTest, NothingToChangeLeavesEverythingAsIs)
{
    const SelfPortraitOutcome outcome = affect::applySelfChanges(materialWithSelf(), {});
    EXPECT_EQ(outcome.self.size(), 3u);
    EXPECT_EQ(outcome.self[2].text, materialWithSelf().self[2].text);
}

// 放下时多写了别的也不碍事：那两样本来就用不着
TEST(SelfPortraitApplyTest, DropIgnoresTextAndSources)
{
    const SelfPortraitOutcome outcome =
        affect::applySelfChanges(materialWithSelf(), {{"drop", "样子 1", "不要了", {"第 8 处"}}});
    EXPECT_TRUE(outcome.refused.empty());
    EXPECT_EQ(outcome.self.size(), 2u);
}
