#ifndef GROUP_CONTEXT_SERVICE_H
#define GROUP_CONTEXT_SERVICE_H

/*
 * 群上下文服务（T7b）：白名单群的内容观察 + 被 @ 时的上下文装配。
 * 群上下文是"按需装配的派生上下文"——每次被 @ 从内容库现场选择、
 * 格式化（小材料直灌 / 大材料经摘要器），附在用户消息尾部，本轮
 * 结束即弃，不落 Person 不进长期记忆。
 *
 * 选择（人类联想的机械版）：触发消息作查询（复用长期记忆的
 * buildRecallQueryPlan/scoreRecallText），对群消息逐条打分 ×新近
 * 衰减取 top-K；必选集=水位线（最近5条）+信箱（@她/提她名字）+
 * 她自己的近期出站——并行话题与"B 的反驳"由此天然入选/落选，
 * 不做任何预分割。
 *
 * 话题跟进（意志层 v2）委托 EngagementService：观察入库喂会话、
 * @ 硬激活转发、她的出站计活动。本类只保留内容层职责。
 * 每行经 GroupLineFormat（与会话轮材料同一个格式化点），回复关系按全部缓冲画出。
 */
#include "GroupContextStore.h"
#include "GroupListService.h"
#include "../Port/BotIdentity.h"
#include "../utils/Live.h"
#include "../utils/WallClock.h"
#include "../Asset/ImageAsset.h"
#include "../Port/InboundMessage.h"
#include "../Port/OutboundMessage.h"
#include "../Port/MessageSenderPort.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct RecallQueryPlan;
class EngagementService;
class GlanceService;
class GroupReplyIndex;
class ImageAssetStore;

class GroupContextService
{
public:
    // summarizer：单次独立调用 seam（组合根适配 ChatService::buildOnce，
    // 测试注入 fake）；空/失败时装配退回截断原文。groupId 只用来给用量统计标明会话
    using Summarizer = std::function<std::string(const std::string &systemPrompt,
                                                  const std::string &userPrompt,
                                                  std::uint64_t groupId)>;

    // state：观察状态（总开关 + 监控群集）唯一真值来源，逐步查询以支持即时生效。
    // bot：组合根的活值（ADR-023），每次操作开头取一份快照（bot.name/aliases 重载即生效；
    // 已入库的她的发言保留当时的昵称，不回改）
    // clock：她发言的时刻按它记，别人的消息自己没带时间时也用它；空 = 系统时钟
    GroupContextService(GroupListService *state, const Live<BotIdentity> &bot,
                        GroupContextStore *store, MessageSenderPort *sender = nullptr,
                        WallClock clock = {});

    void setSummarizer(Summarizer summarizer) { this->summarizer = std::move(summarizer); }
    // 话题会话服务（组合根注入；观察入库/@ 激活/出站活动都喂给它）
    void setEngagement(EngagementService *engagement) { this->engagement = engagement; }
    // 群资产库（ADR-019）：入站图片在此入库，缓冲文本写 [image asset_id=…] 占位符而非
    // "[图片]"；出站生成图按本地路径反查占位符。可空 = 维持旧占位符行为
    void setSharedAssets(ImageAssetStore *assets) { this->sharedAssets = assets; }
    // 图片导入 seam（默认走 sharedAssets->importFromUrl；测试注入 fake 免网络）
    using ImageImporter = std::function<std::optional<ImageAsset>(std::uint64_t groupId,
                                                                   const std::string &url,
                                                                   std::int64_t messageId)>;
    void setImageImporter(ImageImporter importer) { this->imageImporter = std::move(importer); }
    // 群聊瞥视（R1.1）：入站图片入库并拿到 seq 后交给它异步写回描述；可空 = 不瞥视。
    // 她自己的出站图不瞥视
    void setGlance(GlanceService *glance) { this->glance = glance; }

    // 白名单群消息入库（@ 与非 @ 都算群内容）；worker 线程调用
    void observe(const InboundMessage &message);

    // Klein 自己的群聊出站入库（文本/占位符），Message::dispatch 调用。
    // correlationId：该投递的回执关联键（R0.2），回执到达后用它回填真实 message_id
    void recordOutbound(std::uint64_t groupId, const OutboundMessage &outbound,
                        const std::string &correlationId = {});

    // 被 @ 时的上下文装配：返回附在用户消息尾部的注记块；无相关内容返回空串。
    // speakers 非空时写入入选记录里的群友（不含她自己，去重升序）——取用（ADR-029）的“现场的人”
    std::string assemble(std::uint64_t groupId, const std::string &triggerText,
                         std::vector<std::uint64_t> *speakers = nullptr) const;

    // 被 @ 的这一句，按消息 ID 在群缓冲里认出来
    struct AskedMessage
    {
        std::string messageId;
        std::string text;
    };
    // 同上，另有两点不同（ADR-050）：没有检索词时（只发了 @、只有标点）必选的那几组照样带上；
    // asked 的正文已经是提问，不再重复，只留下它那一行的时刻、是谁、回复的是哪句，和提问里没有的标签
    std::string assembleAround(std::uint64_t groupId, const AskedMessage &asked,
                               std::vector<std::uint64_t> *speakers = nullptr) const;

    // 连续上下文里被 @ 时用（ADR-056）：和这句话对得上关键词的、这句话回复的，以及它们各自回复的那条，
    // 去掉已经在请求里的。水位线、信箱那些必选的不要：那会让几乎每次被 @ 都多带一段
    struct EarlierLines
    {
        std::string text; // 一条都没有时为空
        std::vector<std::int64_t> seqs;
        std::vector<std::uint64_t> speakers; // 群友，不含她自己
    };
    EarlierLines earlierRelated(const std::vector<GroupMessageRecord> &messages, const AskedMessage &asked,
                                const std::vector<std::int64_t> &alreadyShown) const;

    // 该群此刻是否在观察（总开关 + 监控集，实时查询以便即时生效）
    bool observingGroup(std::uint64_t groupId) const;

    // 这些人在群缓冲里最近一次的昵称快照（人物卡，ADR-032）；缓冲里没有的人不返回
    std::vector<std::pair<std::uint64_t, std::string>> nicknamesOf(
        std::uint64_t groupId, const std::vector<std::uint64_t> &ids) const;

    // @ 硬激活转发（Message 处理群 @ 时调用）：回答走既有回复路径，
    // 会话的开启/合并由 EngagementService 决定
    void onAtActivated(std::uint64_t groupId, const std::string &triggerText,
                       const std::string &triggerMessageId = {});
    // @ 回答已发出（Message 在这一轮确有出站时调用一次）：转给 EngagementService 记应答
    void onAtAnswered(std::uint64_t groupId);

    // [不回应] 标记检测（群聊收敛契约的抑制判据，Message 层调用）
    static bool isSuppressed(const std::string &replyText);

    // 群聊收敛契约（静态文本，作为 situationNote 进 system——行为约束归
    // system 的 D13 分工；常量保证管理员前缀缓存逐字稳定）
    static const char *groupConversationContract();

private:
    struct Scored
    {
        const GroupMessageRecord *record = nullptr;
        double score = 0.0;
    };

    // 和检索词对得上的，相关的在前，至多 kTopK 条。asked 那条不算
    static std::vector<Scored> relevantOf(const std::vector<GroupMessageRecord> &messages, const RecallQueryPlan &plan,
                                          std::optional<std::int64_t> asked);
    // 从全部缓冲里选出要带的，写成注记块。asked 是被 @ 的那一句的 seq：总是带上，不占必选的名额；空 = 不特别对待
    std::string selectAndFormat(const std::vector<GroupMessageRecord> &messages, const RecallQueryPlan &plan,
                                std::optional<std::int64_t> asked, std::vector<std::uint64_t> *speakers) const;
    // 每行经 GroupLineFormat（唯一的行格式化点）；replies 由全部缓冲构建，画出回复的是谁的哪句
    std::string formatRecords(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records,
                              const GroupReplyIndex &replies, std::int64_t watermarkTs) const;
    std::string digestRecords(const BotIdentity &bot, const std::vector<GroupMessageRecord> &records,
                              const GroupReplyIndex &replies) const;

    GroupListService *const state;
    const Live<BotIdentity> &botIdentity;
    GroupContextStore *const store;
    MessageSenderPort *const sender;
    Summarizer summarizer;
    EngagementService *engagement = nullptr;
    ImageAssetStore *sharedAssets = nullptr;
    ImageImporter imageImporter;
    GlanceService *glance = nullptr;
    const WallClock clock;
};

#endif // GROUP_CONTEXT_SERVICE_H
