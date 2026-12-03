#ifndef TESTS_GROUP_CARD_FIXTURE_H
#define TESTS_GROUP_CARD_FIXTURE_H

// 群卡（ADR-036）接一个真实的长期记忆库（临时目录里的文件），与组合根同样的接法：属主固定为
// kGroupCardOwner，写入与清除让代数前进。on 关掉 = 长期记忆不可用 / memory.enabled 为假

#include "Memory/GroupCard.h"
#include "Memory/MemoryStore.h"

#include <cstdint>
#include <string>

struct GroupCardFixture
{
    explicit GroupCardFixture(const std::string &dbPath) : store(dbPath) {}

    MemoryStore store;
    bool on = true;
    std::uint64_t generation = 0;
    int writes = 0;
    GroupCards cards{backend()};

    GroupCardBackend backend()
    {
        GroupCardBackend value;
        value.enabled = [this] { return on; };
        value.slots = [this](const std::string &subject, const std::string &prefix)
        { return store.subjectSlots(kGroupCardOwner, subject, prefix); };
        value.set = [this](const SubjectSlotWrite &write)
        {
            ++writes;
            ++generation;
            return store.setSubjectSlot(kGroupCardOwner, write);
        };
        value.clear = [this](const std::string &subject)
        {
            ++generation;
            return store.clearSubject(kGroupCardOwner, subject);
        };
        value.generation = [this] { return generation; };
        value.namesInUse = [this](const std::string &prefix)
        { return store.predicatesInUse(kGroupCardOwner, "group:", prefix); };
        return value;
    }
};

#endif // TESTS_GROUP_CARD_FIXTURE_H
