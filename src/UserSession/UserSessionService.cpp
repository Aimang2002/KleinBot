#include "UserSessionService.h"
#include "../Log/Log.h"
#include "../Persistence/ConversationStore.h"
#include "../Memory/MemoryService.h"
#include "../Asset/ImageAssetStore.h"
#include "../utils/Encoding.h"
#include "../utils/TextTokenize.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
// 服务契约（D13）：助手优先、人格其次。固定追加在人格之后——职责归代码，
// 人格归 soul.md/#设置人格；措辞与具体角色解耦，自定义人格同样被契约包裹
// 服务契约（D13）：助手优先、人格其次。固定追加在人格之后——职责归代码，
// 人格归 soul.md/#设置人格；措辞与具体角色解耦，自定义人格同样被契约包裹。
// 契约只定职责分工，不压制人格声线（用户定规 2026-09-18：嵌入 prompt 不得
// 覆盖 soul.md 的发挥）——需要严谨时也用人格自己的方式严谨
const char *const kServiceContractFrame =
    "\n\n[服务契约] 你首先是部署者的助手："
    "对方的消息需要专业知识、事实检索或任务执行时，严谨、准确、简短，"
    "优先调用工具获取证据——即使是工作状态，说话的声线也还是你自己的。"
    "对方在闲聊、倾诉或玩闹时，你就是以上人格所定义的角色，按其方式自由表达。"
    "判断依据只有一个：对方这条消息需要什么。"
    "对方的言行让你困惑、意图不明时，先自然地问清楚对方想做什么，不要替对方猜测。"
    "对方打招呼、寒暄或刚加上好友发来第一句话时，直接回应对方说的内容，"
    "不要以自我介绍开场；介绍自己仅在对方问起或系统注记标明首次接触时顺带进行。";

}

namespace
{
// soul.md 缺失或为空时的内置默认人格（名字取本次操作的快照）
std::string defaultPersonality(const BotIdentity &bot)
{
    return "你是" + bot.name + "，部署者的AI助手。";
}
}

UserSessionService::UserSessionService(const ModelRegistry &mr, ConversationStore &store,
                                       const Live<BotIdentity> &bot, const Live<ChatOptions> &chat,
                                       const std::string &soulFile, WallClock clock)
    : registry(mr), botIdentity(bot), chatOptions(chat),
      user_messages(std::make_unique<std::unordered_map<uint64_t, Person>>()),
      soul_file(soulFile), store(store), clock(orSystemClock(std::move(clock)))
{
}

void UserSessionService::setMemoryService(MemoryService *service)
{
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->memoryService = service;
}

void UserSessionService::setImageAssetStore(ImageAssetStore *store)
{
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->imageAssetStore = store;
}

Person UserSessionService::createDefaultPerson(const uint64_t user_id, const BotIdentity &bot)
{
    Person person;
    // 优先恢复持久化的人格（#设置人格），没有记录或没读成再回退 soul.md 默认人格；库里那份不动
    person.system_prompt = this->store.loadPersona(user_id).value_or("");
    if (person.system_prompt.empty())
        person.system_prompt = this->loadSoulFallback(bot);
    // 模型不在这里复制：current_model 留空 = 跟随默认模型，见 resolveModelName

    return person;
}

std::string UserSessionService::loadSoulFallback(const BotIdentity &bot) const
{
    std::ifstream input(this->soul_file);
    if (!input.is_open())
    {
        LOG_WARNING("默认人格文件缺失：" + this->soul_file + "，使用内置默认人格");
        return defaultPersonality(bot);
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const std::string content = buffer.str();
    if (!utils::isValidUtf8(content))
        LOG_WARNING("默认人格文件不是 UTF-8，不合法的字节已换成替换符，请另存为 UTF-8：" + this->soul_file);
    const std::string soul = utils::trim(utils::toValidUtf8(content));
    if (soul.empty())
    {
        LOG_WARNING("默认人格文件为空：" + this->soul_file + "，使用内置默认人格");
        return defaultPersonality(bot);
    }
    return soul;
}

void UserSessionService::ensureUserExistsUnlock(const uint64_t user_id, const BotIdentity &bot)
{
    // 找到用户
    if (user_messages->find(user_id) != user_messages->end())
        return;

    Person p = this->createDefaultPerson(user_id, bot);
    // 冷启动只读回上下文起点之后的消息：轻重置留下的旧话题行
    // 留在库里供召回，但不再进入内存镜像和模型窗口
    std::optional<std::vector<TimestampedMessage>> history;
    if (const std::optional<int64_t> start = this->store.contextStartId(user_id))
        history = this->store.loadFrom(user_id, *start);
    // 起点或对话没读成：不知道哪些已经被重置掉，宁可一句都不带
    p.history_unread = !history;
    if (history)
        p.user_chatHistory = std::move(*history);
    else if (this->store.isOpen())
        LOG_ERROR("用户 " + std::to_string(user_id) + " 之前的对话没读出来，这次从空开始；库里的不动");
    this->user_messages->emplace(user_id, p);
}

void UserSessionService::ensureUserExists(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
}

bool UserSessionService::hasTalkedBefore(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    // 先看内存：没能落库的话只在这里有
    if (!this->user_messages->find(user_id)->second.user_chatHistory.empty())
        return true;
    return this->store.hasMessages(user_id).value_or(true);
}

void UserSessionService::resetChat(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    // 长期记忆不受重置影响——它以对话轮次为源，与 system_prompt 正交
    this->startNewTopicUnlock(user_id, this->user_messages->find(user_id)->second);
}

void UserSessionService::startNewTopicUnlock(const uint64_t user_id, Person &person)
{
    // 最后几条可能没落库（id 为 0），所以取最大的行号；一条都没落库时原来的起点不变
    int64_t lastSavedId = 0;
    for (const TimestampedMessage &message : person.user_chatHistory)
        lastSavedId = std::max(lastSavedId, message.id);
    // 库里还有没读出来的，内存里看不到它们的行号：起点越过用过的最大行号，重启后它们才不会又冒出来
    if (person.history_unread)
        lastSavedId = std::max(lastSavedId, this->store.latestId());
    if (lastSavedId > 0)
        this->store.setContextStartId(user_id, lastSavedId + 1);
    person.user_chatHistory.clear();
    person.history_anchor = 0;
    person.context_digest.clear();
}

bool UserSessionService::resetContext(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::unique_lock<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    auto user = this->user_messages->find(user_id);
    // 彻底重置会删除之前的所有信息，但不包括人格信息
    user->second.user_chatHistory.clear();
    user->second.history_anchor = 0;
    user->second.context_digest.clear();
    bool cleared = this->store.clearUser(user_id); // 同步清库
    // 行没删成时起点不能归零，不然重启后连更早重置掉的也读回来
    if (cleared)
        this->store.setContextStartId(user_id, 0);
    if (this->memoryService != nullptr)
        cleared = this->memoryService->clearUser(user_id) && cleared;
    if (this->imageAssetStore != nullptr)
        cleared = this->imageAssetStore->clearUser(user_id) && cleared;
    // 人格回归手动人格/soul.md 原文；手动人格保留（#设置人格 的明确意志）
    // 没读成就不知道 TA 设没设过：保持现在用的，不换掉 TA 设置的人格
    if (const std::optional<std::string> persona = this->store.loadPersona(user_id))
        user->second.system_prompt = persona->empty() ? this->loadSoulFallback(*bot) : *persona;
    lock.unlock();
    if (this->personForgotten)
        this->personForgotten(user_id);
    return cleared;
}

std::string UserSessionService::resolveModelNameUnlock(uint64_t user_id, Person &person,
                                                       const ChatOptions &chat)
{
    // 手动选的模型后来从注册表删掉：清空选择、回落当前默认模型，只提示一次。
    // 默认模型本身也未注册时不在这里报错，仍由 buildChatRequest 按原逻辑返回失败
    if (person.current_model.has_value() && !person.current_model->empty() &&
        !this->registry.find(*person.current_model))
    {
        LOG_WARNING("用户 " + std::to_string(user_id) + " 手动选择的模型 " +
                    *person.current_model + " 已不在模型注册表中，已回落当前默认模型 " +
                    chat.defaultModel + "；current_model 已清空，此后跟随默认模型");
        person.current_model.reset();
    }
    return resolveModelName(person, chat);
}

std::string UserSessionService::getModelName(uint64_t user_id)
{
    const Live<ChatOptions>::Snapshot chat = this->chatOptions.get();
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    return resolveModelNameUnlock(user_id, this->user_messages->find(user_id)->second, *chat);
}

void UserSessionService::setPersonality(const uint64_t user_id, const std::string &Personality)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    auto user = this->user_messages->find(user_id);
    user->second.system_prompt = Personality;
    this->store.savePersona(user_id, Personality);
}

void UserSessionService::resetPersonality(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    auto user = this->user_messages->find(user_id);
    this->store.clearPersona(user_id);
    // 每次重读 soul.md：管理员改默认人格后，#人格还原 无需重启即可生效
    user->second.system_prompt = this->loadSoulFallback(*bot);
    // 人格切换即新对话起点，否则旧人格口吻的上下文会压在新人格上
    this->startNewTopicUnlock(user_id, user->second);
}

void UserSessionService::switchModel(const uint64_t user_id, const std::string &newModel)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    this->user_messages->find(user_id)->second.current_model = newModel;
}

std::string UserSessionService::removePreviousContext(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> lock(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    Person &person = this->user_messages->find(user_id)->second;
    std::vector<TimestampedMessage> &history = person.user_chatHistory;

    const auto lastUser = std::find_if(history.rbegin(), history.rend(),
                                       [](const TimestampedMessage &message) { return message.role == "user"; });
    if (lastUser == history.rend())
        return "没有上下文！";
    const auto firstRemoved = std::prev(lastUser.base());
    const auto firstSaved = std::find_if(firstRemoved, history.end(),
                                         [](const TimestampedMessage &message) { return message.id > 0; });
    const int64_t firstSavedId = firstSaved == history.end() ? 0 : firstSaved->id;

    // 先删库再动内存：没删成就什么都不动，不能说已经删了
    if (firstSavedId > 0 && !this->store.removeFrom(user_id, firstSavedId))
        return "上条对话没有删成，请稍后再试。";
    history.erase(firstRemoved, history.end());
    person.history_anchor = std::min(person.history_anchor, history.size());
    // 都没落库（0）时也要告诉长期记忆：那几句可能还在等着提取
    if (this->memoryService != nullptr)
        this->memoryService->removeBySourceFrom(user_id, firstSavedId);
    if (this->imageAssetStore != nullptr && firstSavedId > 0)
        this->imageAssetStore->removeByConversationFrom(user_id, firstSavedId);
    return "上条对话已被删除！";
}

int64_t UserSessionService::appendMessage(const uint64_t user_id, const std::string &role, const std::string &content,
                                          const std::string &origin)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    const time_t ts = this->clock();
    // 锁内：先改内存，再写库，保证两者一致；行 id 回填镜像，
    // 供 resetChat 计算上下文起点边界
    auto &history = this->user_messages->find(user_id)->second.user_chatHistory;
    history.push_back({role, content, ts});
    const int64_t id = this->store.append(user_id, role, content, ts, origin);
    history.back().id = id;
    history.back().origin = origin;
    return id;
}

Person UserSessionService::getUserConfig(const uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    return this->user_messages->find(user_id)->second;
}

void UserSessionService::setContextDigest(uint64_t user_id, const std::string &digest)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    this->user_messages->find(user_id)->second.context_digest = digest;
}

std::string UserSessionService::getContextDigest(uint64_t user_id)
{
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(user_id, *bot);
    return this->user_messages->find(user_id)->second.context_digest;
}

std::optional<time_t> UserSessionService::lastMessageTime(uint64_t user_id, const std::string &origin)
{
    return this->store.lastTimestamp(user_id, origin);
}

std::optional<ChatCallBundle> UserSessionService::buildChatRequest(const RequestSources &sources,
                                                                   bool trimWindow,
                                                                   bool serviceContract)
{
    // 本次装配用的配置快照：模型解析、采样参数、存活时间都取这一份（ADR-023）。
    // 在业务锁外取，活值的锁不与 mutex_message 嵌套
    const Live<ChatOptions>::Snapshot chat = this->chatOptions.get();
    const Live<BotIdentity>::Snapshot bot = this->botIdentity.get();
    std::lock_guard<std::mutex> locker(this->mutex_message);
    this->ensureUserExistsUnlock(sources.personaOf, *bot);
    Person &personaOwner = this->user_messages->find(sources.personaOf)->second;

    // 模型查找：手动选的模型已被删掉时先回落默认模型；仍然找不到才返回 nullopt，让上层报错
    const std::string modelName = resolveModelNameUnlock(sources.personaOf, personaOwner, *chat);
    std::optional<ChatModel> model = registry.find(modelName);
    if (!model)
    {
        LOG_ERROR("模型未注册：" + modelName);
        return std::nullopt;
    }

    ChatCallBundle result;
    result.model = std::move(*model);
    result.model_name = modelName;

    // 超参数 + system_prompt：人格 + 服务契约（契约总是包裹在人格外层，含自定义人格）
    // 采样参数取本次快照：温度/惩罚项是全局口味，重载后下一次请求即对所有用户生效
    // 经历层 E1：计划 v2 生效的群聊轮不追加服务契约（serviceContract=false），由每轮计划取代
    result.request.system_prompt =
        serviceContract ? personaOwner.system_prompt + kServiceContractFrame : personaOwner.system_prompt;
    result.request.temperature = chat->temperature;
    result.request.frequency_penalty = chat->frequencyPenalty;
    result.request.presence_penalty = chat->presencePenalty;
    if (!sources.historyOf)
        return result;
    this->ensureUserExistsUnlock(*sources.historyOf, *bot);
    Person &historyOwner = this->user_messages->find(*sources.historyOf)->second;

    // ===== 上下文窗口裁切（token 水位 + 滚动摘要，2026-11-08） =====
    //   1. 丢弃超过存活时间的旧消息（仅在缓存已冷的场景生效，
    //      供应商缓存 TTL 只有几分钟，隔天返回时缓存本来就失效）
    //   2. 高低水位裁切（按 utils::estimateTokens 估算）：history_anchor 记录当前
    //      窗口在完整历史里的起始下标。窗口（含滚动摘要）累计未超过高水位
    //      kContextHighTokens 时锚点不动，历史头部逐字节稳定，供应商前缀缓存才能
    //      跨请求命中；越过高水位时把锚点一次性前移到"从该点到末尾（含摘要）
    //      ≤ 低水位 kContextLowTokens"的最小下标，落在 assistant 上则后挪到下一条
    //      user（窗口以用户发言开头），在截断那一轮付一次全量缓存 miss，随后前缀
    //      重新稳定。锚点必须持久在 Person 里：若按"存活总量是否超限"逐次判断，
    //      完整历史只增不减，首次截断后每一轮都会重新触发，退化为逐轮滑动的滑窗
    //   3. 被移出窗口的那段原文格式化进 bundle.evicted_lines，由 ChatService 在锁外
    //      交杂务模型合并进 Person::context_digest（不在锁内调模型）
    // 注意：裁切不回写 user_chatHistory，原始历史保持完整
    const time_t now = this->clock();
    const time_t survival = chat->messageSurvivalSeconds;

    const std::vector<TimestampedMessage> &history = historyOwner.user_chatHistory;
    // 窗口里各条在 history 中的下标：锚点之后、没过期的。时间不保证递增，所以逐条看
    std::vector<std::size_t> window;
    for (std::size_t index = historyOwner.history_anchor; index < history.size(); ++index)
        if (history[index].timestamp + survival >= now)
            window.push_back(index);
    result.digest_before = historyOwner.context_digest;

    std::size_t cut = 0; // 窗口里前 cut 条这次移出去
    if (trimWindow && !window.empty())
    {
        const std::size_t digestTokens = utils::estimateTokens(historyOwner.context_digest);
        std::size_t windowTokens = digestTokens;
        for (const std::size_t index : window)
            windowTokens += utils::estimateTokens(history[index].content);
        if (windowTokens > kContextHighTokens)
        {
            // 从末尾往前累计，找"到末尾 ≤ 低水位"的最小下标
            std::size_t suffixTokens = digestTokens;
            cut = window.size();
            while (cut > 0)
            {
                const std::size_t tokens = utils::estimateTokens(history[window[cut - 1]].content);
                if (suffixTokens + tokens > kContextLowTokens)
                    break;
                suffixTokens += tokens;
                --cut;
            }
            // 最后一条单独就超过低水位时至少保住它
            if (cut >= window.size())
                cut = window.size() - 1;
            // 窗口以用户发言开头；后面没有 user 时保持原位
            std::size_t userCut = cut;
            while (userCut < window.size() && history[window[userCut]].role != "user")
                ++userCut;
            if (userCut < window.size())
                cut = userCut;
            for (std::size_t position = 0; position < cut; ++position)
            {
                const TimestampedMessage &message = history[window[position]];
                std::string line = message.content;
                std::replace(line.begin(), line.end(), '\n', ' ');
                result.evicted_lines +=
                    (message.role == "user" ? std::string("用户") : bot->name) + ": " + line + "\n";
            }
            historyOwner.history_anchor = window[cut];
        }
    }
    for (std::size_t position = cut; position < window.size(); ++position)
        result.request.history.push_back({history[window[position]].role, history[window[position]].content});

    return result;
}
