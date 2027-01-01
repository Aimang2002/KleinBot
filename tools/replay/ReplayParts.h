#ifndef TOOLS_REPLAY_PARTS_H
#define TOOLS_REPLAY_PARTS_H

// 会话轮（ReplayDump.cpp）、被 @（AtReplyDump.cpp）、私聊（PrivateReplyDump.cpp）三种导出共用的零件：读场景字段、
// 只记录不发出的模型出口、把请求写成导出格式。只给 tools/replay 内部用。

#include "ReplayDump.h"

#include "Memory/GroupCard.h"
#include "Memory/PersonCard.h"
#include "Port/ChatRequest.h"
#include "Port/LLMPort.h"
#include "Port/MessageSenderPort.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace replay
{
struct CapturedRequest
{
    std::string modelName;
    ChatRequest request;
};

// 只记录、不发出：回一个“没有开口”的空回复，这一轮照常收尾
class RecordingPort final : public LLMPort
{
public:
    explicit RecordingPort(std::vector<CapturedRequest> *captured) : captured(captured) {}

    ChatResponse request_chat(const ChatModel &, const std::string &modelName, const ChatRequest &request) override;
    VisionResponse request_vision(const ChatModel &, const std::string &, const std::string &,
                                  const std::string &) override;
    ImageResponse request_image(const ChatModel &, const std::string &, const std::string &) override;

private:
    std::vector<CapturedRequest> *captured;
};

class NullSender final : public MessageSenderPort
{
public:
    void deliver(OutboundDelivery) override {}
};

std::string textOf(const nlohmann::json &object, const char *key, const std::string &fallback = {});
std::uint64_t userOf(const nlohmann::json &object);
void writeFile(const std::string &path, const std::string &text);

// 场景的 group_card 与某个人的 names（称呼）、notes（备注）：都走线上那套写卡规则，写不进去就抛 DumpError。
// names 的一条是带 slot、text 的对象；notes 的一条可以是一句话，也可以是带 text 的对象。对象里可以写
// others_may_know（真假），不写 = 没标（拆分打开之前记的）。originOf 从那个对象看出它是在哪个会话里记的，不给 = 都算不知道
using EntryOriginOf = std::function<std::string(const nlohmann::json &entry, std::uint64_t person)>;
void writeGroupCard(const nlohmann::json &scene, GroupCards &cards);
void writePersonCard(const nlohmann::json &person, PersonCards &cards, const EntryOriginOf &originOf = {});

// 场景的 knowledge 写进认识账本（dbPath 里的表要已经建好）。here / user 是旧认识挂着的群与人
void seedKnowledge(const nlohmann::json &scene, const std::string &dbPath, std::int64_t at);

nlohmann::json messagesJson(const ChatRequest &request);
nlohmann::json toolsJson(const std::vector<std::string> &schemas);
nlohmann::json samplingJson(const ChatRequest &request);
// 一次请求的 system / messages / tools / sampling
nlohmann::json requestJson(const ChatRequest &request);
// 这一轮是不是原样接着上一轮：system 与工具表一字不差，消息以上一轮的全部消息开头
bool continues(const nlohmann::json &previous, const nlohmann::json &next);
} // namespace replay

#endif // TOOLS_REPLAY_PARTS_H
