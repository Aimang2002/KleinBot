#ifndef TOOLS_REPLAY_AT_REPLY_DUMP_H
#define TOOLS_REPLAY_AT_REPLY_DUMP_H

#include "ReplayDump.h"

#include <string>

namespace replay
{
/*
 * 群里有人 @ 她之后，“本来要发给主模型的那一份请求”。
 *
 * 走真实的 Message::handleMessage → ChatService::reply：群背景由 GroupContextService 选，提问者的会话历史、
 * 滚动摘要、自动召回由 UserSessionService 与 MemoryService 从库里取。场景格式与已知差别见 README。
 *
 * 返回 {"scene_id", "kind":"at_reply", "model", "system", "messages", "tools", "sampling",
 *       "digest_requests":[{"system","user"}…], "notes"}。
 * workDir：一个空的临时目录，库文件都建在里面；调用方负责删。
 * splitConversations：按会话拆分打开后的样子装配（src/Message/ConversationSplit.h）
 */
nlohmann::json dumpAtReplyScene(const nlohmann::json &scene, const std::string &workDir,
                                bool splitConversations = false);
} // namespace replay

#endif // TOOLS_REPLAY_AT_REPLY_DUMP_H
