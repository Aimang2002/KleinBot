#ifndef USERSESSIONSERVICE_H
#define USERSESSIONSERVICE_H

#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include "DefaultPersona.h"
#include "Person.hpp"
#include "../ModelRegistry/ModelRegistry.h"
#include "../ModelRegistry/ChatModel.h"
#include "../Port/BotIdentity.h"
#include "ChatOptions.h"
#include "../Port/ChatRequest.h"
#include "../utils/Live.h"
#include "../utils/WallClock.h"

class ConversationStore;
class MemoryService;
class ImageAssetStore;

// 这个用户现在用哪个模型：手动选过（#切换模型）用自己选的，没选过跟随当前默认模型
// （用户定规 2026-11-15：默认模型改了老用户跟）。手动选的模型后来从注册表删掉时，
// UserSessionService 会清空 current_model、回落当前默认模型并记一次 WARNING；
// 请求装配与查询当前模型（#查询模型 / get_current_model）都经该服务，二者一致
inline std::string resolveModelName(const Person &person, const ChatOptions &chat)
{
    return person.current_model.value_or(chat.defaultModel);
}

struct ChatCallBundle
{
    ChatModel model;
    std::string model_name;
    ChatRequest request;
    // 本次构造时锚点前移、被移出窗口的原文（"用户: …"/"<bot.name>: …"每行一条）；
    // 锚点未动时为空。由 ChatService 在锁外交杂务模型合并进滚动摘要
    std::string evicted_lines;
    // 构造时 Person::context_digest 的快照（可能为空）
    std::string digest_before;
};

// 装配一次请求时历史与人格各取谁的，两者可以不是同一个人
struct RequestSources
{
    std::optional<uint64_t> historyOf; // 历史、滚动摘要与裁切锚点；空 = 不带历史，由调用方自己放
    uint64_t personaOf = 0; // 人格与所选模型
};

class UserSessionService
{
public:
    // persona：默认人格，没自己设过人格的人用它，每次装配请求时现读，原文直接作为 system prompt
    //（人格编译链路已于 2026-09-18 移除）
    // chat、bot：活值（ADR-023），每次操作开头在业务锁外各取一份快照，重载后下一次操作即用新值
    //（bot 只用名字：滚动摘要里她的发言人标签；id、manager_id 只能重启）
    // clock：历史行的时间与历史有没有过期按它算；空 = 系统时钟
    UserSessionService(const ModelRegistry &mr, ConversationStore &store, const Live<BotIdentity> &bot,
                       const Live<ChatOptions> &chat, const DefaultPersona &persona,
                       WallClock clock = {});
    void setMemoryService(MemoryService *service);
    void setImageAssetStore(ImageAssetStore *store);
    // 彻底重置一个人之后调用：别处还留着这个人的内容时，在这里跟着清。启动线程前设置一次
    void setPersonForgotten(std::function<void(uint64_t user_id)> forgotten) { this->personForgotten = std::move(forgotten); }
    void ensureUserExists(const uint64_t user_id);
    // 以前和这个人说过话没有：私聊、群里都算，重置过对话也算。
    // 查不出来时按说过算——她宁可不提，也不能对老朋友说“第一次聊”
    bool hasTalkedBefore(uint64_t user_id);
    // 轻重置（#重置对话）：清空内存镜像并把上下文起点落库，
    // SQLite 原始历史、长期记忆和图片资源保留，旧话题仍可召回
    void resetChat(const uint64_t user_id);
    // 彻底重置（#重置上下文）：内存、SQLite 原始历史、长期记忆和图片资源全删。有一样没删成返回假，其余照删
    bool resetContext(const uint64_t user_id);
    // 当前生效的模型名（resolveModelName）：手动选过的，或当前默认模型
    std::string getModelName(uint64_t user_id);
    void setPersonality(const uint64_t user_id, const std::string &Personality);
    // 清掉自己设的人格，跟随默认人格，并开始新话题
    void resetPersonality(const uint64_t user_id);
    void switchModel(const uint64_t user_id, const std::string &modelName);
    // 撤回最后一轮。库里的行没删成时什么都不动，返回的话会说明没删成
    std::string removePreviousContext(const uint64_t user_id);
    // origin：在哪个会话里说的，不透明，空 = 不知道。只随这一行存下，不影响上下文
    int64_t appendMessage(const uint64_t user_id, const std::string &role, const std::string &content,
                          const std::string &origin = {});
    Person getUserConfig(const uint64_t user_id);
    // 私聊上下文 token 水位（2026-11-08，取代 40/20 条）：窗口（含滚动摘要）累计超过
    // 高水位时，锚点一次性前移到"从该点到末尾 ≤ 低水位"的位置
    static constexpr std::size_t kContextHighTokens = 32000;
    static constexpr std::size_t kContextLowTokens = 16000;
    // trimWindow=false：只装配人格/超参数/当前窗口，不前移锚点、不产出 evicted_lines。
    // 供 replyInCharacter/requestInCharacter 这类自带 history 的调用——它们丢弃窗口，
    // 若在这里前移锚点，被移出的那段就永远进不了摘要
    // serviceContract=false：人格之后不追加服务契约（经历层 E1：计划 v2 生效时的群聊轮；
    // 私聊与其余调用一律保持默认 true）
    std::optional<ChatCallBundle> buildChatRequest(const RequestSources &sources, bool trimWindow = true,
                                                   bool serviceContract = true);
    // 历史与人格都取同一个人的
    std::optional<ChatCallBundle> buildChatRequest(uint64_t user_id, bool trimWindow = true,
                                                   bool serviceContract = true)
    {
        return buildChatRequest(RequestSources{user_id, user_id}, trimWindow, serviceContract);
    }
    // 滚动摘要读写（持锁）；只在内存，重启即空
    void setContextDigest(uint64_t user_id, const std::string &digest);
    std::string getContextDigest(uint64_t user_id);
    // 这个人在某个会话里最近一行是什么时候说的；没有这样的行、或没给会话标识时为空
    std::optional<time_t> lastMessageTime(uint64_t user_id, const std::string &origin);
    // 这个人在某个会话里最近说的至多 count 句，从早到晚，存下时什么样就什么样。
    // 重置之前的不算；过了存活时间、移出窗口的照算，这里问的是他怎么说话，不是请求里带了什么
    std::vector<std::string> recentLines(uint64_t user_id, const std::string &origin, std::size_t count);
    // 现在这段上下文里最早那句话的时间，重置之后从新的第一句算。
    // 一句都没有、或启动时之前的对话没读出来（不知道从哪开始）时为空
    std::optional<time_t> contextStartTime(uint64_t user_id);

private:
    std::mutex mutex_message;
    std::unique_ptr<std::unordered_map<uint64_t, Person>> user_messages; // key = QQ,second = 用户信息

private:
    void ensureUserExistsUnlock(const uint64_t user_id);
    Person createDefaultPerson(const uint64_t user_id);
    // 从头开始一段新对话：清空镜像与摘要，旧话题留在库里，重启也不读回
    void startNewTopicUnlock(uint64_t user_id, Person &person);
    // 实际会用的模型（resolveModelName 的运行期版本）：手动选的模型已不在注册表时
    // 清空 current_model、回落当前默认模型并 LOG_WARNING 一次，此后跟随默认
    std::string resolveModelNameUnlock(uint64_t user_id, Person &person,
                                       const ChatOptions &chat);
    const ModelRegistry &registry;
    const Live<BotIdentity> &botIdentity;
    const Live<ChatOptions> &chatOptions;
    const DefaultPersona &defaultPersona;
    ConversationStore &store;
    MemoryService *memoryService = nullptr;
    ImageAssetStore *imageAssetStore = nullptr;
    std::function<void(uint64_t user_id)> personForgotten;
    const WallClock clock;
};

#endif // USERSESSIONSERVICE_H
