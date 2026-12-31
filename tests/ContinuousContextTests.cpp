#include <gtest/gtest.h>

// 只往后接的上下文（ADR-056）：后一轮以前一轮开头、什么时候重开、摘要、忘掉、并发

#include "Application/ContinuousContext.h"

#include <algorithm>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
constexpr std::int64_t kStart = 1'000'000;

ContextLine line(std::int64_t seq, std::int64_t at = kStart)
{
    return {seq, at, "第" + std::to_string(seq) + "行。", 0, {}};
}

std::vector<ContextLine> linesUpTo(std::int64_t last, std::int64_t at = kStart)
{
    std::vector<ContextLine> lines;
    for (std::int64_t seq = 1; seq <= last; ++seq)
        lines.push_back(line(seq, at));
    return lines;
}

ContextTurn turnOf(std::vector<ContextLine> lines, std::int64_t now = kStart)
{
    ContextTurn turn;
    turn.lines = std::move(lines);
    turn.moment = "此刻" + std::to_string(now);
    turn.ask = "接不接？";
    turn.now = now;
    return turn;
}

bool always(const ContextFact &) { return true; }

std::string noSummary(const std::string &, const std::string &)
{
    ADD_FAILURE() << "不该做摘要";
    return {};
}

std::string textOf(const ContextRequest &request)
{
    std::string text;
    for (const ChatMessage &message : request.messages)
        text += message.content + "\n";
    return text;
}

std::size_t countOf(const std::string &text, const std::string &piece)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(piece); at != std::string::npos; at = text.find(piece, at + piece.size()))
        ++count;
    return count;
}

bool startsWith(const ContextRequest &later, const ContextRequest &earlier)
{
    return earlier.messages.size() <= later.messages.size() &&
           std::equal(earlier.messages.begin(), earlier.messages.end(), later.messages.begin(),
                      [](const ChatMessage &a, const ChatMessage &b)
                      { return a.role == b.role && a.content == b.content; });
}

struct Fixture
{
    explicit Fixture(ContextLimits limits = {}) : context({"摘要：", "原文：", "接着："}, limits) {}

    ContextRequest add(const ContextTurn &turn, const ContinuousContext::StillTrue &stillTrue = always,
                       const ContinuousContext::Summarise &summarise = noSummary)
    {
        std::optional<ContextRequest> request = context.append(context.mark(), turn, stillTrue, summarise);
        EXPECT_TRUE(request.has_value());
        return request.value_or(ContextRequest{});
    }

    ContinuousContext context;
};

std::vector<ContextNote> notesOf(const std::string &text, std::int64_t at = kStart)
{
    return {{at, text}};
}

// 一行 3 到 4 个 token：太长时最多留六七行
ContextLimits smallLimits()
{
    ContextLimits limits;
    limits.highWater = 60;
    limits.lowWater = 20;
    return limits;
}
} // namespace

TEST(ContinuousContextTest, EachRequestStartsWithThePreviousOne)
{
    Fixture fixture;
    const ContextRequest first = fixture.add(turnOf(linesUpTo(2)));
    const ContextRequest second = fixture.add(turnOf(linesUpTo(3), kStart + 60));
    const ContextRequest third = fixture.add(turnOf(linesUpTo(3), kStart + 120)); // 没有新的行
    EXPECT_EQ(first.messages.front().content, "原文：\n第1行。\n第2行。\n此刻1000000接不接？");
    EXPECT_EQ(second.messages.back().content, "接着：\n第3行。\n此刻1000060接不接？");
    EXPECT_EQ(third.messages.back().content, "此刻1000120接不接？");
    EXPECT_TRUE(startsWith(second, first));
    EXPECT_TRUE(startsWith(third, second));
    EXPECT_FALSE(first.openedBecause.empty());
    EXPECT_TRUE(second.openedBecause.empty());
    EXPECT_EQ(third.seqs, (std::vector<std::int64_t>{1, 2, 3}));
}

TEST(ContinuousContextTest, OpensWithRecentLinesThenTakesEveryNewOne)
{
    Fixture fixture;
    const ContextRequest first = fixture.add(turnOf(linesUpTo(50)));
    EXPECT_EQ(first.seqs.size(), 30u);
    EXPECT_EQ(first.seqs.front(), 21);
    const ContextRequest second = fixture.add(turnOf(linesUpTo(120), kStart + 60));
    EXPECT_EQ(second.seqs.size(), 100u) << "两轮之间来了 70 条，一条都不漏";
    for (std::int64_t seq = 21; seq <= 120; ++seq)
        EXPECT_EQ(countOf(textOf(second), "第" + std::to_string(seq) + "行。"), 1u) << seq;
}

TEST(ContinuousContextTest, LastingFactsAreWrittenOnceAndLatestWinsOnesWhenTheyChange)
{
    Fixture fixture;
    ContextTurn turn = turnOf(linesUpTo(1));
    turn.facts = {{"[甲]", "a", "甲一"}, {"[甲]", "b", "甲二"}, {"", "mood", "困", true}, {"", "chance", "又有了", true, true}};
    const ContextRequest first = fixture.add(turn);
    EXPECT_NE(textOf(first).find("[甲]\n甲一\n甲二\n困\n"), std::string::npos);
    EXPECT_EQ(textOf(first).find("又有了"), std::string::npos) << "一开始就是这样，不用写";

    turn.facts = {{"[甲]", "a", "甲一"}, {"[甲]", "c", "甲三"}, {"", "mood", "精神", true}, {"", "chance", "用掉了", true}};
    const ContextRequest second = fixture.add(turn);
    EXPECT_TRUE(startsWith(second, first));
    EXPECT_EQ(second.messages.back().content, "[甲]\n甲三\n精神\n用掉了\n此刻1000000接不接？");

    turn.facts = {{"", "mood", "精神", true}, {"", "chance", "又有了", true, true}};
    const ContextRequest third = fixture.add(turn);
    EXPECT_EQ(third.messages.back().content, "又有了\n此刻1000000接不接？");
    EXPECT_EQ(third.factKeys, (std::vector<std::string>{"a", "b", "mood", "c", "chance"}));
}

TEST(ContinuousContextTest, ReopensWhenAnEarlierFactNoLongerHoldsEvenIfItIsNotInThisTurn)
{
    Fixture fixture;
    ContextTurn turn = turnOf(linesUpTo(40));
    turn.facts = {{"", "a", "旧说法"}, {"", "b", "仍然成立"}};
    fixture.add(turn);
    ContextTurn next = turnOf(linesUpTo(80), kStart + 60);
    next.facts = {{"", "b", "仍然成立"}};
    const ContextRequest reopened = fixture.add(next, [](const ContextFact &fact) { return fact.key != "a"; });
    EXPECT_EQ(reopened.messages.size(), 1u);
    EXPECT_EQ(textOf(reopened).find("旧说法"), std::string::npos);
    EXPECT_NE(textOf(reopened).find("仍然成立"), std::string::npos);
    EXPECT_EQ(reopened.seqs.size(), 70u) << "重开不丢已经接过的行";
}

TEST(ContinuousContextTest, StartsOverAfterALongPause)
{
    Fixture fixture;
    fixture.add(turnOf(linesUpTo(40)));
    const ContextRequest kept = fixture.add(turnOf(linesUpTo(41), kStart + 1799));
    EXPECT_EQ(kept.messages.size(), 2u);
    const ContextRequest reopened = fixture.add(turnOf(linesUpTo(42), kStart + 1799 + 1800));
    EXPECT_EQ(reopened.messages.size(), 1u);
    EXPECT_EQ(reopened.seqs.size(), 30u);
    EXPECT_EQ(reopened.seqs.back(), 42);
}

TEST(ContinuousContextTest, DropsLinesOlderThanADay)
{
    ContextLimits limits;
    limits.maxIdle = 48 * 60 * 60; // 只看过期，不让“隔得太久”先触发
    Fixture fixture(limits);
    std::vector<ContextLine> lines = {line(1, kStart), line(2, kStart + 100)};
    fixture.add(turnOf(lines));
    const std::int64_t later = kStart + 24 * 60 * 60 + 50;
    const ContextRequest request = fixture.add(turnOf(lines, later));
    EXPECT_EQ(request.messages.size(), 1u);
    EXPECT_EQ(request.seqs, (std::vector<std::int64_t>{2}));
    EXPECT_EQ(textOf(request).find("第1行"), std::string::npos);
}

TEST(ContinuousContextTest, FoldsTheOldestLinesWhenTooLongAndLosesNone)
{
    Fixture fixture(smallLimits());
    std::string folded;
    const auto summarise = [&folded](const std::string &old, const std::string &text)
    {
        folded += text;
        return old + "摘";
    };
    ContextRequest last;
    for (std::int64_t seq = 1; seq <= 40; ++seq)
    {
        last = fixture.add(turnOf(linesUpTo(seq), kStart + seq), always, summarise);
        for (std::int64_t known = 1; known <= seq; ++known)
        {
            const std::string piece = "第" + std::to_string(known) + "行。";
            ASSERT_EQ(countOf(folded, piece) + countOf(textOf(last), piece), 1u) << seq << " / " << known;
        }
    }
    EXPECT_FALSE(folded.empty());
    EXPECT_NE(textOf(last).find("摘要：\n" + last.digest), std::string::npos);
}

TEST(ContinuousContextTest, KeepsAppendingWhenTheSummaryFailsUntilHalfAsLongAgain)
{
    Fixture fixture(smallLimits());
    const auto fails = [](const std::string &, const std::string &) { return std::string(); };
    ContextRequest previous = fixture.add(turnOf(linesUpTo(1)), always, fails);
    std::size_t longest = 0;
    bool dropped = false;
    for (std::int64_t seq = 2; seq <= 30 && !dropped; ++seq)
    {
        ContextTurn turn = turnOf(linesUpTo(seq), kStart + seq);
        turn.moment.clear();
        turn.ask.clear();
        const ContextRequest request = fixture.add(turn, always, fails);
        dropped = !startsWith(request, previous);
        if (!dropped)
            longest = request.seqs.size();
        else
            EXPECT_LE(request.seqs.size(), 8u);
        previous = request;
    }
    EXPECT_TRUE(dropped) << "一直没做成，长到 1.5 倍就丢掉旧的一段";
    EXPECT_GT(longest, 11u) << "刚过高水位时不能就丢";
}

TEST(ContinuousContextTest, ASummaryThatThrowsCountsAsFailedAndIsTriedAgain)
{
    Fixture fixture(smallLimits());
    int tries = 0;
    const auto throws = [&tries](const std::string &, const std::string &) -> std::string
    {
        ++tries;
        throw std::runtime_error("坏了");
    };
    fixture.add(turnOf(linesUpTo(20)), always, throws);
    fixture.add(turnOf(linesUpTo(20)), always, throws);
    EXPECT_EQ(tries, 2);
}

TEST(ContinuousContextTest, ReopensWithoutASummaryWhenTheLengthIsNotFromLines)
{
    Fixture fixture(smallLimits());
    ContextRequest request;
    for (int index = 0; index < 20; ++index)
        request = fixture.add(turnOf(linesUpTo(2), kStart + index));
    EXPECT_LT(request.messages.size(), 20u);
    EXPECT_EQ(request.seqs.size(), 2u);
}

TEST(ContinuousContextTest, AnotherTurnDuringTheSummaryLosesNothing)
{
    Fixture fixture(smallLimits());
    fixture.add(turnOf(linesUpTo(5)));
    ContextRequest during;
    const auto summarise = [&](const std::string &, const std::string &)
    {
        during = fixture.add(turnOf(linesUpTo(17), kStart + 2)); // 摘要在锁外：别的轮次照常接，也不再做一次
        return std::string("摘");
    };
    const ContextRequest after = fixture.add(turnOf(linesUpTo(16), kStart + 1), always, summarise);
    EXPECT_EQ(during.seqs.size(), 17u);
    EXPECT_EQ(after.digest, "摘");
    EXPECT_EQ(after.seqs.back(), 17);
    const ContextRequest next = fixture.add(turnOf(linesUpTo(18), kStart + 3));
    EXPECT_TRUE(startsWith(next, after));
}

TEST(ContinuousContextTest, ForgettingRejectsMaterialReadBeforeIt)
{
    Fixture fixture;
    fixture.add(turnOf(linesUpTo(3)));
    const ContinuousContext::Mark mark = fixture.context.mark();
    fixture.context.forget();
    EXPECT_FALSE(fixture.context.append(mark, turnOf(linesUpTo(4)), always, noSummary).has_value());
    const ContextRequest request = fixture.add(turnOf({line(5)}));
    EXPECT_EQ(request.seqs, (std::vector<std::int64_t>{5})) << "被拒的那份一行都没留下";
}

TEST(ContinuousContextTest, ForgettingDuringTheSummaryDiscardsIt)
{
    Fixture fixture(smallLimits());
    const auto summarise = [&fixture](const std::string &, const std::string &)
    {
        fixture.context.forget();
        return std::string("旧内容的摘要");
    };
    EXPECT_FALSE(fixture.context.append(fixture.context.mark(), turnOf(linesUpTo(20)), always, summarise).has_value());
    const ContextRequest request = fixture.add(turnOf({line(21)}));
    EXPECT_TRUE(request.digest.empty());
    EXPECT_EQ(textOf(request).find("旧内容"), std::string::npos);
}

TEST(ContinuousContextTest, AmendsALineUnderstoodLaterInsteadOfReopening)
{
    Fixture fixture;
    const ContextRequest first = fixture.add(turnOf({{1, kStart, "[图]", 0, ""}}));
    const ContextTurn understood = turnOf({{1, kStart, "[图 | 一只猫]", 1, "（前面的图：一只猫）"}});
    const ContextRequest second = fixture.add(understood);
    EXPECT_TRUE(startsWith(second, first));
    EXPECT_EQ(countOf(textOf(second), "一只猫"), 1u);
    // 手里还是旧快照的一轮：不会改回去；再来一轮也不重复补
    fixture.add(turnOf({{1, kStart, "[图]", 0, ""}}));
    EXPECT_EQ(countOf(textOf(fixture.add(understood)), "一只猫"), 1u);

    ContextTurn changed = understood;
    changed.facts = {{"", "a", "资料"}};
    fixture.add(changed);
    const ContextRequest reopened = fixture.add(understood, [](const ContextFact &) { return false; });
    EXPECT_NE(textOf(reopened).find("[图 | 一只猫]"), std::string::npos);
    EXPECT_EQ(countOf(textOf(reopened), "一只猫"), 1u) << "重开时用改过的行，不用再补";
}

TEST(ContinuousContextTest, ALineUnderstoodInTheTurnThatFoldsItKeepsItsMeaning)
{
    Fixture fixture(smallLimits());
    fixture.add(turnOf({{1, kStart, "[图]", 0, ""}}));
    std::vector<ContextLine> lines = linesUpTo(20);
    lines.front() = {1, kStart, "[图 | 一只猫]", 1, "（前面的图：一只猫）"};
    std::string folded;
    fixture.add(turnOf(lines), always,
                [&folded](const std::string &, const std::string &text)
                {
                    folded = text;
                    return std::string("摘");
                });
    EXPECT_NE(folded.find("[图 | 一只猫]"), std::string::npos) << "这一行并进摘要之后就没有原文可补了";
}

TEST(ContinuousContextTest, ConcurrentTurnsNeitherLoseNorRepeatLines)
{
    Fixture fixture;
    fixture.add(turnOf(linesUpTo(1)));
    constexpr int kThreads = 4;
    constexpr int kTurns = 25;
    std::vector<std::vector<ContextRequest>> requests(kThreads);
    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index)
        threads.emplace_back(
            [&, index]
            {
                for (int turn = 0; turn < kTurns; ++turn)
                    requests[index].push_back(fixture.add(turnOf(linesUpTo(2 + turn * kThreads + index))));
            });
    for (std::thread &thread : threads)
        thread.join();

    std::vector<ContextRequest> all;
    for (const std::vector<ContextRequest> &own : requests)
        all.insert(all.end(), own.begin(), own.end());
    std::sort(all.begin(), all.end(), [](const ContextRequest &a, const ContextRequest &b)
              { return a.messages.size() < b.messages.size(); });
    for (std::size_t index = 1; index < all.size(); ++index)
    {
        EXPECT_EQ(all[index].messages.size(), all[index - 1].messages.size() + 1);
        EXPECT_TRUE(startsWith(all[index], all[index - 1]));
    }
    const std::string text = textOf(all.back());
    for (std::int64_t seq = 1; seq < 2 + kThreads * kTurns; ++seq)
        EXPECT_EQ(countOf(text, "第" + std::to_string(seq) + "行。"), 1u) << seq;
}

TEST(ContinuousContextTest, NotesGoBetweenWhatTheTurnSawAndWhatCameAfter)
{
    Fixture fixture;
    const ContextRequest first = fixture.add(turnOf(linesUpTo(2)));
    EXPECT_EQ(first.upToSeq, 2);
    fixture.context.addNotes(fixture.context.mark(), first.upToSeq, {{kStart, "说明甲"}, {kStart, "说明乙"}}, kStart);
    const ContextRequest second = fixture.add(turnOf(linesUpTo(3)));
    EXPECT_TRUE(startsWith(second, first));
    EXPECT_EQ(second.messages.back().content, "说明甲\n说明乙\n接着：\n第3行。\n此刻1000000接不接？");
    EXPECT_EQ(second.seqs, (std::vector<std::int64_t>{1, 2, 3}));
    const ContextRequest third = fixture.add(turnOf(linesUpTo(3)));
    EXPECT_TRUE(startsWith(third, second));
    EXPECT_EQ(countOf(textOf(third), "说明甲"), 1u);

    // 重开时位置不变；没有新的行时也写得进去
    ContextTurn withFact = turnOf(linesUpTo(3));
    withFact.facts = {{"", "a", "资料"}};
    fixture.add(withFact);
    const ContextRequest reopened = fixture.add(turnOf(linesUpTo(3)), [](const ContextFact &) { return false; });
    EXPECT_EQ(reopened.messages.front().content,
              "原文：\n第1行。\n第2行。\n说明甲\n说明乙\n第3行。\n此刻1000000接不接？");
    fixture.context.addNotes(fixture.context.mark(), reopened.upToSeq, notesOf("说明丙"), kStart);
    EXPECT_EQ(fixture.add(turnOf(linesUpTo(3))).messages.back().content, "说明丙\n此刻1000000接不接？");
}

TEST(ContinuousContextTest, ALateNoteStillGoesWhereItsTurnWas)
{
    Fixture fixture;
    const ContextRequest first = fixture.add(turnOf(linesUpTo(2)));
    fixture.add(turnOf(linesUpTo(4))); // 前一轮还没做完，后一轮已经接上了
    fixture.context.addNotes(fixture.context.mark(), first.upToSeq, notesOf("说明"), kStart);
    ContextTurn withFact = turnOf(linesUpTo(5));
    withFact.facts = {{"", "a", "资料"}};
    EXPECT_EQ(countOf(textOf(fixture.add(withFact)), "说明"), 1u);
    const ContextRequest reopened = fixture.add(turnOf(linesUpTo(5)), [](const ContextFact &) { return false; });
    EXPECT_NE(textOf(reopened).find("第2行。\n说明\n第3行。"), std::string::npos);
}

TEST(ContinuousContextTest, NotesAreFoldedWithTheLinesAroundThem)
{
    Fixture fixture(smallLimits());
    std::string folded;
    const auto summarise = [&folded](const std::string &, const std::string &text)
    {
        folded += text;
        return std::string("摘");
    };
    ContextRequest last;
    for (std::int64_t seq = 1; seq <= 30; ++seq)
    {
        last = fixture.add(turnOf(linesUpTo(seq), kStart + seq), always, summarise);
        for (std::int64_t known = 1; known < seq; ++known)
        {
            const std::string piece = "说明" + std::to_string(known) + "。";
            ASSERT_EQ(countOf(folded, piece) + countOf(textOf(last), piece), 1u) << seq << " / " << known;
        }
        fixture.context.addNotes(fixture.context.mark(), last.upToSeq, notesOf("说明" + std::to_string(seq) + "。"),
                                 kStart + seq);
    }
    EXPECT_NE(folded.find("第3行。\n说明3。\n第4行。"), std::string::npos);
}

TEST(ContinuousContextTest, NotesCountTowardsTheLength)
{
    Fixture fixture(smallLimits());
    const ContextRequest first = fixture.add(turnOf(linesUpTo(2)));
    std::string longNote;
    for (int index = 0; index < 60; ++index)
        longNote += "长";
    fixture.context.addNotes(fixture.context.mark(), first.upToSeq, notesOf(longNote), kStart);
    bool folded = false;
    fixture.add(turnOf(linesUpTo(3)), always,
                [&folded](const std::string &, const std::string &)
                {
                    folded = true;
                    return std::string("摘");
                });
    EXPECT_TRUE(folded);
}

TEST(ContinuousContextTest, ANoteAddedDuringTheSummaryIsNotLost)
{
    Fixture fixture(smallLimits());
    const ContextRequest first = fixture.add(turnOf(linesUpTo(3)));
    fixture.context.addNotes(fixture.context.mark(), first.upToSeq, notesOf("早的说明"), kStart);
    std::string folded;
    const auto summarise = [&](const std::string &, const std::string &text)
    {
        folded = text;
        fixture.context.addNotes(fixture.context.mark(), first.upToSeq, notesOf("晚的说明"), kStart);
        return std::string("摘");
    };
    const std::string after = textOf(fixture.add(turnOf(linesUpTo(20)), always, summarise));
    EXPECT_EQ(countOf(folded, "早的说明"), 1u);
    EXPECT_EQ(countOf(after, "早的说明"), 0u);
    EXPECT_EQ(countOf(after, "晚的说明"), 1u);
}

TEST(ContinuousContextTest, NotesAreDroppedWhenForgottenIdleOrADayOld)
{
    Fixture fixture;
    ContextRequest request = fixture.add(turnOf(linesUpTo(2)));
    const ContinuousContext::Mark mark = fixture.context.mark();
    fixture.context.addNotes(mark, request.upToSeq, notesOf("记过的说明"), kStart);
    fixture.context.forget();
    fixture.context.addNotes(mark, request.upToSeq, notesOf("迟到的说明"), kStart);
    request = fixture.add(turnOf({line(3)}));
    EXPECT_EQ(countOf(textOf(request), "说明"), 0u);

    // 隔得太久：记过的清掉，等得太久才来的也不收
    fixture.context.addNotes(fixture.context.mark(), request.upToSeq, notesOf("说明"), kStart);
    fixture.context.addNotes(fixture.context.mark(), request.upToSeq, notesOf("说明"), kStart + 31 * 60);
    request = fixture.add(turnOf({line(4, kStart + 31 * 60)}, kStart + 31 * 60));
    EXPECT_EQ(countOf(textOf(request), "说明"), 0u);

    ContextLimits limits;
    limits.maxIdle = 1'000'000;
    Fixture patient(limits);
    constexpr std::int64_t kDay = 24 * 60 * 60;
    request = patient.add(turnOf({line(1, kStart + 100)}, kStart + 100));
    patient.context.addNotes(patient.context.mark(), 1, {{kStart, "旧消息"}, {kStart + 100, "刚查的"}}, kStart + 100);
    request = patient.add(turnOf({line(1, kStart + 100)}, kStart + kDay));
    EXPECT_EQ(countOf(textOf(request), "旧消息"), 1u);
    request = patient.add(turnOf({line(1, kStart + 100)}, kStart + kDay + 1));
    EXPECT_EQ(countOf(textOf(request), "旧消息"), 0u) << "按内容最早的时刻算，不按查的时刻";
    EXPECT_EQ(countOf(textOf(request), "刚查的"), 1u);
}

TEST(ContinuousContextTest, NotesFromConcurrentTurnsAreAllKeptOnce)
{
    Fixture fixture;
    constexpr int kThreads = 4;
    constexpr int kTurns = 25;
    fixture.add(turnOf(linesUpTo(1)));
    std::vector<std::thread> threads;
    for (int index = 0; index < kThreads; ++index)
        threads.emplace_back(
            [&fixture, index]
            {
                for (int turn = 0; turn < kTurns; ++turn)
                {
                    const int number = turn * kThreads + index;
                    const ContextRequest request = fixture.add(turnOf(linesUpTo(2 + number)));
                    fixture.context.addNotes(fixture.context.mark(), request.upToSeq,
                                             notesOf("说明" + std::to_string(number) + "。"), kStart);
                }
            });
    for (std::thread &thread : threads)
        thread.join();
    const std::string text = textOf(fixture.add(turnOf(linesUpTo(1 + kThreads * kTurns))));
    for (int number = 0; number < kThreads * kTurns; ++number)
        EXPECT_EQ(countOf(text, "说明" + std::to_string(number) + "。"), 1u) << number;
}
