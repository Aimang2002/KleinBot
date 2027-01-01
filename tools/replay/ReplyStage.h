#ifndef TOOLS_REPLAY_REPLY_STAGE_H
#define TOOLS_REPLAY_REPLY_STAGE_H

// 回复一句话要的整套：人格、会话、长期记忆、对话、人物卡，接法同组合根。
// 群里被 @（AtReplyDump.cpp）与私聊（PrivateReplyDump.cpp）的导出共用。只给 tools/replay 内部用。

#include "ReplayParts.h"

#include "Asset/ImageAssetStore.h"
#include "ChatService/ChatService.h"
#include "Command/CommandRegistry.h"
#include "Memory/MemoryService.h"
#include "Memory/PersonCard.h"
#include "Message/MessageOptions.h"
#include "ModelApiCaller/Dock.hpp"
#include "Persistence/ConversationStore.h"
#include "Port/BotIdentity.h"
#include "Port/Conversation.h"
#include "Tool/ToolRegistry.h"
#include "UserSession/DefaultPersona.h"
#include "UserSession/UserSessionService.h"
#include "utils/Live.h"
#include "utils/WallClock.h"

#include <cstdint>
#include <string>
#include <vector>

namespace replay
{
// 场景里可以不写的数组：没写就当空数组
nlohmann::json listOf(const nlohmann::json &object, const char *key);
std::string requiredText(const nlohmann::json &object, const char *key, const std::string &where);
// ts 是相对触发那一刻（她被 @，或私聊里对方说这一句）的秒数，所以不能大于 0；同一个数组里从早到晚排
std::int64_t offsetOf(const nlohmann::json &row, std::int64_t previous, const std::string &where);
constexpr std::int64_t kEarliestOffset = INT64_MIN;
// 会话标识的写法与线上相同
std::string conversationIdOf(ConversationKind kind, std::uint64_t number);

class ReplyStage
{
public:
    // workDir：一个空的临时目录，库文件都建在里面。splitConversations：按会话拆分打开后的样子装配
    ReplyStage(const nlohmann::json &scene, const std::string &workDir, bool splitConversations);
    ~ReplyStage() { memory.shutdown(); }

    // 第一次发给主模型的请求写成导出格式；没有请求、摘要和场景写的对不上时抛 DumpError。
    // 场景写了 context_digest 就该触发滚动摘要；usesDigest 为假 = 这条路不读个人会话，不该触发
    nlohmann::json firstRequest(const std::string &kind, bool usesDigest, const nlohmann::json &notes);

    const std::string sceneId;
    const nlohmann::json asker; // 她在回答谁
    const std::uint64_t askerId;
    const std::int64_t triggerTime;
    std::int64_t now = triggerTime; // 场景时钟，可以往后拨
    const WallClock clock = [this] { return now; };

    // ---- 库里已有的东西：先写好再起服务，和线上重启后读库是同一条路 ----
    struct Files
    {
        Files(const nlohmann::json &scene, const ReplyStage &stage, const std::string &workDir);
        const std::string db;
        const std::string soul;
        const std::string facts;
        const std::string models;
        const std::string images;
    };
    const MessageOptions messageOptions;
    const Files files;
    const Live<BotIdentity> identity;
    const Live<MessageOptions> liveMessage;

    // ---- 模型出口：只记录，不发出 ----
    std::vector<CapturedRequest> captured;
    const Live<DockOptions> network;
    ModelRegistry registry;
    Dock dock;

    // ---- 会话、长期记忆、对话 ----
    ConversationStore conversations;
    const Live<MemoryOptions> liveMemory;
    MemoryService memory;
    const Live<ChatOptions> liveChat;
    const DefaultPersona defaultPersona;
    UserSessionService sessions;
    PersonCards personCards;
    ToolRegistry tools;
    ChatService chat;

    // ---- 出口与命令 ----
    NullSender sender;
    ImageAssetStore images;
    CommandRegistry commands;

private:
    const std::string digestAnswer; // 合并摘要的模型调用换成场景里写好的回答
    nlohmann::json digestRequests = nlohmann::json::array(); // 要它合并的材料，里面也有个人会话的原文
};
} // namespace replay

#endif // TOOLS_REPLAY_REPLY_STAGE_H
