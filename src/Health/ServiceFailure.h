#ifndef SERVICE_FAILURE_H
#define SERVICE_FAILURE_H

#include <string>

// 调外面的服务（模型、生图、搜索）没成时的两种说法：给聊天里的人看的只由返回码决定，
// 服务返回的原文只进日志
namespace service_failure
{
// 固定的一句，句末不带标点。code 的含义见 Port/LLMPort.h；200 = 调用成了但没有结果
std::string reasonFor(int code);

// 日志里的写法。原文可能带着密钥，用自检报警的同一个函数抹掉（同时压成一行、截到 200 字）
std::string forLog(int code, const std::string &message);
} // namespace service_failure

#endif // SERVICE_FAILURE_H
