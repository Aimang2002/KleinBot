#ifndef MODEL_HEALTH_H
#define MODEL_HEALTH_H

#include "../Port/ChatRequest.h"
#include "../Port/ChatResponse.h"
#include "../Port/HealthReporter.h"

#include <string>

// 模型调用结果的健康上报（边缘）：把一次模型调用的 HTTP 状态码分成“需要人处理”与
// “可能自己恢复”两类，再上报给 HealthReporter 端口。分类只写在这里，
// Dock 与测试共用同一份，避免两处各判一套。
//
// 分类只看状态码，不看供应商：401/402/403/404 换一家模型也不会自己变好（密钥、
// 余额、权限、模型不存在），其余（网络错误与超时记 0、408、409、425、429、5xx
// 以及任何别的非 2xx）都可能自己恢复。code -1 是“配置里写了不认识的 API 标准”
// （本地配置错误，改配置才会好），同样归 NeedsAttention。
// 核心不认识这些含义，只按上报方给的分类判断。
namespace model_health
{
// 健康档案的 id（组合根注册档案与这里上报必须用同一个）
inline constexpr const char *kSourceId = "model";

HealthSeverity classify(int code);

// 这次失败是不是“我们自己给的短超时到点掐掉”（判定器 60 秒、回想 120 秒这类
// 调用方设了 timeout_ms 的调用）。这类失败是预期内的快速失败，与 cancelled 一样
// 不算故障。
//
// 判定依据两个条件同时成立：调用方给了短超时（timeout_ms > 0），且响应是适配器把
// libcurl 的 CURLE_OPERATION_TIMEDOUT 映射出来的本地 504、并带固定的本地超时文案。
// 供应商自己回的 HTTP 504 走响应体解析，文案不同，因此不会被误认。局限：如果供应商
// 恰好回了一句与本地超时文案一字不差的错误，这里会把它当成预期内的掐断——实际不可能
// 自然发生。
bool isExpectedLocalTimeout(const ChatRequest &request, const ChatResponse &response);

// 上报一次已结束的调用：subject 是模型名，detail 是响应里已解析的失败原因。
// code == 200 报成功；cancelled（用户取消 / 关机）与预期内的本地短超时不上报——
// 那不是故障。
void reportCallResult(HealthReporter &reporter, const std::string &modelName, int code,
                      bool cancelled, const std::string &errorMessage,
                      bool expectedLocalTimeout = false);
}

#endif // MODEL_HEALTH_H
