#ifndef TYPING_PORT_H
#define TYPING_PORT_H

#include <cstdint>

// 让这个人看到她正在输入。只是个提示：平台做不到、没发成时什么都不做，
// 不报错；要等网络的实现自己设很短的时限，不能拖住后面的回复
class TypingPort
{
public:
    virtual ~TypingPort() = default;

    // userId 是内部用户编号。怎么让提示消失由平台定，调用方不用管
    virtual void begin(std::uint64_t userId) = 0;
};

#endif // TYPING_PORT_H
