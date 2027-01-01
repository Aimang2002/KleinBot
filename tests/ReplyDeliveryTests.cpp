// 她回复之后：发出去几条、发到哪、谁引用原消息、谁带回执的关联键，执行记录与群缓冲留下什么；还有命令与正在输入。
// 每条写成一行“发到哪｜内容｜引用｜关联键”，整份比较

#include <gtest/gtest.h>

#include "ReplyTurnFixture.h"

namespace
{
using namespace reply_turn;

Wiring recordingWiring(Mode mode)
{
    Wiring wiring = withMode(mode);
    wiring.affect = true;
    return wiring;
}

// 她这一轮调用一个工具，它发出这几样；words 是随后的文字，空 = 不发文字
void sendsThings(ReplyWorld &world, const std::vector<OutboundMessage> &things, const std::string &words,
                 const std::string &tool = "send")
{
    ToolResult result;
    result.outbound_messages = things;
    result.terminal = true;
    result.model_content = words.empty() ? "发好了" : words;
    result.suppress_text_reply = words.empty();
    world.addTool(tool, result);
    world.chat = [tool](const ChatRequest &) { return callTool(tool, "{}"); };
}
} // namespace

// ---------- 一句话 ----------

TEST(ReplyDeliveryTest, OneSentenceGoesBackToWhereItWasAsked)
{
    for (const Mode mode : kAllModes)
        for (const bool recording : {false, true})
        {
            SCOPED_TRACE(nameOf(mode) + (recording ? "，记录开着" : "，记录关着"));
            Wiring wiring = withMode(mode);
            wiring.affect = recording;
            ReplyWorld world(wiring);

            world.ask("在吗");
            world.message.handleMessage(privateText(kAsker, "在吗"));

            // 群里没有记录器也要一个键：回执回来时补上她那句的消息编号
            const std::string key = recording ? "执行记录" : "临时键";
            EXPECT_EQ(world.sent(),
                      (Lines{"群 8823｜好｜引用 1，@7｜" + key,
                             "私聊 7｜好｜不引用｜" + std::string(recording ? "执行记录" : "无键")}));
            EXPECT_EQ(world.herLines(), Lines{"好｜" + key}) << "私聊的话不进群缓冲";
        }
}

// 群里去掉首尾空白，私聊原样；中间的空行都留着
TEST(ReplyDeliveryTest, OnlyGroupsTrimTheEdges)
{
    ReplyWorld world;
    world.chat = [](const ChatRequest &) { return answer(" 一\n\n二\n"); };
    world.ask("在吗");
    world.message.handleMessage(privateText(kAsker, "在吗"));
    EXPECT_EQ(world.parts.sender.texts, (Lines{"一\n\n二", " 一\n\n二\n"}));
}

// ---------- 她没有开口 ----------

TEST(ReplyDeliveryTest, ChoosingNotToAnswerSendsNothing)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(recordingWiring(mode));
        world.chat = [](const ChatRequest &) { return answer(" [不回应]\n"); };
        world.ask("在吗");
        EXPECT_EQ(world.sent(), Lines{});
        EXPECT_EQ(world.herLines(), Lines{});
        EXPECT_EQ(world.executions(), Lines{"skipped| [不回应]\n|"});
        EXPECT_EQ(world.engagement.presenceOf(kGroup).answers, 0);
    }
}

// 现状如此：拆分关着时，没发出去的 [不回应] 也写进提问者的会话，下次私聊她会看到自己“说过”这句
TEST(ReplyDeliveryTest, UnsentMarkStaysInTheAskersHistoryUnlessSplit)
{
    for (const Mode mode : kAllModes)
    {
        ReplyWorld world(withMode(mode));
        world.chat = [](const ChatRequest &) { return answer("[不回应]"); };
        world.ask("在吗");
        Lines stored;
        for (const TimestampedMessage &line : world.parts.store.loadAll(kAsker))
            stored.push_back(line.role + "：" + line.content);
        EXPECT_EQ(stored, (mode == Mode::Together ? Lines{"user：在吗", "assistant：[不回应]"} : Lines{})) << nameOf(mode);
    }
}

// 这个记号只在群里管用
TEST(ReplyDeliveryTest, TheMarkMeansNothingInPrivate)
{
    ReplyWorld world(recordingWiring(Mode::Together));
    world.chat = [](const ChatRequest &) { return answer("[不回应]"); };
    world.message.handleMessage(privateText(kAsker, "在吗"));
    EXPECT_EQ(world.sent(), Lines{"私聊 7｜[不回应]｜不引用｜执行记录"});
    EXPECT_EQ(world.executions(), Lines{"queued|[不回应]|"});
}

// 现状如此：群里只回了空白时什么都没发，却记成等回执（回执永远不会来），也算应答过一次
TEST(ReplyDeliveryTest, BlankReplyInAGroupIsRecordedAsIfItWereSent)
{
    ReplyWorld world(recordingWiring(Mode::Together));
    world.chat = [](const ChatRequest &) { return answer("  "); };
    world.ask("在吗");
    EXPECT_EQ(world.sent(), Lines{});
    EXPECT_EQ(world.executions(), Lines{"queued|  |"});
    EXPECT_EQ(world.engagement.presenceOf(kGroup).answers, 1);
}

// ---------- 工具发的东西 ----------

// 只有工具发的：第一条引用、带键
TEST(ReplyDeliveryTest, WithoutWordsTheFirstThingQuotesAndCarriesTheKey)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(recordingWiring(mode));
        sendsThings(world, {picture("a.png"), picture("b.png")}, "");
        world.ask("发两张图");
        EXPECT_EQ(world.sent(), (Lines{"群 8823｜图片 a.png｜引用 1，@7｜执行记录", "群 8823｜图片 b.png｜不引用｜无键"}));
        EXPECT_EQ(world.herLines(), (Lines{"[图片]｜执行记录", "[图片]｜无键"}));
        EXPECT_EQ(world.executions(), Lines{"queued||"});
    }
}

// 还有文字：工具发的先走，第一条引用；键留给文字
TEST(ReplyDeliveryTest, WithWordsTheKeyGoesToTheWords)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(recordingWiring(mode));
        sendsThings(world, {picture("a.png"), picture("b.png")}, "就这两张");
        world.ask("发两张图");
        EXPECT_EQ(world.sent(), (Lines{"群 8823｜图片 a.png｜引用 1，@7｜无键", "群 8823｜图片 b.png｜不引用｜无键",
                                       "群 8823｜就这两张｜不引用｜执行记录"}));
        EXPECT_EQ(world.executions(), Lines{"queued|就这两张|"});
        EXPECT_EQ(world.engagement.presenceOf(kGroup).answers, 1) << "发了三条，只算应答一次";
    }
}

TEST(ReplyDeliveryTest, PrivateThingsKeepTheSameOrderAndKey)
{
    ReplyWorld world(recordingWiring(Mode::Together));
    sendsThings(world, {picture("a.png")}, "就这张");
    world.message.handleMessage(privateText(kAsker, "发张图"));
    EXPECT_EQ(world.sent(), (Lines{"私聊 7｜图片 a.png｜不引用｜无键", "私聊 7｜就这张｜不引用｜执行记录"}));
    EXPECT_EQ(world.engagement.presenceOf(kGroup).answers, 0);
}

// 图已经发了才出错：提示照给，不再引用；这一轮她确实发过东西，所以不是“跳过”
TEST(ReplyDeliveryTest, ErrorAfterAPictureDoesNotQuoteAgain)
{
    ReplyWorld world(recordingWiring(Mode::Together));
    ToolResult pictureWithoutWords;
    pictureWithoutWords.outbound_messages = {picture("a.png")};
    pictureWithoutWords.terminal = true;
    world.addTool("send", pictureWithoutWords);
    world.chat = [](const ChatRequest &) { return callTool("send", "{}"); };
    world.ask("发张图");
    EXPECT_EQ(world.sent(), (Lines{"群 8823｜图片 a.png｜引用 1，@7｜执行记录",
                                   "群 8823｜系统提示：模型无返回内容！｜不引用｜无键"}));
    EXPECT_EQ(world.herLines(), Lines{"[图片]｜执行记录"});
    EXPECT_EQ(world.executions(), Lines{"queued||program_error"});
}

// 工具给会话留的注记只进历史，跟在那句话后面；发出去的没有它
TEST(ReplyDeliveryTest, NotesFromToolsStayInTheHistoryOnly)
{
    ReplyWorld world;
    ToolResult drawn;
    drawn.outbound_messages = {picture("a.png")};
    drawn.terminal = true;
    drawn.model_content = "画好了";
    drawn.context_content = "[图在这里]";
    world.addTool("draw", drawn);
    world.chat = [](const ChatRequest &) { return callTool("draw", "{}"); };
    world.message.handleMessage(privateText(kAsker, "画一张"));
    EXPECT_EQ(world.parts.sender.texts, Lines{"画好了"});
    EXPECT_EQ(world.parts.store.loadAll(kAsker).at(1).content, "画好了\n[图在这里]");
}

// 一直要工具：五轮之后只说一句“别再调了”，工具表不动（动了前缀缓存就作废），她照着已有的回答
TEST(ReplyDeliveryTest, AfterTooManyToolRoundsSheAnswersWithWhatSheHas)
{
    ReplyWorld world;
    ToolResult found;
    found.model_content = "查到一点";
    world.addTool("look", found);
    const std::string wrapUp = "[系统注] 工具调用轮次已达上限，不得再调用任何工具。"
                               "必须基于对话中已有的工具证据直接回答用户最初的问题，"
                               "证据不足时明确说明具体缺了什么，不要请用户重试。";
    world.chat = [wrapUp](const ChatRequest &request)
    { return request.history.back().content == wrapUp ? answer("只查到这些") : callTool("look", "{}"); };
    world.message.handleMessage(privateText(kAsker, "查一下"));

    EXPECT_EQ(world.parts.sender.texts, Lines{"只查到这些"});
    ASSERT_EQ(world.seen.chats.size(), 7U) << "第一次、五轮之后各一次、收尾一次";
    EXPECT_EQ(world.seen.chats.back().tools, world.seen.chats.front().tools);
    EXPECT_EQ(world.seen.chats.front().usage_label, "私聊回复");
    for (std::size_t index = 1; index < world.seen.chats.size(); ++index)
        EXPECT_EQ(world.seen.chats[index].usage_label, "私聊回复后续") << index;
}

// ---------- 太长与没说完 ----------

// 只有第一段引用；每段的键都认得出是同一轮。段与段之间真的会停半秒，所以各只切两段
TEST(ReplyDeliveryTest, LongReplyIsCutAndEveryPartIsTraceable)
{
    ReplyWorld inGroup(recordingWiring(Mode::Together));
    inGroup.chat = [](const ChatRequest &) { return answer(std::string(5000, 'a') + "b"); };
    inGroup.ask("讲个故事");
    const std::string first(5000, 'a');
    EXPECT_EQ(inGroup.sent(), (Lines{"群 8823｜" + first + "｜引用 1，@7｜执行记录", "群 8823｜b｜不引用｜执行记录#1"}));
    EXPECT_EQ(inGroup.herLines(), (Lines{first + "｜执行记录", "b｜执行记录#1"}));
    EXPECT_EQ(inGroup.engagement.presenceOf(kGroup).answers, 1);

    ReplyWorld privately; // 记录关着：没有键，后面几段也不编一个
    privately.chat = [](const ChatRequest &) { return answer(std::string(4096, 'a') + "b"); };
    privately.message.handleMessage(privateText(kAsker, "讲个故事"));
    EXPECT_EQ(privately.sent(), (Lines{"私聊 7｜" + std::string(4096, 'a') + "｜不引用｜无键", "私聊 7｜b｜不引用｜无键"}));
}

TEST(ReplyDeliveryTest, NoticeIsASeparateLineWithoutQuoteOrKey)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(recordingWiring(mode));
        world.chat = [](const ChatRequest &)
        {
            ChatResponse cut = answer("说到一半");
            cut.finish_reason = "length";
            return cut;
        };
        world.ask("讲个故事");
        EXPECT_EQ(world.sent(), (Lines{"群 8823｜说到一半｜引用 1，@7｜执行记录",
                                       "群 8823｜系统提示：模型已超出最大长度限制，回答可能不全。｜不引用｜无键"}));
        EXPECT_EQ(world.herLines(), Lines{"说到一半｜执行记录"});
    }
}

// ---------- 用到了哪些记忆 ----------

// 回复前带上的与她自己查到的分开记
TEST(ReplyDeliveryTest, GroupRecordListsEverythingSheWasGiven)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        Wiring wiring = recordingWiring(mode);
        wiring.cards = true;
        ReplyWorld world(wiring);
        world.teach("接话前先看清是谁在说");
        ASSERT_TRUE(world.groupCards.cards.write(kGroup, "常聊", "钓鱼").ok);
        ASSERT_TRUE(world.cards.write(kAsker, "note", "爱爬山", 0, {0, true, kHere, OthersMayKnow::Yes}).ok);
        const std::int64_t row = world.parts.store.append(kAsker, "user", "我的猫叫花生", world.now - 86400, kHere);
        ToolResult found;
        found.model_content = "查到了";
        found.recalled.memories = {42};
        world.addTool("look", found);
        world.chat = [](const ChatRequest &request)
        { return request.history.back().role == "tool" ? answer("叫花生") : callTool("look", "{}"); };

        world.ask("我以前说过我的猫叫什么吗");

        const nlohmann::json expected = {
            {"before", {{"knowledge", {1}}, {"group_cards", {kGroup}}, {"person_cards", {kAsker}}, {"conversations", {row}}}},
            {"tools", {{"memories", {42}}}}};
        EXPECT_EQ(world.recalled(), expected) << world.recalled().dump();
    }
}

TEST(ReplyDeliveryTest, PrivateRecordListsTheirOwnCard)
{
    Wiring wiring = recordingWiring(Mode::Together);
    wiring.cards = true;
    ReplyWorld world(wiring);
    world.message.handleMessage(privateText(kAsker, "在吗"));
    const nlohmann::json expected = {{"before", {{"person_cards", {kAsker}}}}};
    EXPECT_EQ(world.recalled(), expected) << world.recalled().dump();
}

TEST(ReplyDeliveryTest, NothingUsedIsRecordedAsEmpty)
{
    ReplyWorld world(recordingWiring(Mode::Together));
    world.message.handleMessage(privateText(kAsker, "在吗"));
    EXPECT_EQ(world.recalled(), nlohmann::json::object());
}

// 拆分打开后群里的一轮由这里送去提取：有文字就只算文字；没有文字时，语音取原话、图只留标签
TEST(ReplyDeliveryTest, WhatSheSaidInAGroupIsHandedToMemory)
{
    const std::vector<OutboundMessage> things{picture("a.png"), VoiceMessage{"a.wav", "晚安啦"}, TextMessage{"明天见"}};
    ReplyWorld world(withMode(Mode::Split));
    MemoryOptions memory = *world.parts.liveMemory.get();
    memory.enabled = true;
    memory.batchTurns = 1; // 一轮就提取
    world.parts.liveMemory.set(memory);

    sendsThings(world, things, "");
    world.ask("说晚安");
    ASSERT_TRUE(waitUntil([&] { return world.seen.extractionInputs().size() == 1; }));
    const std::string withoutWords = world.seen.extractionInputs()[0];
    EXPECT_TRUE(contains(withoutWords, R"("assistant":"[图片]\n晚安啦\n明天见")")) << withoutWords;

    sendsThings(world, things, "都发了", "send_and_say");
    world.ask("再说一次");
    ASSERT_TRUE(waitUntil([&] { return world.seen.extractionInputs().size() == 2; }));
    const std::string withWords = world.seen.extractionInputs()[1];
    EXPECT_TRUE(contains(withWords, R"("assistant":"都发了")")) << withWords;
}

// ---------- 群里的跟进 ----------

TEST(ReplyDeliveryTest, BeingAskedStartsFollowingTheTopic)
{
    for (const Mode mode : kAllModes)
    {
        ReplyWorld world(withMode(mode));
        world.ask("周末去水库吗");
        const auto session = world.engagement.sessionOf(kGroup);
        ASSERT_TRUE(session.has_value()) << nameOf(mode);
        EXPECT_EQ(session->topicLine, "周末去水库吗");
        EXPECT_EQ(session->lastSpeakTs, world.now) << "她答过了，追问窗口从这时算";
    }
}

// ---------- 命令 ----------

// 命令的确认不是她在说话：不进群缓冲、不开始跟进、不写决策、不带键
TEST(ReplyDeliveryTest, CommandReplyIsNotHerWords)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(recordingWiring(mode));
        int ran = 0;
        world.parts.commands.registryCommand(std::make_unique<FixedCommand>("#看图", picture("a.png"), false, ran));

        world.message.handleMessage(world.at("#看图"));
        world.message.handleMessage(privateText(kAsker, "#看图"));

        EXPECT_EQ(ran, 2);
        EXPECT_EQ(world.sent(), (Lines{"群 8823｜图片 a.png｜引用 1，@7｜无键", "私聊 7｜图片 a.png｜不引用｜无键"}));
        EXPECT_EQ(world.events, (Lines{"发出", "发出"})) << "不请求模型，也不显示正在输入";
        EXPECT_EQ(world.herLines(), Lines{});
        EXPECT_EQ(world.decisions(), Lines{});
        EXPECT_FALSE(world.engagement.sessionOf(kGroup).has_value());
        EXPECT_TRUE(world.parts.store.loadAll(kAsker).empty());
    }
}

// 动自己对话的命令：拆分打开后在群里不执行，说明去哪发；私聊照常执行
TEST(ReplyDeliveryTest, OwnConversationCommandIsRefusedInGroupsWhenSplit)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        const bool runsInGroup = mode == Mode::Together;
        ReplyWorld world(withMode(mode));
        int ran = 0;
        world.parts.commands.registryCommand(
            std::make_unique<FixedCommand>("#忘掉", TextMessage{"忘掉了"}, true, ran));

        world.message.handleMessage(world.at("#忘掉"));
        EXPECT_EQ(ran, runsInGroup ? 1 : 0);
        world.message.handleMessage(privateText(kAsker, "#忘掉"));

        EXPECT_EQ(ran, runsInGroup ? 2 : 1);
        const std::string refusal = "这条命令动的是你和我的私聊，在群里不执行。私聊我再发一次就行。";
        EXPECT_EQ(world.sent(), (Lines{"群 8823｜" + (runsInGroup ? "忘掉了" : refusal) + "｜引用 1，@7｜无键",
                                       "私聊 7｜忘掉了｜不引用｜无键"}));
        EXPECT_EQ(world.herLines(), Lines{});
    }
}

// ---------- 正在输入 ----------

TEST(ReplyDeliveryTest, TypingIsShownOnlyInPrivateAndBeforeAskingTheModel)
{
    for (const Mode mode : kAllModes)
    {
        SCOPED_TRACE(nameOf(mode));
        ReplyWorld world(withMode(mode));
        world.message.handleMessage(privateText(kAsker, "在吗"));
        world.ask("在吗");
        EXPECT_EQ(world.events, (Lines{"正在输入→7", "请求模型", "发出", "请求模型", "发出"}));
    }
}
