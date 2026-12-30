// 会话拆分打开后，群里被 @ 的那条路（ADR-050）：群用自己的边界，私聊的内容只有她自己去翻才看得到。
// 与现状一一对应的用例在 AtReplyBaselineTests；这里是其余的。内容都是编的

#include <gtest/gtest.h>

#include "MessageFixture.h"

#include "Action/GetCurrentModelAction.h"
#include "Action/ListRemindersAction.h"
#include "Action/PersonCardAction.h"
#include "Affect/DecisionStore.h"
#include "Affect/JudgePolicy.h"
#include "Memory/MemoryStore.h"
#include "Memory/PersonCard.h"
#include "Tool/ActionTool.h"
#include "Tool/ReadPersonCardTool.h"
#include "Tool/RecallConversationTool.h"
#include "Tool/SendImageTool.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
using Lines = std::vector<std::string>;

constexpr std::uint64_t kAsker = 7;
constexpr std::uint64_t kOtherPerson = 8;
constexpr std::uint64_t kManager = 1;
constexpr std::uint64_t kGroup = 8823; // ObservedGroup 监控的那个
constexpr std::uint64_t kOtherGroup = 8824;
constexpr std::int64_t kNoon = 1800000000 - 1800000000 % 86400 + 4 * 3600; // 东八区的中午；用例只差整天，别的时区也成立

const std::string kPrivate = testConversationIdOf(ConversationKind::Direct, kAsker);
const std::string kHere = testConversationIdOf(ConversationKind::Multi, kGroup);
const std::string kElsewhere = testConversationIdOf(ConversationKind::Multi, kOtherGroup);

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

std::size_t countOf(const std::string &text, const std::string &part)
{
    std::size_t count = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size()))
        ++count;
    return count;
}

Lines runSql(const std::string &dbPath, const std::string &sql)
{
    Lines lines;
    sqlite3 *db = nullptr;
    EXPECT_EQ(sqlite3_open(dbPath.c_str(), &db), SQLITE_OK);
    sqlite3_busy_timeout(db, 5000);
    const auto collect = [](void *into, int count, char **values, char **) -> int
    {
        std::string line;
        for (int index = 0; index < count; ++index)
            line += (index == 0 ? "" : "|") + std::string(values[index] != nullptr ? values[index] : "NULL");
        static_cast<Lines *>(into)->push_back(line);
        return 0;
    };
    EXPECT_EQ(sqlite3_exec(db, sql.c_str(), collect, &lines, nullptr), SQLITE_OK);
    sqlite3_close(db);
    return lines;
}

// 等后台线程做完：上限正常远用不到，只防止出错时一直卡住
bool waitUntil(const std::function<bool()> &done)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!done())
    {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return true;
}

ChatResponse answer(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    response.finish_reason = "stop";
    return response;
}

ChatResponse callTool(const std::string &name, const std::string &arguments)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "tool_calls";
    response.tool_calls = {{"call", name, arguments}};
    return response;
}

// 聊天那句回什么由用例定；提取长期记忆的请求另收着，固定回一条记忆。提取在后台线程，所以带锁
class ScriptedPort final : public LLMPort
{
public:
    using Chat = std::function<ChatResponse(const ChatRequest &)>;
    struct Seen
    {
        std::mutex mutex;
        std::vector<ChatRequest> chats;
        Lines extractions;

        Lines extractionInputs()
        {
            std::lock_guard<std::mutex> lock(mutex);
            return extractions;
        }
    };
    ScriptedPort(Seen &seen, Chat chat) : seen(seen), chat(std::move(chat)) {}
    ChatResponse request_chat(const ChatModel &, const std::string &, const ChatRequest &request) override
    {
        std::lock_guard<std::mutex> lock(seen.mutex);
        if (contains(request.system_prompt, "你是长期记忆提取器"))
        {
            seen.extractions.push_back(request.history.back().content);
            return answer(R"({"memories":[{"memory_key":"event.note","canonical_text":"记下一件事"}]})");
        }
        seen.chats.push_back(request);
        return chat(request);
    }
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override
    {
        return {};
    }
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override { return {}; }

private:
    Seen &seen;
    Chat chat;
};

// 打开了拆分的一整套：群缓冲、长期记忆、可拨的时钟，管理员是 1 号
struct SplitWorld
{
    static MessageOptions withManager(std::uint64_t manager)
    {
        MessageOptions options = PrivateMessageFixture::messageOptions();
        options.bot.managerId = manager;
        return options;
    }

    explicit SplitWorld(std::uint64_t manager = kManager)
        : observed([this] { return now; }),
          bot(&observed.service, [this] { return now; }, withManager(manager))
    {
        MemoryOptions memory = *bot.liveMemory.get();
        memory.enabled = true;
        memory.batchTurns = 1; // 一轮就提取，不等攒批
        bot.liveMemory.set(memory);
        bot.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
            seen, [this](const ChatRequest &request) { return chat(request); }));
    }

    InboundMessage inGroup(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        InboundMessage message = privateText(user, text);
        message.message_type = "group";
        message.group_id = kGroup;
        message.message_id = ++lastMessageId;
        message.nickname = nickname;
        message.message_timestamp = now;
        return message;
    }
    // 群里有人说了一句，不是对她说的
    void say(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        observed.service.observe(inGroup(user, nickname, text));
    }
    // 阿青 @ 她：与组合根同样的顺序，先进群缓冲，再处理
    void ask(const std::string &text, const std::string &replyTo = {})
    {
        InboundMessage at = inGroup(kAsker, "阿青", text);
        at.mentioned_ids = {10086};
        at.reply_to_message_id_raw = replyTo;
        observed.service.observe(at);
        bot.message.handleMessage(at);
    }
    const ChatRequest &lastRequest() { return seen.chats.back(); }
    std::string lastQuestion() { return lastRequest().history.back().content; }
    std::string dbPath() const { return bot.directory.path() + "/conversation.db"; }

    std::int64_t now = kNoon;
    int lastMessageId = 0;
    ScriptedPort::Seen seen;
    ScriptedPort::Chat chat = [](const ChatRequest &) { return answer("好"); };
    ObservedGroup observed;
    SplitMessageFixture bot;
};

MemoryItem openMemory(const std::string &key, const std::string &text, const std::string &origin,
                      std::int64_t line = 0)
{
    MemoryItem item;
    item.user_id = kAsker;
    item.memory_key = key;
    item.memory_type = "event";
    item.canonical_text = text;
    item.search_text = text;
    item.origin = origin;
    item.source_start_id = line;
    item.source_end_id = line;
    return item;
}

MemoryItem fact(const std::string &subject, const std::string &name, const std::string &predicate,
                const std::string &value, const std::string &origin)
{
    MemoryItem item = openMemory(subject + "." + predicate, name + "的" + predicate + "是" + value, origin, 1);
    item.subject_key = subject;
    item.subject_type = "person";
    item.subject_name = name;
    item.predicate = predicate;
    item.value_text = value;
    return item;
}

// 用提取到的内容确认后台确实处理完了：再走一轮肯定会送的，看它前面有没有多出来的
Lines extractionsAfterOneMoreTurn(SplitWorld &world)
{
    world.chat = [](const ChatRequest &) { return answer("收到"); };
    world.ask("收尾的一句");
    EXPECT_TRUE(waitUntil([&]
    {
        for (const std::string &input : world.seen.extractionInputs())
            if (contains(input, "收尾的一句"))
                return true;
        return false;
    }));
    return world.seen.extractionInputs();
}
} // namespace

// ---------- 第一次请求里没有私聊 ----------

// 自动召回只带在群里说的，每条说明是本群还是别的群；私聊的、来源不明的都不带
TEST(ConversationSplitTest, AutomaticRecallBringsOnlyWhatWasSaidInGroups)
{
    SplitWorld world;
    ConversationStore &store = world.bot.store;
    store.append(kAsker, "user", "我的猫叫年糕", world.now, kPrivate);
    store.append(kAsker, "user", "我的猫叫花生", world.now, kHere);
    store.append(kAsker, "user", "我的猫叫芝麻", world.now, kElsewhere);
    store.append(kAsker, "user", "我的猫叫豆豆", world.now);

    world.ask("我以前说过我的猫叫什么吗");

    const std::string question = world.lastQuestion();
    EXPECT_TRUE(contains(question, "[原始对话/user｜来自：本群] 我的猫叫花生")) << question;
    EXPECT_TRUE(contains(question, "[原始对话/user｜来自：别的群] 我的猫叫芝麻")) << question;
    EXPECT_FALSE(contains(question, "年糕")) << question;
    EXPECT_FALSE(contains(question, "豆豆")) << question;
    EXPECT_FALSE(contains(question, std::to_string(kGroup))) << "不给群号";
    EXPECT_FALSE(contains(question, std::to_string(kOtherGroup))) << question;
}

// 群里得知的事附带的原话，前后多取的那行若是私聊的就不附
TEST(ConversationSplitTest, EvidenceUnderAGroupMemoryLeavesPrivateLinesOut)
{
    SplitWorld world;
    ConversationStore &store = world.bot.store;
    store.append(kAsker, "assistant", "别告诉别人", world.now, kPrivate);
    const std::int64_t line = store.append(kAsker, "user", "上周钓鱼钓到一条大的", world.now, kHere);
    store.append(kAsker, "user", "其实是买的", world.now, kPrivate);
    MemoryStore(world.dbPath()).upsert(openMemory("event.fish", "用户上周钓鱼钓到大鱼", kHere, line));

    world.ask("我以前说过钓鱼的事吗");

    const std::string question = world.lastQuestion();
    EXPECT_TRUE(contains(question, "用户上周钓鱼钓到大鱼")) << question;
    EXPECT_TRUE(contains(question, "上周钓鱼钓到一条大的")) << question;
    EXPECT_FALSE(contains(question, "别告诉别人")) << question;
    EXPECT_FALSE(contains(question, "其实是买的")) << question;
}

// 私聊里说过的名字与别名，也不随群里得知的事一起出来
TEST(ConversationSplitTest, NamesLearnedInPrivateStayOut)
{
    SplitWorld world;
    {
        MemoryStore seed(world.dbPath());
        MemoryItem inPrivate = fact("person:lan", "前任阿岚", "pet", "猫", kPrivate);
        inPrivate.subject_aliases = {"小岚岚"};
        seed.upsert(inPrivate);
        MemoryItem inGroup = fact("person:lan", "前任阿岚", "city", "海边", kHere);
        inGroup.canonical_text = "阿岚住的城市在海边";
        inGroup.search_text = "阿岚 城市 海边";
        seed.upsert(inGroup);
    }

    world.ask("我以前说过阿岚住在哪个城市吗");

    const std::string question = world.lastQuestion();
    EXPECT_TRUE(contains(question, "阿岚住的城市在海边")) << question;
    EXPECT_FALSE(contains(question, "前任")) << question;
    EXPECT_FALSE(contains(question, "小岚岚")) << question;
}

// ---------- 她自己去翻 ----------

TEST(ConversationSplitTest, RecallToolReachesTheSpeakersPrivateChatAndSaysSo)
{
    SplitWorld world;
    world.bot.tools.registerTool(std::make_unique<RecallConversationTool>(world.bot.memory));
    ConversationStore &store = world.bot.store;
    store.append(kAsker, "user", "相册做好了一半", world.now, kPrivate);
    store.append(kAsker, "user", "相册的事群里也说过", world.now, kHere);
    store.append(kAsker, "user", "相册在别处提过", world.now, kElsewhere);
    store.append(kAsker, "user", "相册很早就想做", world.now);
    store.append(kOtherPerson, "user", "相册是我的秘密", world.now,
                 testConversationIdOf(ConversationKind::Direct, kOtherPerson));
    // 模型想查谁都行，这些参数没有一个管用
    const std::string arguments =
        R"({"queries":["相册"],"limit":20,"user":8,"user_id":8,"speaker":8,"owner":8,)"
        R"("origin":"onebot:dm:8","conversation_id":"onebot:dm:8","fact_queries":[{"subject":"user:8","predicate":"相册"}]})";
    world.chat = [&](const ChatRequest &request)
    { return request.history.back().role == "tool" ? answer("想起来了") : callTool(KleinRecallConversationToolName, arguments); };

    world.ask("那个我弄好了");

    ASSERT_EQ(world.seen.chats.size(), 2U);
    EXPECT_FALSE(contains(world.seen.chats[0].history.back().content, "相册")) << "第一次请求里没有";
    const std::string found = world.lastQuestion();
    EXPECT_TRUE(contains(found, "[原始对话/user｜来自：私聊] 相册做好了一半")) << found;
    EXPECT_TRUE(contains(found, "[原始对话/user｜来自：本群] 相册的事群里也说过")) << found;
    EXPECT_TRUE(contains(found, "[原始对话/user｜来自：别的群] 相册在别处提过")) << found;
    EXPECT_TRUE(contains(found, "[原始对话/user｜来自：以前的对话] 相册很早就想做")) << found;
    EXPECT_FALSE(contains(found, "秘密")) << found;
    // 翻到的原文只在这一次请求里：群缓冲和会话库都没有新增
    EXPECT_EQ(world.observed.herWords(), Lines{"想起来了"});
    EXPECT_EQ(store.loadAll(kAsker).size(), 4U);
}

// ---------- 人物卡的备注 ----------

namespace
{
PersonCardBackend cardBackend(MemoryService &memory)
{
    PersonCardBackend backend;
    backend.enabled = [&memory] { return memory.isEnabled(); };
    backend.slots = [&memory](std::uint64_t user) { return memory.cardSlots(user); };
    backend.set = [&memory](std::uint64_t user, const std::string &predicate, const std::string &value,
                            const std::string &canonical, std::int64_t source, const std::string &origin,
                            bool hasSourceRows)
    { return memory.setCardSlot(user, predicate, value, canonical, source, origin, hasSourceRows); };
    backend.generation = [&memory] { return memory.cardGeneration(); };
    return backend;
}

const std::string kOthersPrivate = testConversationIdOf(ConversationKind::Direct, kOtherPerson);

// 接上人物卡与看卡片的工具；老余说过一句话，所以他在场
struct CardWorld : SplitWorld
{
    explicit CardWorld(std::uint64_t manager = kManager) : SplitWorld(manager)
    {
        bot.message.setPersonCards(&cards);
        bot.tools.registerTool(std::make_unique<ReadPersonCardTool>(cards));
        say(kOtherPerson, "老余", "周末水库有人去吗");
    }
    void note(std::uint64_t user, const std::string &text, const std::string &origin,
              OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked)
    {
        ASSERT_TRUE(cards.write(user, "note", text, 0, {0, true, origin, othersMayKnow}).ok);
    }
    void name(std::uint64_t user, const std::string &slot, const std::string &text, const std::string &origin,
              OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked)
    {
        ASSERT_TRUE(cards.write(user, slot, text, 0, {0, true, origin, othersMayKnow}).ok);
    }
    // 她用这些参数去看，工具回了什么
    std::string read(const std::string &arguments)
    {
        chat = [&arguments](const ChatRequest &request)
        {
            return request.history.back().role == "tool" ? answer("看到了")
                                                         : callTool(KleinReadPersonCardToolName, arguments);
        };
        ask("老余最近怎么了");
        return lastQuestion();
    }

    Live<BotIdentity> identity{bot.liveMessage.get()->bot};
    PersonCards cards{cardBackend(bot.memory), identity};
    UpdatePersonCardAction update{cards, true};
};
} // namespace

// 开关打开之前记的：备注只自动摆群里记的，本群别群都算，至多两条是筛完再数的；称呼不管在哪记的都照常用
TEST(ConversationSplitTest, OldNamesStayInUseWhileOldNotesNeedAGroup)
{
    CardWorld world;
    world.name(kOtherPerson, "my_name", "余哥", kElsewhere);
    world.name(kOtherPerson, "wanted_name", "老鱼", kOthersPrivate);
    world.name(kOtherPerson, "name_for_me", "小克", "");
    world.note(kOtherPerson, "打算年后辞职", kOthersPrivate);
    world.note(kOtherPerson, "以前记的一条", "");
    world.note(kOtherPerson, "爱钓鱼", kHere);
    world.note(kOtherPerson, "话痨", kElsewhere);
    world.note(kOtherPerson, "有两根鱼竿", kHere);

    world.ask("老余最近怎么了");

    const std::string question = world.lastQuestion();
    EXPECT_TRUE(contains(question, "\n老余（QQ 8）：希望你叫「老鱼」；你叫对方「余哥」；对方叫你「小克」；"
                                   "你记下：爱钓鱼；话痨（你私下还记过关于 TA 的事）"))
        << question;
    EXPECT_FALSE(contains(question, "辞职")) << question;
    EXPECT_FALSE(contains(question, "以前记的一条")) << question;
}

TEST(ConversationSplitTest, WithheldNotesAreMentionedOnlyWhenThereAreAny)
{
    CardWorld world;
    world.note(kOtherPerson, "爱钓鱼", kHere);
    world.note(kAsker, "以前记的一条", "");

    world.ask("老余最近怎么了");

    const std::string question = world.lastQuestion();
    EXPECT_TRUE(contains(question, "阿青（QQ 7）：（你以前还记过关于 TA 的事）\n")) << "分不清在哪记的，不说是私下\n" << question;
    EXPECT_TRUE(contains(question, "老余（QQ 8）：你记下：爱钓鱼")) << question;
    EXPECT_EQ(countOf(question, "记过关于 TA 的事"), 1U) << question;
}

// 说话人看自己的：整张都给，称呼也在，每条说明在哪记的
TEST(ConversationSplitTest, SpeakersSeeTheirOwnWholeCard)
{
    CardWorld world;
    world.name(kAsker, "wanted_name", "小青", kPrivate, OthersMayKnow::No);
    world.name(kAsker, "my_name", "青青", "");
    world.note(kAsker, "打算年后辞职", kPrivate, OthersMayKnow::No);
    world.note(kAsker, "爱钓鱼", kHere);
    world.note(kAsker, "话痨", kElsewhere, OthersMayKnow::No);
    world.note(kAsker, "怕猫", "");

    const std::string whole = "这张卡片上你记下的：\n[私聊] 对方希望你叫：小青\n[以前记的] 你叫对方：青青\n"
                              "1. [私聊] 打算年后辞职\n2. [本群] 爱钓鱼\n3. [别的群] 话痨\n4. [以前记的] 怕猫";
    EXPECT_EQ(world.read("{}"), whole) << "不填就是说话人";
    EXPECT_EQ(world.read(R"({"user":"7"})"), whole) << "号码写成字符串也认";
}

// 别人打听时，表里的每一格各有一条；编号是它在卡上的原编号，没给的只说有
TEST(ConversationSplitTest, OthersGetOnlyWhatTheyMayKnow)
{
    struct Case
    {
        OthersMayKnow mark;
        std::string origin;
        bool noteShown;
        bool nameShown;
    };
    using Mark = OthersMayKnow;
    const Case cases[] = {
        {Mark::No, kHere, false, false},      {Mark::No, kElsewhere, false, false},
        {Mark::No, kOthersPrivate, false, false}, {Mark::No, "", false, false},
        {Mark::Yes, kHere, true, true},       {Mark::Yes, kElsewhere, true, true},
        {Mark::Yes, kOthersPrivate, true, true},  {Mark::Yes, "", true, true},
        {Mark::Unmarked, kHere, true, true},  {Mark::Unmarked, kElsewhere, true, true},
        {Mark::Unmarked, kOthersPrivate, false, true}, {Mark::Unmarked, "", false, true}};
    for (const Case &item : cases)
        for (const std::string slot : {"note", "wanted_name", "my_name", "name_for_me"})
        {
            SCOPED_TRACE(slot + "，标注 " + std::to_string(static_cast<int>(item.mark)) + "，来源 " + item.origin);
            const bool shown = slot == "note" ? item.noteShown : item.nameShown;
            CardWorld world;
            world.name(kOtherPerson, slot, "水獭", item.origin, item.mark);
            const std::string found = world.read(R"({"user":8})");
            const std::string line = world.seen.chats.front().history.back().content;
            const std::string fact =
                item.origin == kOthersPrivate ? "（你私下还记过关于 TA 的事）" : "（你以前还记过关于 TA 的事）";
            EXPECT_EQ(contains(line, "水獭"), shown) << line;
            EXPECT_EQ(contains(line, fact), !shown) << line;
            EXPECT_EQ(contains(found, "水獭"), shown) << found;
            EXPECT_EQ(contains(found, fact), !shown) << found;
        }
}

TEST(ConversationSplitTest, ReadingSomeoneElsesCardKeepsNumbersAndSaysThereIsMore)
{
    CardWorld world;
    world.note(kOtherPerson, "打算年后辞职", kOthersPrivate, OthersMayKnow::No);
    world.note(kOtherPerson, "做木工的", kOthersPrivate, OthersMayKnow::Yes);
    world.note(kOtherPerson, "怕猫", "");
    world.note(kOtherPerson, "爱钓鱼", kHere);

    EXPECT_EQ(world.read(R"({"user":8})"), "这张卡片上你记下的：\n2. [私聊] 做木工的\n4. [本群] 爱钓鱼\n"
                                           "（你私下还记过关于 TA 的事）");
}

// 部署者在群里打听别人，也算别人
TEST(ConversationSplitTest, TheDeployerIsAlsoSomeoneElse)
{
    CardWorld world(kAsker); // 阿青就是部署者
    world.note(kOtherPerson, "打算年后辞职", kOthersPrivate, OthersMayKnow::No);
    EXPECT_EQ(world.read(R"({"user":8})"), "这张卡片上你记下的：\n（你私下还记过关于 TA 的事）");
}

// 不在场的人看不到，参数里多写什么都没用；写得不像号码也不拿说话人顶替
TEST(ConversationSplitTest, ReadingACardIsLimitedToPeoplePresent)
{
    constexpr std::uint64_t kAbsent = 9;
    CardWorld world;
    world.note(kAbsent, "不在场的人的事", kHere);
    world.note(kAsker, "做设计的", kPrivate);
    // 先问这一句：再多问几轮，老余那句就不在这一轮的材料里，他也就不算在场了
    EXPECT_EQ(world.read(R"({"user":8})"), "这张卡片上没有你记下的内容。") << "在场，只是没记过";
    for (const char *arguments : {R"({"user":9})", R"({"user":9,"readable_cards":[9],"present":[9]})", R"({"user":0})",
                                  R"({"user":-8})", R"({"user":"老余"})", R"({"user":"99999999999999999999999"})"})
        EXPECT_EQ(world.read(arguments), "看不到这个人的卡片。") << arguments;
}

namespace
{
// 让她在下一轮里用这些参数改卡片
void willUpdateCard(CardWorld &world, const std::string &arguments)
{
    if (!world.bot.tools.schemaFor(KleinUpdatePersonCardToolName))
        world.bot.tools.registerTool(std::make_unique<ActionTool>(world.update));
    world.chat = [arguments](const ChatRequest &request)
    {
        return request.history.back().role == "tool" ? answer("记下了")
                                                     : callTool(KleinUpdatePersonCardToolName, arguments);
    };
}

// 她在群里、在和阿青的私聊里改卡片，工具回了什么
std::string updateCard(CardWorld &world, const std::string &arguments)
{
    willUpdateCard(world, arguments);
    world.ask("帮我记一下");
    return world.lastQuestion();
}
std::string updateCardInPrivate(CardWorld &world, const std::string &arguments)
{
    willUpdateCard(world, arguments);
    world.bot.message.handleMessage(privateText(kAsker, "帮我记一下"));
    return world.lastQuestion();
}
} // namespace

// 改卡片的工具会把改完的卡片念一遍：没自动摆的，也不从那里带出来
TEST(ConversationSplitTest, UpdatingACardDoesNotBringOutWithheldNotes)
{
    CardWorld world;
    world.note(kOtherPerson, "打算年后辞职", kOthersPrivate);
    EXPECT_EQ(updateCard(world, R"({"slot":"note","value":"爱钓鱼","user":8,"others_may_know":true})"),
              "改好了，卡片现在是——这个人（QQ 8）：你记下：爱钓鱼（你私下还记过关于 TA 的事）");
    // 群里记、标了不能的，念回来时也不露
    EXPECT_EQ(updateCard(world, R"({"slot":"note","value":"在看病","user":8,"others_may_know":false})"),
              "改好了，卡片现在是——这个人（QQ 8）：你记下：爱钓鱼（你私下还记过关于 TA 的事）");
    EXPECT_EQ(world.cards.load(kOtherPerson).notes[2].source.othersMayKnow, OthersMayKnow::No);
    EXPECT_EQ(world.cards.load(kOtherPerson).notes[2].source.origin, kHere);
}

// 开关打开后漏填，群里、私聊里都按不能算：称呼也不会当成以前记的
TEST(ConversationSplitTest, AMissingAnswerMeansNo)
{
    CardWorld world;
    EXPECT_EQ(updateCard(world, R"({"slot":"wanted_name","value":"老鱼","user":8})"),
              "改好了，卡片现在是——这个人（QQ 8）：（你以前还记过关于 TA 的事）");
    EXPECT_EQ(world.cards.load(kOtherPerson).wantedName.source.othersMayKnow, OthersMayKnow::No);

    updateCardInPrivate(world, R"({"slot":"my_name","value":"青青"})");
    EXPECT_EQ(world.cards.load(kAsker).myName.text, "青青");
    EXPECT_EQ(world.cards.load(kAsker).myName.source.othersMayKnow, OthersMayKnow::No);
}

// 看不见的备注换不掉、清不掉，报错里没有内容；库里原样留着
TEST(ConversationSplitTest, NotesSheCannotSeeCannotBeReplacedOrCleared)
{
    CardWorld world;
    world.note(kOtherPerson, "打算年后辞职", kOthersPrivate);
    world.note(kOtherPerson, "爱钓鱼", kHere);

    const std::string refusal = "没改：第 1 条已经记着别的，这里看不到它，所以换不掉也清不掉。";
    EXPECT_EQ(updateCard(world, R"({"slot":"note","index":1,"value":"话痨","user":8,"others_may_know":true})"), refusal);
    EXPECT_EQ(updateCard(world, R"({"slot":"note","index":1,"value":"","user":8,"others_may_know":true})"), refusal);
    EXPECT_EQ(world.cards.load(kOtherPerson).notes[0].text, "打算年后辞职");

    // 看得见的照常能换、能清
    EXPECT_TRUE(contains(updateCard(world, R"({"slot":"note","index":2,"value":"话痨","user":8,"others_may_know":true})"),
                         "改好了"));
    EXPECT_EQ(world.cards.load(kOtherPerson).notes[1].text, "话痨");
    EXPECT_TRUE(contains(updateCard(world, R"({"slot":"note","index":2,"value":"","user":8,"others_may_know":true})"),
                         "改好了"));
    EXPECT_TRUE(world.cards.load(kOtherPerson).notes[1].empty());
}

TEST(ConversationSplitTest, FullNotesPointOnlyAtTheOnesSheCanReplace)
{
    const std::string sixth = R"({"slot":"note","value":"第六条","user":8,"others_may_know":true})";
    CardWorld some;
    for (int index = 1; index <= 5; ++index)
        some.note(kOtherPerson, "事" + std::to_string(index), index % 2 == 0 ? kHere : kOthersPrivate);
    EXPECT_EQ(updateCard(some, sixth), "没改：备注已经放满了，这里换得掉的是第 2、4 条，填 index 指明换掉哪一条。");

    CardWorld none;
    for (int index = 1; index <= 5; ++index)
        none.note(kOtherPerson, "事" + std::to_string(index), kOthersPrivate);
    EXPECT_EQ(updateCard(none, sixth), "没改：备注已经放满了，这里没有换得掉的。");

    CardWorld all;
    for (int index = 1; index <= 5; ++index)
        all.note(kOtherPerson, "事" + std::to_string(index), kHere);
    EXPECT_EQ(updateCard(all, sixth), "没改：已经有 5 条了，填 index 指明换掉哪一条。");
}

// 说话人自己的可以换，回话里带上被换掉的原文，换错了能写回来
TEST(ConversationSplitTest, SpeakersOwnNotesCanBeReplacedAndTheOldTextComesBack)
{
    CardWorld world;
    world.note(kAsker, "打算年后辞职", kPrivate, OthersMayKnow::No);
    EXPECT_EQ(updateCard(world, R"({"slot":"note","index":1,"value":"不辞职了","others_may_know":true})"),
              "改好了，卡片现在是——这个人（QQ 7）：你记下：不辞职了\n这一格原来记的是：打算年后辞职");
    EXPECT_EQ(updateCard(world, R"({"slot":"note","index":1,"value":"","others_may_know":true})"),
              "改好了，这张卡片现在是空的。\n这一格原来记的是：不辞职了");
}

// 称呼每种只有一格，看不见也能改：当面改口就该生效。换掉的那个不带出来
TEST(ConversationSplitTest, NamesSheCannotSeeCanStillBeChanged)
{
    CardWorld world;
    world.name(kOtherPerson, "wanted_name", "老鱼", kOthersPrivate, OthersMayKnow::No);
    EXPECT_EQ(updateCard(world, R"({"slot":"wanted_name","value":"余老师","user":8,"others_may_know":true})"),
              "改好了，卡片现在是——这个人（QQ 8）：希望你叫「余老师」");
}

// 私聊里改别人的卡片，和群里同一份规则：看不见的不念、不能换、不能清。部署者来改也一样
TEST(ConversationSplitTest, PrivateChatsDoNotOpenSomeoneElsesCard)
{
    for (const std::uint64_t manager : {kManager, kAsker})
    {
        SCOPED_TRACE(manager == kAsker ? "说话的是部署者" : "说话的是别人");
        CardWorld world(manager);
        world.name(kOtherPerson, "wanted_name", "老鱼", kOthersPrivate, OthersMayKnow::No);
        world.note(kOtherPerson, "在看病", kHere, OthersMayKnow::No);
        world.note(kOtherPerson, "打算年后辞职", kOthersPrivate);
        world.note(kOtherPerson, "爱钓鱼", kHere);

        EXPECT_EQ(updateCardInPrivate(world, R"({"slot":"my_name","value":"余哥","user":8,"others_may_know":true})"),
                  "改好了，卡片现在是——这个人（QQ 8）：你叫对方「余哥」；你记下：爱钓鱼（你私下还记过关于 TA 的事）");
        for (const std::string index : {"1", "2"})
            for (const std::string value : {"话痨", ""})
                EXPECT_EQ(updateCardInPrivate(world, R"({"slot":"note","user":8,"others_may_know":true,"index":)" +
                                                         index + R"(,"value":")" + value + "\"}"),
                          "没改：第 " + index + " 条已经记着别的，这里看不到它，所以换不掉也清不掉。");
        EXPECT_EQ(world.cards.load(kOtherPerson).notes[0].text, "在看病");
        EXPECT_EQ(world.cards.load(kOtherPerson).notes[1].text, "打算年后辞职");
    }
}

// 私聊里改自己的：别人不能知道的也念回来，哪一条都能换，换掉的原文带回来。同一件事在群里做，私下的不念
TEST(ConversationSplitTest, SpeakersHearTheirWholeCardBackOnlyInPrivate)
{
    CardWorld world;
    world.name(kAsker, "wanted_name", "小青", kPrivate, OthersMayKnow::No);
    world.note(kAsker, "打算年后辞职", kPrivate);
    world.note(kAsker, "在看病", kPrivate, OthersMayKnow::No);
    world.note(kAsker, "怕猫", "");
    const std::string change = R"({"slot":"note","index":1,"value":"不辞职了","others_may_know":false})";
    EXPECT_EQ(updateCardInPrivate(world, change),
              "改好了，卡片现在是——这个人（QQ 7）：希望你叫「小青」；你记下：不辞职了；在看病；怕猫\n这一格原来记的是：打算年后辞职");
    EXPECT_EQ(updateCard(world, change), "改好了，卡片现在是——这个人（QQ 7）：（你私下还记过关于 TA 的事）");
}

// 拆分关着时，私聊里改别人的卡片和以前一样：整张念回来，哪一条都能换
TEST(ConversationSplitTest, WithoutTheSplitPrivateChatsUpdateCardsAsBefore)
{
    ScriptedPort::Seen seen;
    PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, nullptr, {}, false);
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    fixture.liveMemory.set(memory);
    const Live<BotIdentity> identity{fixture.liveMessage.get()->bot};
    PersonCards cards(cardBackend(fixture.memory), identity);
    UpdatePersonCardAction update(cards);
    fixture.message.setPersonCards(&cards);
    fixture.tools.registerTool(std::make_unique<ActionTool>(update));
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(seen, [](const ChatRequest &request)
    {
        return request.history.back().role == "tool"
                   ? answer("记下了")
                   : callTool(KleinUpdatePersonCardToolName, R"({"slot":"note","index":1,"value":"话痨","user":8})");
    }));
    ASSERT_TRUE(cards.write(kOtherPerson, "note", "打算年后辞职", 0, {0, true, kOthersPrivate}).ok);
    ASSERT_TRUE(cards.write(kOtherPerson, "note", "在看病", 0, {0, true, kOthersPrivate, OthersMayKnow::No}).ok);

    fixture.message.handleMessage(privateText(kAsker, "帮我记一下"));

    EXPECT_EQ(seen.chats.back().history.back().content, "改好了，卡片现在是——这个人（QQ 8）：你记下：话痨；在看病");
}

// 私聊里整张卡片照旧都在，也没有看卡片的工具
TEST(ConversationSplitTest, PrivateChatsKeepTheWholeCard)
{
    CardWorld world;
    world.note(kAsker, "做设计的", kPrivate);
    world.note(kAsker, "怕猫", "");

    world.bot.message.handleMessage(privateText(kAsker, "在吗"));

    EXPECT_TRUE(contains(world.lastRequest().system_prompt, "你记下的：\n1. 做设计的\n2. 怕猫"));
    EXPECT_TRUE(world.lastRequest().tools.empty());
    world.ask("在吗");
    ASSERT_EQ(world.lastRequest().tools.size(), 1U);
    EXPECT_TRUE(contains(world.lastRequest().tools[0], KleinReadPersonCardToolName));
    EXPECT_FALSE(contains(world.lastRequest().tools[0], "QQ"));
}

// 判定器看到的在场的人和表达请求是同一份；关着时两边都和以前一样
TEST(ConversationSplitTest, TheJudgeSeesTheSamePeopleLines)
{
    for (const bool split : {true, false})
    {
        CoalesceTemporaryDirectory decisions;
        const Live<AffectOptions> recording{AffectOptions{true}};
        affect::DecisionStore store(decisions.path() + "/affect.db");
        affect::DecisionRecorder recorder(store, recording, [] { return std::int64_t(1000); });
        std::string judged;
        affect::JudgePolicy judge([&judged](const std::string &, const std::string &material)
        {
            judged = material;
            return std::string(R"({"schema_version":2,"action":"reply","reply_to":"1","move":"answer","length":"one",)"
                               R"("occasion":"有人叫她","why":"被叫到","tool_policy":"inherit"})");
        }, "judge-model");
        ScriptedPort::Seen seen;
        PrivateMessageFixture fixture(&recorder, &judge, nullptr, nullptr, nullptr, {}, split);
        AffectOptions affect = *fixture.liveAffect.get();
        affect.enforce = true;
        fixture.liveAffect.set(affect);
        MemoryOptions memory = *fixture.liveMemory.get();
        memory.enabled = true;
        fixture.liveMemory.set(memory);
        fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
            seen, [](const ChatRequest &) { return answer("在的"); }));
        const Live<BotIdentity> identity{BotIdentity{}};
        PersonCards cards(cardBackend(fixture.memory), identity);
        fixture.message.setPersonCards(&cards);
        const InboundMessage at = groupAt("在吗");
        ASSERT_TRUE(cards.write(at.user_id, "note", "做设计的", 0,
                                {0, true, testConversationIdOf(ConversationKind::Direct, at.user_id)}).ok);
        ASSERT_TRUE(cards.write(at.user_id, "note", "爱钓鱼", 0, {0, true, kHere}).ok);

        fixture.message.handleMessage(at);

        const std::string line = split ? "你记下：爱钓鱼（你私下还记过关于 TA 的事）" : "你记下：做设计的；爱钓鱼";
        ASSERT_EQ(seen.chats.size(), 1U);
        EXPECT_TRUE(contains(seen.chats[0].history.back().content, line)) << seen.chats[0].history.back().content;
        EXPECT_TRUE(contains(judged, line)) << judged;
        EXPECT_EQ(contains(judged, "做设计的"), !split) << judged;
    }
}

// ---------- 提醒是在哪设的 ----------

// 群里列提醒时说明每条在哪设的，内容照给；私聊里和以前一样
TEST(ConversationSplitTest, RemindersSayWhereTheyWereSetOnlyInGroups)
{
    SplitWorld world;
    ReminderStore store(world.dbPath());
    ReminderService service(store);
    ListRemindersAction list(service);
    world.bot.tools.registerTool(std::make_unique<ActionTool>(list));
    for (const auto &[content, origin] : std::vector<std::pair<std::string, std::string>>{
             {"复诊", kPrivate}, {"带鱼竿", kHere}, {"交水费", kElsewhere}, {"浇花", ""}})
        service.add(kAsker, content, kNoon + 600, "none", origin);
    world.chat = [](const ChatRequest &request)
    {
        return request.history.back().role == "tool" ? answer("就这些") : callTool(KleinListRemindersToolName, "{}");
    };

    world.ask("我有哪些提醒");
    const std::string inGroup = world.lastQuestion();
    for (const char *line : {"：[私聊] 复诊", "：[本群] 带鱼竿", "：[别的群] 交水费", "：[以前设的] 浇花"})
        EXPECT_TRUE(contains(inGroup, line)) << inGroup;

    world.bot.message.handleMessage(privateText(kAsker, "我有哪些提醒"));
    const std::string inPrivate = world.lastQuestion();
    EXPECT_TRUE(contains(inPrivate, "：复诊")) << inPrivate;
    EXPECT_FALSE(contains(inPrivate, "[")) << inPrivate;
}

// ---------- “私聊过”这个事实 ----------

TEST(ConversationSplitTest, PrivateChatFactSaysOnlyWhetherAndWhen)
{
    constexpr std::int64_t kDay = 86400;
    struct Case
    {
        std::int64_t ago;
        std::string text;
    };
    for (const Case &item : {Case{0, "今天"}, Case{kDay, "昨天"}, Case{3 * kDay, "3 天前"}})
    {
        SplitWorld world;
        world.bot.store.append(kAsker, "user", "我在做相册", world.now - item.ago, kPrivate);
        world.ask("在吗");
        const std::string question = world.lastQuestion();
        EXPECT_EQ(countOf(question, "你和 阿青 私聊过，最近一次是" + item.text + "。"), 1U) << question;
        EXPECT_FALSE(contains(question, "相册")) << question;
    }
}

TEST(ConversationSplitTest, PrivateChatFactIsOnlyAboutTheSpeaker)
{
    SplitWorld world;
    // 别人私聊过、自己只在群里说过、来源不明：都不算阿青和她私聊过
    world.bot.store.append(kOtherPerson, "user", "在吗", world.now,
                           testConversationIdOf(ConversationKind::Direct, kOtherPerson));
    world.bot.store.append(kAsker, "user", "在吗", world.now, kHere);
    world.bot.store.append(kAsker, "user", "在吗", world.now);
    world.say(kOtherPerson, "老余", "周末去钓鱼吗");

    world.ask("我想去钓鱼");

    EXPECT_FALSE(contains(world.lastQuestion(), "私聊过")) << world.lastQuestion();
}

// ---------- 群背景 ----------

TEST(ConversationSplitTest, BareAtStillGetsTheLatestGroupLines)
{
    for (const std::string text : {"", "？"})
    {
        SplitWorld world;
        world.say(kOtherPerson, "老余", "周末水库有人去吗");
        ++world.now;
        world.observed.service.recordOutbound(kGroup, TextMessage{"我带鱼竿"});
        world.ask(text);

        const std::string question = world.lastQuestion();
        EXPECT_TRUE(contains(question, "老余: 周末水库有人去吗")) << question;
        EXPECT_TRUE(contains(question, "我带鱼竿")) << question;
        EXPECT_FALSE(contains(question, "最近常聊")) << question;
    }
}

// 触发的那句已经是提问，背景里不再重复；它是谁说的、回复的哪句要留着
TEST(ConversationSplitTest, TheQuestionAppearsOnceButKeepsWhoAskedAndWhatItRepliesTo)
{
    SplitWorld world;
    world.say(kOtherPerson, "老余", "鱼竿我有两根"); // 消息 1
    for (int index = 0; index < 6; ++index)
        world.say(9, "栗子", "闲聊第" + std::to_string(index) + "句");
    world.ask("能借我一根鱼竿吗", "1");

    const std::string question = world.lastQuestion();
    EXPECT_EQ(countOf(question, "能借我一根鱼竿吗"), 1U) << question;
    EXPECT_TRUE(contains(question, "阿青（回复 老余：「鱼竿我有两根」）: （就是这次 @ 你的那句）")) << question;
    EXPECT_TRUE(contains(question, "老余: 鱼竿我有两根")) << "被回复的那句一并带上";
    EXPECT_FALSE(contains(question, "闲聊第0句")) << question;
    EXPECT_TRUE(contains(question, "闲聊第1句")) << "最近 5 条不算触发句自己";
}

// 表情只记在群缓冲里，提问里没有：正文不重复，表情留着
TEST(ConversationSplitTest, StickersOnTheQuestionAreKept)
{
    SplitWorld world;
    InboundMessage at = world.inGroup(kAsker, "阿青", "明天见");
    at.mentioned_ids = {10086};
    at.face_summaries = {"[狗头]"};
    world.observed.service.observe(at);
    world.bot.message.handleMessage(at);

    const std::string question = world.lastQuestion();
    EXPECT_EQ(countOf(question, "明天见"), 1U) << question;
    EXPECT_TRUE(contains(question, "阿青: （就是这次 @ 你的那句） [表情 狗头]")) << question;
}

TEST(ConversationSplitTest, UnmonitoredGroupHasOnlyTheQuestion)
{
    SplitWorld world;
    world.observed.state.setMonitored(kGroup, false);
    world.say(kOtherPerson, "老余", "周末水库有人去吗");

    world.ask("在吗");

    ASSERT_EQ(world.lastRequest().history.size(), 1U);
    EXPECT_EQ(world.lastQuestion(), "在吗");
    EXPECT_EQ(world.bot.sender.texts, Lines{"好"});
}

// ---------- 人格与模型 ----------

TEST(ConversationSplitTest, WithoutAManagerTheDefaultPersonaAndModelAreUsed)
{
    SplitWorld world(0);
    world.bot.session.setPersonality(kAsker, "你是爱讲冷笑话的船长");

    world.ask("在吗");

    EXPECT_FALSE(contains(world.lastRequest().system_prompt, "船长"));
    EXPECT_EQ(world.lastRequest().system_prompt.rfind("你是", 0), 0U) << "内置默认人格";
    EXPECT_EQ(world.bot.sender.texts, Lines{"好"});
}

TEST(ConversationSplitTest, CurrentModelToolReportsTheOneActuallyUsed)
{
    for (const bool split : {true, false})
    {
        ScriptedPort::Seen seen;
        PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, nullptr, {}, split,
                                      SplitWorld::withManager(kManager));
        std::ofstream(fixture.directory.path() + "/models.json")
            << R"({"Models":[{"ModelName":["test-model","asker-model","manager-model"],"api_key":"k",)"
               R"("api_endpoint":"https://example.test/chat","APIStandard":"Fake"}]})";
        ASSERT_TRUE(fixture.registry.reload());
        GetCurrentModelAction action([&fixture](std::uint64_t user) { return fixture.session.getModelName(user); });
        fixture.tools.registerTool(std::make_unique<ActionTool>(action));
        fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
            seen, [](const ChatRequest &) { return callTool(KleinGetCurrentModelToolName, "{}"); }));
        fixture.session.switchModel(kAsker, "asker-model");
        fixture.session.switchModel(kManager, "manager-model");

        fixture.message.handleMessage(groupAt("你现在用什么模型"));

        EXPECT_EQ(fixture.sender.texts, Lines{split ? "当前模型：manager-model" : "当前模型：asker-model"});
    }
}

// ---------- 图片 ----------

// 没指名时只在群库里找；给了编号、那张确实是说话人的，才从他自己的库里取
TEST(ConversationSplitTest, PrivateImagesNeedToBeNamed)
{
    SplitWorld world;
    ImageAssetStore shared(world.dbPath(), world.bot.directory.path() + "/group-images", "group_image_assets", "gimg_");
    world.bot.tools.registerTool(std::make_unique<SendImageTool>(world.bot.assets, &shared));
    const auto mine = world.bot.assets.saveBase64(kAsker, "aGVsbG8=", "inbound", "", 1);
    const auto others = world.bot.assets.saveBase64(kOtherPerson, "aGVsbG8=", "inbound", "", 1);
    ASSERT_TRUE(mine && others);
    std::string arguments;
    std::string toolResult;
    world.chat = [&](const ChatRequest &request)
    {
        if (request.history.back().role != "tool")
            return callTool(KleinSendImageToolName, arguments);
        toolResult = request.history.back().content;
        return answer("没找到");
    };

    for (const std::string &guess : {std::string("{}"), std::string(R"({"source":"inbound"})"),
                                     R"({"asset_id":")" + others->asset_id + R"("})",
                                     std::string(R"({"asset_id":"img_no_such"})")})
    {
        arguments = guess;
        toolResult.clear();
        world.ask("把那张图发出来");
        EXPECT_EQ(toolResult, "错误：没有找到要发送的图片。") << guess;
    }
    arguments = R"({"asset_id":")" + mine->asset_id + R"("})";
    const std::size_t requestsBefore = world.seen.chats.size();
    world.ask("把那张图发出来");
    EXPECT_EQ(world.seen.chats.size(), requestsBefore + 1) << "找到了就直接发，不再问模型";
}

// ---------- 长期记忆 ----------

// 她说出口了才送：来源是这个群，行号借用当时最大的
TEST(ConversationSplitTest, SpokenTurnIsRememberedAsComingFromTheGroup)
{
    SplitWorld world;
    const std::int64_t latest = world.bot.store.append(kOtherPerson, "user", "别人的一行", world.now);

    world.ask("我周六去爬山");

    ASSERT_TRUE(waitUntil([&] { return !runSql(world.dbPath(), "SELECT id FROM memories;").empty(); }));
    EXPECT_EQ(runSql(world.dbPath(), "SELECT user_id, origin, source_start_id, source_end_id, has_source_rows FROM memories;"),
              Lines{std::to_string(kAsker) + "|" + kHere + "|" + std::to_string(latest) + "|" + std::to_string(latest) + "|0"});
    // 这个人在私聊里撤回，带不走它
    world.bot.memory.removeBySourceFrom(kAsker, 1);
    EXPECT_EQ(runSql(world.dbPath(), "SELECT active FROM memories;"), Lines{"1"});
}

// 行号只增不减：最后几行被撤回之后借到的，仍排在之前借到的后面
TEST(ConversationSplitTest, BorrowedNumberNeverGoesBackwards)
{
    CoalesceTemporaryDirectory directory;
    ConversationStore store(directory.path() + "/conversation.db");
    EXPECT_EQ(store.latestId(), 0);
    store.append(kAsker, "user", "第一句", kNoon);
    store.append(kAsker, "assistant", "第二句", kNoon);
    ASSERT_TRUE(store.removeFrom(kAsker, 1));
    EXPECT_EQ(store.latestId(), 2);
}

TEST(ConversationSplitTest, TurnsWhereSheSaidNothingAreNotRemembered)
{
    SplitWorld world;
    ChatResponse failed;
    failed.code = 500;
    for (const ChatResponse &silent : {answer("[不回应]"), failed, answer("")})
    {
        world.chat = [&](const ChatRequest &) { return silent; };
        world.ask("没人回答的一句");
    }
    const Lines inputs = extractionsAfterOneMoreTurn(world);
    ASSERT_EQ(inputs.size(), 1U);
    EXPECT_FALSE(contains(inputs[0], "没人回答的一句")) << inputs[0];
}

// 核对没过、没发出去的那句也不算说了
TEST(ConversationSplitTest, ReplyStoppedByTheCheckIsNotRemembered)
{
    CoalesceTemporaryDirectory decisions;
    const Live<AffectOptions> recording{AffectOptions{true}};
    affect::DecisionStore store(decisions.path() + "/affect.db");
    affect::DecisionRecorder recorder(store, recording, [] { return std::int64_t(1000); });
    affect::JudgePolicy judge([](const std::string &, const std::string &)
    {
        return std::string(R"({"schema_version":2,"action":"reply","reply_to":"1","move":"answer","length":"one",)"
                           R"("occasion":"有人叫她","why":"被叫到","tool_policy":"inherit"})");
    }, "judge-model");
    ScriptedPort::Seen seen;
    PrivateMessageFixture fixture(&recorder, &judge, nullptr, nullptr, nullptr, {}, true);
    AffectOptions affect = *fixture.liveAffect.get();
    affect.enforce = true;
    fixture.liveAffect.set(affect);
    MemoryOptions memory = *fixture.liveMemory.get();
    memory.enabled = true;
    memory.batchTurns = 1;
    fixture.liveMemory.set(memory);
    std::string reply = "[服务契约] 不该说出口的";
    fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
        seen, [&](const ChatRequest &) { return answer(reply); }));

    fixture.message.handleMessage(groupAt("被拦下的一句"));
    EXPECT_TRUE(fixture.sender.texts.empty());
    reply = "在的";
    fixture.message.handleMessage(groupAt("说出口的一句"));

    ASSERT_TRUE(waitUntil([&] { return !seen.extractionInputs().empty(); }));
    const Lines inputs = seen.extractionInputs();
    ASSERT_EQ(inputs.size(), 1U);
    EXPECT_TRUE(contains(inputs[0], "说出口的一句")) << inputs[0];
}

// 只发了图、没说话，也是回应了：这一轮照样送去提取
TEST(ConversationSplitTest, AnsweringWithAnImageCountsAsSpeaking)
{
    SplitWorld world;
    world.bot.tools.registerTool(std::make_unique<SendImageTool>(world.bot.assets));
    const auto image = world.bot.assets.saveBase64(kAsker, "aGVsbG8=", "inbound", "", 1);
    ASSERT_TRUE(image.has_value());
    world.chat = [&](const ChatRequest &)
    { return callTool(KleinSendImageToolName, R"({"asset_id":")" + image->asset_id + R"("})"); };

    world.ask("把我最喜欢的那张发出来");

    ASSERT_TRUE(waitUntil([&] { return !world.seen.extractionInputs().empty(); }));
    EXPECT_TRUE(contains(world.seen.extractionInputs()[0], "把我最喜欢的那张发出来"));
    EXPECT_TRUE(contains(world.seen.extractionInputs()[0], "[图片]"));
}

// ---------- 私聊与其余命令不变 ----------

// 同样的私聊、同样的库，打开前后发给模型的请求逐字相同
TEST(ConversationSplitTest, PrivateRequestsAreTheSameEitherWay)
{
    const auto requestsWith = [](bool split)
    {
        ScriptedPort::Seen seen;
        std::int64_t now = kNoon;
        PrivateMessageFixture fixture(nullptr, nullptr, nullptr, nullptr, nullptr, [&now] { return now; }, split);
        fixture.message.setConversationIdOf(testConversationIdOf);
        fixture.tools.registerTool(std::make_unique<RecallConversationTool>(fixture.memory));
        fixture.store.append(kAsker, "user", "我的猫在群里叫花生", now - 7200, kHere);
        fixture.store.append(kAsker, "user", "我的猫叫年糕", now - 7200, kPrivate);
        fixture.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(
            seen, [](const ChatRequest &request)
            { return request.history.back().role == "user" && contains(request.history.back().content, "查一下")
                         ? callTool(KleinRecallConversationToolName, R"({"queries":["我的猫"]})") : answer("好"); }));
        for (const char *text : {"在吗", "我以前说过我的猫叫什么吗", "查一下我的猫"})
            fixture.message.handleMessage(privateText(kAsker, text));
        Lines requests;
        for (const ChatRequest &request : seen.chats)
        {
            std::string whole = request.system_prompt;
            for (const ChatMessage &message : request.history)
                whole += "\n" + message.role + "：" + message.content;
            for (const std::string &tool : request.tools)
                whole += "\n" + tool;
            requests.push_back(whole);
        }
        return requests;
    };
    const Lines before = requestsWith(false);
    ASSERT_EQ(before.size(), 4U);
    EXPECT_TRUE(contains(before.back(), "花生")) << "召回确实带上了东西";
    EXPECT_EQ(requestsWith(true), before);
}

TEST(ConversationSplitTest, OtherCommandsStillRunInGroups)
{
    class EchoCommand final : public Command
    {
    public:
        bool canHandle(const std::string &message) override { return message == "#别的命令"; }
        CommandResult execute(const CommandContext &) override { return {TextMessage{"执行了"}}; }
        std::string help() const override { return {}; }
    };
    SplitWorld world;
    world.bot.commands.registryCommand(std::make_unique<EchoCommand>());
    world.ask("#别的命令");
    EXPECT_EQ(world.bot.sender.texts, Lines{"执行了"});
}
