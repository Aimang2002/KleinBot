#ifndef JOINED_GROUPS_PORT_H
#define JOINED_GROUPS_PORT_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

// 她所在的一个群
struct JoinedGroup
{
    std::uint64_t groupId = 0; // 内部群编号，不为 0
    std::string name;          // 平台没给时为空
    long memberCount = 0;      // 平台没给时为 0
};

// 这个平台上她在哪些群里
class JoinedGroupsPort
{
public:
    virtual ~JoinedGroupsPort() = default;

    // 向平台问一次，会等网络，时限由实现定。没拿到（没连上、平台不支持）返回 nullopt，
    // 与“一个群都没有”（空列表）是两回事
    virtual std::optional<std::vector<JoinedGroup>> fetch() = 0;

    // 这个群的头像地址，没有就返回空串。只拼地址、不联网：不在列表里的群、从缓存重建时也要用
    virtual std::string avatarUrl(std::uint64_t groupId) const = 0;
};

#endif // JOINED_GROUPS_PORT_H
