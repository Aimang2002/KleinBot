#ifndef TOOLS_REPLAY_PRIVATE_REPLY_DUMP_H
#define TOOLS_REPLAY_PRIVATE_REPLY_DUMP_H

#include "ReplayDump.h"

#include <string>

namespace replay
{
struct PrivateDumpOptions
{
    bool splitConversations = false; // 按会话拆分打开后的样子装配（src/Message/ConversationSplit.h）
    // 假 = 场景里的认识不写进账本。同一道题两种各导一份，差的只有“[你的认识]”那一段
    bool knowledge = true;
};

/*
 * 有人私聊她一句，“本来要发给主模型的那一份请求”。
 *
 * 走真实的 Message::handleMessage → ChatService::reply，认识由真实的账本与 affect::knowledgeCardFor 挑。
 * 场景格式与已知差别见 README。返回的各项同 dumpAtReplyScene，kind 是 "private_reply"。
 * workDir：一个空的临时目录，库文件都建在里面；调用方负责删
 */
nlohmann::json dumpPrivateReplyScene(const nlohmann::json &scene, const std::string &workDir,
                                     PrivateDumpOptions options = {});
} // namespace replay

#endif // TOOLS_REPLAY_PRIVATE_REPLY_DUMP_H
