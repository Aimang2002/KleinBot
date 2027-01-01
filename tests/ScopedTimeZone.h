#ifndef SCOPED_TIME_ZONE_H
#define SCOPED_TIME_ZONE_H

#include <cstdlib>
#include <ctime>
#include <optional>
#include <string>

// 测试期间换成指定时区，结束时还原：结果不能跟着跑测试的机器变
class ScopedTimeZone
{
public:
    explicit ScopedTimeZone(const char *zone)
    {
        if (const char *current = std::getenv("TZ"))
            previous = std::string(current);
        setenv("TZ", zone, 1);
        tzset();
    }
    ~ScopedTimeZone()
    {
        if (previous)
            setenv("TZ", previous->c_str(), 1);
        else
            unsetenv("TZ");
        tzset();
    }

private:
    std::optional<std::string> previous;
};

#endif // SCOPED_TIME_ZONE_H
