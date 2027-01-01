#ifndef TESTS_FAKE_JOINED_GROUPS_H
#define TESTS_FAKE_JOINED_GROUPS_H

#include "Port/JoinedGroupsPort.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 不连协议端的群列表：默认拿不到，要有群就填 list
class FakeJoinedGroups final : public JoinedGroupsPort
{
public:
    std::optional<std::vector<JoinedGroup>> fetch() override
    {
        ++fetches;
        return list;
    }
    std::string avatarUrl(std::uint64_t groupId) const override
    {
        return "https://avatar.test/" + std::to_string(groupId);
    }

    std::optional<std::vector<JoinedGroup>> list;
    std::size_t fetches = 0;
};

#endif // TESTS_FAKE_JOINED_GROUPS_H
