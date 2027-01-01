#ifndef ONEBOT_JOINED_GROUPS_H
#define ONEBOT_JOINED_GROUPS_H

#include "../../Network/OneBotApiChannel.h"
#include "../../Port/JoinedGroupsPort.h"

// QQ 上她在哪些群里：get_group_list
class OneBotJoinedGroups final : public JoinedGroupsPort
{
public:
    explicit OneBotJoinedGroups(OneBotApiChannel &api);

    std::optional<std::vector<JoinedGroup>> fetch() override;
    std::string avatarUrl(std::uint64_t groupId) const override;

private:
    OneBotApiChannel &api;
};

#endif // ONEBOT_JOINED_GROUPS_H
