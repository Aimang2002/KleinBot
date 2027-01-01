#ifndef TESTS_REPLY_TURN_FIXTURE_H
#define TESTS_REPLY_TURN_FIXTURE_H

// 从收到一条消息到回复发完的一整轮，按组合根的接法全部接上：判定器、决策记录、卡片、认识、热点、
// 正在输入、两个图片库。用例只从外面看：请求、发出去的、先后、库里留下的。
// ReplyImageTests、ReplyMaterialTests、ReplyDecisionTests、ReplyDeliveryTests 共用。内容和号码都是编的

#include "GroupCardFixture.h"
#include "LegacyKnowledgeSeed.h"
#include "SplitWorld.h"

#include "Affect/DecisionStore.h"
#include "Affect/JudgePolicy.h"
#include "Perception/EngagementService.h"
#include "Perception/GroupContinuity.h"
#include "Perception/PerceptionChannel.h"
#include "Protocol/OneBot/TypingIndicator.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace reply_turn
{
using namespace split_tests;

// 两个开关的三种组合；连续上下文要拆分也打开才起作用
enum class Mode
{
    Together,   // 都关着，线上现在这样
    Split,      // 会话拆分打开
    Continuous, // 再加上群聊的连续上下文
};
inline const std::vector<Mode> kAllModes{Mode::Together, Mode::Split, Mode::Continuous};

inline std::string nameOf(Mode mode)
{
    return mode == Mode::Together ? "两个开关都关着" : mode == Mode::Split ? "会话拆分打开" : "连续上下文打开";
}

struct Wiring
{
    Mode mode = Mode::Together;
    bool affect = false;      // affect.enabled：决策记录、现场事实、认识都看它
    bool judged = false;      // 用判定器；否则是基线
    bool enforce = false;     // 判定器的计划生效；否则是影子期
    bool facts = false;       // 接上部署者事实，现场事实也随之有
    bool cards = false;       // 接上人物卡
    bool groupLibrary = true; // 接上群图片库
    bool recorder = true;     // 接上决策记录器
    std::uint64_t manager = 0;
};

inline Wiring withMode(Mode mode)
{
    Wiring wiring;
    wiring.mode = mode;
    return wiring;
}

// 判定器给的计划：回应 1 号消息
inline std::string plan(const std::string &action, const std::string &tools = R"("tool_policy":"inherit")")
{
    return R"({"schema_version":2,"action":")" + action +
           R"(","reply_to":"1","move":"answer","length":"one","occasion":"有人叫她","why":"被叫到",)" + tools + "}";
}

// 每次都给同一个结果的工具
class FixedTool final : public Tool
{
public:
    FixedTool(std::string toolName, ToolResult result) : toolName(std::move(toolName)), result(std::move(result)) {}
    std::string name() const override { return toolName; }
    std::string description() const override { return "测试用"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    ToolResult execute(const std::string &, const ToolContext &) override { return result; }

private:
    const std::string toolName;
    const ToolResult result;
};

// 固定回一样东西的命令；own = 动的是发令人自己的对话
class FixedCommand final : public Command
{
public:
    FixedCommand(std::string word, OutboundMessage reply, bool own, int &ran)
        : word(std::move(word)), reply(std::move(reply)), own(own), ran(ran)
    {
    }
    bool canHandle(const std::string &message) override { return message == word; }
    CommandResult execute(const CommandContext &) override
    {
        ++ran;
        return {reply};
    }
    bool changesOwnConversation() const override { return own; }
    std::string help() const override { return {}; }

private:
    const std::string word;
    const OutboundMessage reply;
    const bool own;
    int &ran;
};

inline ImageMessage picture(const std::string &path)
{
    return {ImageMessage::Source::LocalPath, path};
}

// 记下“正在输入”发给了谁
class TypingChannel final : public OneBotApiChannel
{
public:
    explicit TypingChannel(Lines &events) : events(events) {}
    OneBotApiResult call(const std::string &, nlohmann::json params, std::chrono::milliseconds) override
    {
        events.push_back("正在输入→" + std::to_string(params.value("user_id", std::uint64_t{0})));
        return {};
    }

private:
    Lines &events;
};

inline OneBotApiResult typingSupported()
{
    OneBotApiResult info;
    info.retcode = 0;
    info.data = {{"app_name", "NapCat"}};
    return info;
}

struct ReplyWorld
{
    explicit ReplyWorld(const Wiring &wiring = {})
        : facts(directory.path() + "/facts.md"), ledger(knowledgePath()), group([this] { return now; }),
          parts(nullptr, nullptr, nullptr, nullptr, nullptr, [this] { return now; }, wiring.mode != Mode::Together,
                SplitWorld::withManager(wiring.manager)),
          message(parts.session, parts.chat, parts.sender, parts.assets, parts.commands, parts.liveMessage, affect,
                  &typing, &perception, &group.service, wiring.recorder ? &recorder : nullptr,
                  wiring.groupLibrary ? &groupImages : nullptr, wiring.judged ? &judge : nullptr,
                  wiring.facts ? &facts : nullptr, &ledger, [this] { return now; }, wiring.mode != Mode::Together)
    {
        AffectOptions options;
        options.enabled = wiring.affect;
        options.enforce = wiring.enforce;
        affect.set(options);
        message.setConversationIdOf(testConversationIdOf);
        message.setConversationKindOf(onebot::conversationKindOf);
        message.setGroupCards(&groupCards.cards);
        if (wiring.cards)
        {
            MemoryOptions memory = *parts.liveMemory.get();
            memory.enabled = true; // 卡片存在长期记忆里
            parts.liveMemory.set(memory);
            message.setPersonCards(&cards);
        }
        if (wiring.mode == Mode::Continuous)
            message.setContinuity(&continuity, group.bot, {});
        group.service.setEngagement(&engagement);
        capabilities.poll(0);
        parts.sender.beforeDeliver = [this]
        {
            events.push_back("发出");
            if (whenDelivering)
                whenDelivering();
        };
        parts.dock.registerStandard("Fake", std::make_unique<ScriptedPort>(seen, [this](const ChatRequest &request)
        {
            events.push_back("请求模型");
            return chat(request);
        }));
    }

    // 阿青在群里 @ 她的一句，还没交给她
    InboundMessage at(const std::string &text)
    {
        InboundMessage asked = groupAt(text);
        asked.message_id = ++lastMessageId;
        asked.nickname = "阿青";
        asked.message_timestamp = now;
        return asked;
    }
    // 与组合根同样的顺序：先进群缓冲，再处理
    void receive(const InboundMessage &asked)
    {
        group.service.observe(asked);
        message.handleMessage(asked);
    }
    void ask(const std::string &text) { receive(at(text)); }
    // 群里有人说了一句，不是对她说的
    void say(std::uint64_t user, const std::string &nickname, const std::string &text)
    {
        InboundMessage said = at(text);
        said.user_id = user;
        said.nickname = nickname;
        said.mentioned_ids.clear();
        group.service.observe(said);
    }

    const ChatRequest &request() { return seen.chats.at(0); }
    std::string lastWords() { return request().history.back().content; }

    // 发出去的每一条：发到哪｜内容｜引用哪条、@ 谁｜回执的关联键
    Lines sent() const
    {
        Lines lines;
        for (const OutboundDelivery &delivery : parts.sender.deliveries)
        {
            const auto *toGroup = std::get_if<GroupMessageTarget>(&delivery.target);
            lines.push_back((toGroup != nullptr ? "群 " + toGroup->group_id
                                                : "私聊 " + std::get<DirectMessageTarget>(delivery.target).user_id) +
                            "｜" + bodyOf(delivery.message) + "｜" + quoteOf(delivery.reply) + "｜" +
                            keyName(delivery.correlation_id));
        }
        return lines;
    }
    // 群缓冲里她说的每一句：内容｜回执的关联键
    Lines herLines() const
    {
        Lines lines;
        for (const GroupMessageRecord &record : group.store.snapshot(kGroup))
            if (record.isSelf)
                lines.push_back(record.text + "｜" + keyName(record.correlationId));
        return lines;
    }

    // 来源|群|人|哪条消息|动作|哪种策略|回退原因
    Lines decisions() const
    {
        return affectRows("SELECT source, group_id, user_id, trigger_message_id, json_extract(plan_json,'$.action'),"
                          " policy_version, fallback_reason FROM affect_decisions ORDER BY rowid;");
    }
    // 状态|她说的话|偏差标记
    Lines executions() const
    {
        return affectRows("SELECT status, actual_text, deviation_reason FROM affect_executions ORDER BY rowid;");
    }
    // 执行记录里，能按编号找到它那次决策的有几条
    std::string linkedExecutions() const
    {
        const Lines rows = affectRows("SELECT count(*) FROM affect_executions JOIN affect_decisions USING (decision_id);");
        return rows.empty() ? "0" : rows[0];
    }
    nlohmann::json recalled() const
    {
        const Lines rows = affectRows("SELECT recall_json FROM affect_executions;");
        return rows.size() == 1 ? nlohmann::json::parse(rows[0]) : nlohmann::json("不是正好一条执行记录");
    }
    // 没写过决策库时文件都不会有；查它会把文件建出来，所以先看一眼
    Lines affectRows(const std::string &sql) const
    {
        return std::filesystem::exists(affectPath()) ? runSql(affectPath(), sql) : Lines{};
    }
    std::string affectPath() const { return directory.path() + "/affect.db"; }
    std::string knowledgePath() const { return directory.path() + "/knowledge.db"; }
    std::string dbPath() const { return parts.directory.path() + "/conversation.db"; }

    void teach(const std::string &text, std::uint64_t about = 0)
    {
        ASSERT_TRUE(ledger.open());
        ASSERT_NE(seedLegacyKnowledge(knowledgePath(), about == 0 ? "habit" : "person", 0, about, text, text, now,
                                      affect::KnowledgeRules::kTeachingStrength, "teaching"),
                  0);
    }
    void addTool(const std::string &name, ToolResult result)
    {
        parts.tools.registerTool(std::make_unique<FixedTool>(name, std::move(result)));
    }

    // 下面几样被后面的对象引用，所以排在前面
    std::int64_t now = kNoon;
    int lastMessageId = 0;
    Lines events; // 先后：请求模型、请判定器、发出、正在输入
    std::function<void()> whenDelivering;
    ScriptedPort::Seen seen;
    ScriptedPort::Chat chat = [](const ChatRequest &) { return answer("好"); };
    std::string judgeSays = plan("reply");
    std::string judged; // 判定器看到的材料

    CoalesceTemporaryDirectory directory;
    Live<AffectOptions> affect{AffectOptions{}};
    affect::DecisionStore decisionStore{affectPath()};
    affect::DecisionRecorder recorder{decisionStore, affect, [this] { return now; }};
    affect::JudgePolicy judge{[this](const std::string &, const std::string &material)
                              {
                                  events.push_back("请判定器");
                                  judged = material;
                                  return judgeSays;
                              },
                              "judge-model", [this] { return now; }};
    affect::DeployerFacts facts;
    affect::KnowledgeLedger ledger;
    ObservedGroup group;
    PerceptionChannel perception{&group.state, [this] { return now; }};
    GroupContinuity continuity{group.store};
    EngagementService engagement{group.bot, &group.store, affect, nullptr, [this] { return now; }};
    GroupCardFixture groupCards{directory.path() + "/cards.db"};
    TypingChannel typingChannel{events};
    CapabilityBroker capabilities{[]() -> std::optional<OneBotApiResult> { return typingSupported(); }};
    TypingIndicator typing{capabilities, typingChannel};

    PrivateMessageFixture parts; // 用它的模型、会话、记忆与出口；它自带的 message 没接全，不用
    ImageAssetStore groupImages{dbPath(), directory.path() + "/group-images", "group_image_assets", "gimg_"};
    Live<BotIdentity> identity{parts.liveMessage.get()->bot};
    PersonCards cards{cardBackend(parts.memory), identity};
    Message message;

private:
    static std::string bodyOf(const OutboundMessage &message)
    {
        if (const auto *text = std::get_if<TextMessage>(&message))
            return text->content;
        if (const auto *image = std::get_if<ImageMessage>(&message))
            return "图片 " + image->data;
        if (const auto *voice = std::get_if<VoiceMessage>(&message))
            return "语音 " + voice->transcript;
        return "音乐";
    }
    static std::string quoteOf(const std::optional<ReplyContext> &reply)
    {
        if (!reply)
            return "不引用";
        const std::string id = !reply->message_id_raw.empty() ? reply->message_id_raw : std::to_string(reply->message_id);
        return "引用 " + id + "，@" + reply->at_user_id;
    }
    // 键是随机的，换成它的来历；后面的“#序号”留着
    std::string keyName(const std::string &key) const
    {
        if (key.empty())
            return "无键";
        const std::size_t mark = key.find('#');
        const std::string number = mark == std::string::npos ? "" : key.substr(mark);
        const Lines found = affectRows("SELECT count(*) FROM affect_executions WHERE execution_id='" +
                                       key.substr(0, mark) + "';");
        return (found == Lines{"1"} ? "执行记录" : "临时键") + number;
    }
};
} // namespace reply_turn

#endif // TESTS_REPLY_TURN_FIXTURE_H
