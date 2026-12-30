#ifndef ONCE_PER_DAY_H
#define ONCE_PER_DAY_H

#include <ctime>
#include <string>

/*
 * 每天到点做一次的事：记“今天做过没有”，不靠卡某一刻，检查晚了几分钟也照样做。
 *
 * - 程序启动时已经过了钟点：算今天做过，不补。
 * - 系统时钟拨回前一天或更早：拨回到的那天也算做过，宁可少做一次，不重复做；之后每天照常。
 *
 * 不是线程安全的，由一条线程持有。
 */
class OncePerDay
{
public:
    // hour：本地时间几点（0–23）
    OncePerDay(int hour, std::time_t startedAt);

    // 现在该做了返回真，同时记成今天做过
    bool takeDue(std::time_t now);

private:
    const int hour;
    std::string lastDay; // 最近一次做过的本地日期（YYYY-MM-DD）；空 = 还没做过
};

#endif // ONCE_PER_DAY_H
