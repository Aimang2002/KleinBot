#ifndef LEARNING_BACKLOG_H
#define LEARNING_BACKLOG_H

/*
 * 学习积压（ADR-037）：学习类的后台模型调用（群聊回想、私聊长期记忆提取）换过的模型都没成时，把这次
 * 发给模型的请求原样拷贝一份存进 learning_backlog 表——system 提示词、user 提示词、处理结果要用的上下文，
 * 重启不丢，之后原样重发；模型回了而结果没写进库的也存，带着回答，之后只补写（ADR-054）。
 * 存的是拷贝，不引用别处的内容，群聊缓冲过期不影响它；#重置上下文 删掉那个人的私聊积压，撤回对话
 * 删掉含有被撤回内容的那几条（由 MemoryService 按上下文里的来源号认），忘掉一个群（forget_guidance）删掉那个群的回想积压。
 * 规则（LearningBacklogRules）：存进来后每 10 分钟重试一次、至多 3 次；用完就等模型恢复——任何一次学习调用
 * 成功（不论哪一种、哪个群哪个人）就把所有积压重新排上、马上到点，由各自的服务一条一条补；存满 7 天丢弃。
 * 机制不懂各种学习：kind 区分种类、owner 是群号或 QQ 号，怎么重发、怎么处理结果由各自的服务决定。
 * 两个服务各自的线程都会用它，表操作都在自己的锁里。
 */
#include "SqliteConnection.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <vector>

struct LearningBacklogRules
{
    static constexpr std::int64_t kRetryIntervalSeconds = 10 * 60;   // 重试间隔
    static constexpr int kMaxRetries = 3;                            // 存进来后至多重试几次，用完等模型恢复
    static constexpr std::int64_t kMaxKeepSeconds = 7 * 24 * 3600;   // 存满这么久还没补上的丢弃
};

struct LearningBacklogEntry
{
    std::int64_t id = 0;
    std::string kind;
    std::uint64_t owner = 0; // 群号或 QQ 号
    std::string systemPrompt;
    std::string userPrompt;
    std::string contextJson;
    std::int64_t storedAt = 0;
    int failures = 0;            // 连续没成的次数（存进来那次 = 1；模型恢复后从 0 算）
    std::int64_t retryAfter = 0; // 下一次重发的时刻；0 = 重试用完，等模型恢复
};

class LearningBacklog
{
public:
    using Clock = std::function<std::int64_t()>; // 秒；空 = 系统时钟

    explicit LearningBacklog(const std::string &dbPath, Clock clock = {});
    LearningBacklog(const LearningBacklog &) = delete;
    LearningBacklog &operator=(const LearningBacklog &) = delete;

    bool open() const { return db != nullptr; }

    // 换过的模型都没成：把这次的请求原样存一份，10 分钟后第 1 次重试。返回编号；存不进返回 0
    std::int64_t store(const std::string &kind, std::uint64_t owner, const std::string &systemPrompt,
                       const std::string &userPrompt, const std::string &contextJson);
    // 这一种里有没有到点该重发的；最早到点的那一条
    bool hasDue(const std::string &kind);
    std::optional<LearningBacklogEntry> due(const std::string &kind);
    // 补上了，或里面有被撤回的内容：删掉。没删成返回 false（这条还会到点）
    bool done(std::int64_t id);
    // 换掉这条的上下文（模型已经回了、结果没写进去时，把回答一起存下，下次不用再问）；没写成返回 false
    bool updateContext(std::int64_t id, const std::string &contextJson);
    // 重发又没成：次数加一，还在 3 次重试以内排 10 分钟后，用完等模型恢复。返回这条现在的样子（已不在、或没记上时 id 为 0）
    LearningBacklogEntry failedAgain(std::int64_t id);
    // 模型恢复了（任何一次学习调用成功）：还没到点的、等恢复的全部马上到点，次数从头算。返回重新排上的条数
    std::size_t recovered();
    // 丢掉存满 7 天的，返回条数
    std::size_t expire();
    // #重置上下文、忘掉一个群：这个属主这一种的积压全删。返回删掉的条数（0 = 本来就没有）；没删成返回空
    std::optional<std::size_t> clearOwner(const std::string &kind, std::uint64_t owner);
    // 这一种的全部积压（按编号）；没读成返回空，和“一条都没有”不同：撤回时据此知道还有没有要删的
    std::optional<std::vector<LearningBacklogEntry>> list(const std::string &kind);

private:
    std::int64_t now() const;

    SqliteConnection db;
    std::mutex dbMutex;
    Clock clock;
};

#endif // LEARNING_BACKLOG_H
