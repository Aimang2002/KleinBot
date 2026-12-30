#ifndef TOOL_ARGUMENT_PARSER_H
#define TOOL_ARGUMENT_PARSER_H

#include "../../Library/nlohmann/json_fwd.hpp"
#include <string>

// 容忍网关拼接的连续对象；空串当成 {}（有的网关把无参数工具的参数传成空串）。
// 解析不了时抛 ToolFailure，工具不用自己接：工具循环会告诉模型，让它改了重试
nlohmann::json parseToolArguments(const std::string &arguments);

// 把网关返回的畸形参数串（如两个拼接的 JSON 对象）归一化为合法 JSON 文本；
// 解析失败时原样返回，保证回灌给网关的内容不会比收到的更差
std::string normalizeToolArguments(const std::string &arguments);

#endif // TOOL_ARGUMENT_PARSER_H
