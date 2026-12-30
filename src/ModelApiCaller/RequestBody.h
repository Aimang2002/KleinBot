#ifndef REQUEST_BODY_H
#define REQUEST_BODY_H

/*
 * 模型请求体的出口（两个适配器与语音合成共用）。文字在进入程序时就该是合法 UTF-8（utils/Encoding.h），
 * 这里是最后一道兜底：仍有不合法的就换成替换符照常发出，记一条 WARNING，不让整次请求作废。
 */
#include "../../Library/nlohmann/json.hpp"

#include <string>

namespace request_body
{
// 全是合法文本时与 payload.dump() 逐字节相同
std::string serialize(const nlohmann::json &payload);
} // namespace request_body

#endif // REQUEST_BODY_H
