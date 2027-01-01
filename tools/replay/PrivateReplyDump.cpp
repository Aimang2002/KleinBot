#include "PrivateReplyDump.h"

#include "ReplyStage.h"

#include "Affect/AffectOptions.h"
#include "Affect/KnowledgeLedger.h"
#include "Message/Message.h"
#include "Protocol/OneBot/OneBotEventTranslator.h"

namespace replay
{
using nlohmann::json;

namespace
{
InboundMessage privateMessage(const json &scene, const ReplyStage &stage)
{
    const json say = scene.value("say", json::object());
    InboundMessage message;
    message.post_type = "message";
    message.message_type = "private";
    message.user_id = stage.askerId;
    message.nickname = requiredText(stage.asker, "nickname", "asker");
    message.plain_text = requiredText(say, "text", "say");
    message.raw_message = message.plain_text;
    message.payload_size_bytes = message.plain_text.size();
    message.message_timestamp = stage.now;
    message.message_id_raw = textOf(say, "id", "say");
    return message;
}
} // namespace

json dumpPrivateReplyScene(const json &scene, const std::string &workDir, PrivateDumpOptions options)
{
    ReplyStage stage(scene, workDir, options.splitConversations);
    affect::KnowledgeLedger ledger(stage.files.db, stage.clock);
    if (!ledger.open())
        throw DumpError("认识账本打不开");
    if (options.knowledge)
        seedKnowledge(scene, stage.files.db, stage.triggerTime);

    const Live<AffectOptions> affectOptions{AffectOptions{true}};
    Message message(stage.sessions, stage.chat, stage.sender, stage.images, stage.commands, stage.liveMessage,
                    affectOptions, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &ledger, stage.clock,
                    options.splitConversations);
    message.setConversationIdOf(conversationIdOf);
    message.setConversationKindOf(onebot::conversationKindOf);
    message.setPersonCards(&stage.personCards);
    message.handleMessage(privateMessage(scene, stage));

    return stage.firstRequest(
        "private_reply", true,
        {"只导出第一次发给主模型的请求；模型没有真的回答，之后的工具轮与落库的回答不在里面",
         options.splitConversations ? "注册表里的工具只接了 recall_conversation 与 read_person_card，其余的定义与使用说明没有接"
                                    : "注册表里的工具只接了 recall_conversation，其余的定义与使用说明没有接",
         "历史存活时间与采样参数是代码默认值，线上的以配置为准"});
}
} // namespace replay
