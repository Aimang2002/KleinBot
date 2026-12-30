#ifndef PARTICIPANT_NUMBER_H
#define PARTICIPANT_NUMBER_H

#include "Participant.h"

#include <cstdint>
#include <functional>

// 核心里用数字认人，平台给的是字符串（Participant::id）。把后者换成前者的函数由组合根给，
// 收消息的一侧只调用，不自己拼、不自己猜
using ParticipantNumberOf = std::function<std::uint64_t(const Participant &participant)>;

// 我们自己发的内部编号从这里开始。已有的 QQ 用户的内部编号就是他的 QQ 号，所以起点要比任何真实的
// QQ 号都大得多，两段才不会撞；又要小于 2 的 53 次方，网页面板里的 JSON 数字超过它就丢精度
inline constexpr std::uint64_t kFirstIssuedNumber = 1'000'000'000'000'000;
static_assert(kFirstIssuedNumber < (std::uint64_t{1} << 53));

#endif // PARTICIPANT_NUMBER_H
