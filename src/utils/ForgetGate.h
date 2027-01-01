#ifndef FORGET_GATE_H
#define FORGET_GATE_H

/*
 * 按属主作废进行中的工作：后台任务读了某个属主（群、人、会话……）的材料，要过一阵才写回结果；这期间那个
 * 属主被忘掉的话，结果不能再写回去。
 *
 * 用法：读材料之前取 mark()，写的时候经 writeUnlessForgotten；忘掉时经 forget，在里面删东西。
 * 两者用同一把锁，所以“核对”与“写入”之间插不进一次忘掉：写要么整段发生在忘掉之前（随后被删），要么不发生。
 * mark 不分属主：取的时候可以还不知道是谁的。
 *
 * 只在内存里：重启后没有进行中的工作，也就不用记。两个回调都在锁内执行，里面不要再进同一个闸。
 */
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>

// Owner 要能比较先后；属主就是一个号码时用下面的 ForgetGate
template <typename Owner>
class ForgetGateOf
{
public:
    using Mark = std::uint64_t;

    Mark mark() const
    {
        std::lock_guard<std::mutex> lock(mutex);
        return forgets;
    }

    // mark 之后 owner 没被忘掉才执行 write；返回执行了没有
    template <typename Write>
    bool writeUnlessForgotten(const Owner &owner, Mark mark, Write &&write)
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto last = lastForget.find(owner);
        if (last != lastForget.end() && last->second > mark)
            return false;
        std::forward<Write>(write)();
        return true;
    }

    // 作废 owner 此前的全部 mark，再执行 clear；返回 clear 的结果。clear 没删成时作废照样算数
    template <typename Clear>
    auto forget(const Owner &owner, Clear &&clear)
    {
        std::lock_guard<std::mutex> lock(mutex);
        lastForget[owner] = ++forgets;
        return std::forward<Clear>(clear)();
    }

private:
    mutable std::mutex mutex;
    std::uint64_t forgets = 0;                          // 至今忘掉过几次
    std::map<Owner, std::uint64_t> lastForget; // 属主 → 最近一次忘掉是第几次
};

using ForgetGate = ForgetGateOf<std::uint64_t>;

#endif // FORGET_GATE_H
