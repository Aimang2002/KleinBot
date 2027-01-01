#ifndef TESTS_QUICK_MEMORY_SERVICE_H
#define TESTS_QUICK_MEMORY_SERVICE_H

#include "Memory/MemoryService.h"

#include <chrono>
#include <string>

// 长期记忆的后台线程线上半秒醒一次，关掉它也要等到下一次醒；每个用例都等半秒太久。
// 看积压的间隔照线上的来：不少用例靠“一次服务只补一轮”分辨补了几条
inline const MemoryPacing kQuickMemoryPacing{std::chrono::milliseconds(5)};

// 只是醒得勤，其余都用默认的长期记忆服务
struct QuickMemoryService : MemoryService
{
    QuickMemoryService(const std::string &dbPath, ConversationStore &conversations, Dock &dock,
                       const ModelRegistry &models, const Live<MemoryOptions> &options,
                       LearningBacklog *backlog = nullptr)
        : MemoryService(dbPath, conversations, dock, models, options, {}, backlog, noConversationId, {}, {},
                        kQuickMemoryPacing)
    {
    }
};

#endif // TESTS_QUICK_MEMORY_SERVICE_H
