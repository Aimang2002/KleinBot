#ifndef GROUP_CONTEXT_STORE_H
#define GROUP_CONTEXT_STORE_H

/*
 * 群聊内容库（T7b，D7 修订版）：监控群的短时消息原文缓冲。
 * 上限：每群最近 300 条 + 24 小时 TTL（用户定规）；user_id 存原始 QQ
 * （用户定规 2026-09-15：不做伪名化），昵称随消息快照（摘要可读性）；
 * 永不进入长期记忆与日志。读路径走内存镜像（每群 deque），SQLite
 * 仅 write-through 落盘供重启恢复；写发生在 worker 观察路径。
 */

#include "../Persistence/SqliteConnection.h"

#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 一条群消息记录（内存镜像与落库行同构）
struct GroupMessageRecord
{
    std::int64_t seq = 0;            // 全局自增，群内时间序
    std::uint64_t groupId = 0;
    std::uint64_t userId = 0;        // 原始 QQ（Klein 自己的出站为 bot.id）
    std::string nickname;            // 发言人昵称/名片快照（或 "Klein"）
    std::string text;                // 原文或出站占位符（[图片]/[语音]…）
    std::int64_t timestamp = 0;
    bool mentionsBot = false;        // @bot 或正文含 bot 名字（信箱标记）
    bool isSelf = false;             // Klein 自己的出站
    std::string messageId;           // 原始 message_id（数字或字符串形态），回复链解析用
    std::string replyToMessageId;    // 被引用消息的原始 id，空为无引用
    // 仅自消息、仅内存：出站投递的 correlation_id，回执到达后据此回填 messageId
    // （R0.2）。不落库——重启后镜像里的自消息要么已有 messageId 要么永远没有
    std::string correlationId;
};

// 冷启动自学习状态（每群一行；EMA、武装期、当日计数的持久化形态。当日帽与冷却 2026-11-21 已去掉：
// 当日计数只计数不限制，cooldownUntil 列保留、现在总写 0）
struct EngagementColdRow
{
    double hourlyEma = -1.0;        // 每小时消息数 EMA；-1 = 未学习
    std::int64_t armedTs = 0;       // 武装期起算（首条消息）
    std::int64_t dayAnchor = 0;     // 当日计数的日界锚点（当天本地零点）
    int coldToday = 0;              // 今日冷启动尖峰命中次数（只计数）
    std::int64_t cooldownUntil = 0; // 原冷启动禁入截止；冷却已去掉，现在总写 0
};

class GroupContextStore
{
public:
    explicit GroupContextStore(const std::string &dbPath);

    GroupContextStore(const GroupContextStore &) = delete;
    GroupContextStore &operator=(const GroupContextStore &) = delete;

    bool isOpen() const { return db != nullptr; }

    // 追加一条消息（入站或 Klein 出站），返回 seq；群超上限时淘汰最旧并同步删库
    std::int64_t append(const GroupMessageRecord &record);

    // 自消息 message_id 回填（R0.2）：按 correlationId 找镜像里的自消息，补上协议端
    // 返回的真实 message_id（镜像 + 落库行）。返回 false = 找不到（已淘汰/从未登记）
    bool backfillMessageId(const std::string &correlationId, const std::string &messageId);

    // 改写一条记录的文本（R1.1 瞥视写回图片描述）：镜像 + 落库行。
    // 返回 false = 该群镜像里已无此 seq（已淘汰），不落库
    bool updateText(std::uint64_t groupId, std::int64_t seq, const std::string &text);
    // 读一条记录的当前文本（锁内拷贝）；已淘汰返回 nullopt
    std::optional<std::string> findText(std::uint64_t groupId, std::int64_t seq) const;

    // 删掉过了 24 小时的消息，定时线程周期调用；now 为 unix 秒。先删磁盘再动镜像：
    // 磁盘没删成就抛 std::runtime_error，镜像不动，下一轮再试
    void prune(std::int64_t now);

    // 某群当前镜像（时间序）；groupContext/选择器读路径，锁内快照拷贝
    std::vector<GroupMessageRecord> snapshot(std::uint64_t groupId) const;

    // 至今用到的最大编号，不分群；一条都没有时为 0
    std::int64_t latestSeq() const;

    // 冷启动自学习状态：启动时整表读入，状态变更时 UPSERT（低频）。没读成返回空，这时不要再存：
    // 从头学的那份会盖掉库里学了很久的
    std::optional<std::map<std::uint64_t, EngagementColdRow>> loadEngagementCold() const;
    void saveEngagementCold(std::uint64_t groupId, const EngagementColdRow &row);

private:
    SqliteConnection db;
    mutable std::mutex mutex;
    std::map<std::uint64_t, std::deque<GroupMessageRecord>> mirrors;
    std::int64_t nextSeq = 1;
    // 启动时没能把库里的行全读回来就为假，消息只存内存：不知道编号用到了哪里，接着写会撞上或改到旧的行。
    // 过期的行照样清。构造后不变
    bool writesMessages = false;
};

// 观察通道关着启动时没有 GroupContextStore，但以前存下的消息到期照样要删：只打开库、删过期的行，
// 不建库、不建表、不把内容读进内存。库或表不存在（从没打开过观察）时什么都不做；没删成同样抛异常
void pruneStoredGroupMessages(const std::string &dbPath, std::int64_t now);

#endif // GROUP_CONTEXT_STORE_H
