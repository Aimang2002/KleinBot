#ifndef PERCEPTION_STORE_H
#define PERCEPTION_STORE_H

/*
 * 观察通道的亲密度落库（v2.4.1 T7）：affinity 表只存计数与原始 QQ 号
 * （用户定规 2026-09-15：不做伪名化，直接存原文）。
 * 自建连接但共用会话库文件；写只来自 pollingThread 的 flushDue，无并发写。
 */
#include "../Persistence/SqliteConnection.h"

#include <cstdint>
#include <string>
#include <vector>

struct AffinityDelta
{
    std::uint64_t userId = 0; // 原始 QQ
    std::uint64_t groupId = 0;
    long observedDelta = 0;
    long interactionDelta = 0;
    std::int64_t lastSeenTs = 0;
};

class PerceptionStore
{
public:
    explicit PerceptionStore(const std::string &dbPath);

    PerceptionStore(const PerceptionStore &) = delete;
    PerceptionStore &operator=(const PerceptionStore &) = delete;

    bool isOpen() const { return db != nullptr; }

    // 批量累加写入（UPSERT）：同 (user_id, group_id) 的计数累加而非覆盖
    void upsertBatch(const std::vector<AffinityDelta> &deltas);

private:
    SqliteConnection db;
};

#endif // PERCEPTION_STORE_H
