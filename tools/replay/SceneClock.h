#ifndef TOOLS_REPLAY_SCENE_CLOCK_H
#define TOOLS_REPLAY_SCENE_CLOCK_H

#include <cstdint>

namespace replay
{
// 场景时钟：存在期间，整个程序的 time() 都返回场景时刻；析构后恢复真实时间。同一时间只能有一个。
//
// 被 @ 回复这条路直接调 std::time(nullptr)（现场事实里的“现在是几点”、历史有没有过期、会话行的时间），
// 没有可以注入的时钟。不固定它，同一个场景每次导出都不同。做法是让链接器把对 time 的调用转到这里
//（CMakeLists.txt 里的 --wrap=time），所以不用改 src/。
// 管不到 std::chrono 的时钟：用它取“今天”的地方（认识账本的对照分组、联网工具的日期）不接进导出。
class SceneClock
{
public:
    explicit SceneClock(std::int64_t now);
    ~SceneClock();
    SceneClock(const SceneClock &) = delete;
    SceneClock &operator=(const SceneClock &) = delete;

    void set(std::int64_t now);
};
} // namespace replay

#endif // TOOLS_REPLAY_SCENE_CLOCK_H
