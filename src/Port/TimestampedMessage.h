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
    int64_t id = 0;
    double relevance = 0.0;
};

#endif
