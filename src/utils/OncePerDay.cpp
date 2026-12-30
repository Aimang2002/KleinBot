#include "OncePerDay.h"

#include "LocalDate.h"

OncePerDay::OncePerDay(int hour, std::time_t startedAt) : hour(hour)
{
    if (localTimeOf(startedAt).tm_hour >= hour)
        lastDay = localDateIsoOf(startedAt);
}

bool OncePerDay::takeDue(std::time_t now)
{
    const std::string today = localDateIsoOf(now);
    if (today == lastDay)
        return false;
    if (today < lastDay)
    {
        lastDay = today;
        return false;
    }
    if (localTimeOf(now).tm_hour < hour)
        return false;
    lastDay = today;
    return true;
}
