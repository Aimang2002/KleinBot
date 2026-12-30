#ifndef TIMESTAMPED_MESSAGE_H
#define TIMESTAMPED_MESSAGE_H

#include <cstdint>
#include <ctime>
#include <string>

struct TimestampedMessage
{
    std::string role;
    std::string content;
    time_t timestamp = 0;
    int64_t id = 0; // 会话库里的行号；0 = 没落库
    double relevance = 0.0;
    std::string origin; // 在哪个会话里说的（ADR-049）：不透明的会话标识，空 = 不知道
};

#endif
