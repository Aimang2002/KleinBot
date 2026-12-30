#ifndef JSON_READ_H
#define JSON_READ_H

/*
 * 宽容地读外部 JSON（模型、协议端、第三方接口、人手写的文件）：键不存在、值是 null、类型不符、
 * 父节点不是对象，一律给默认值，不抛异常——外部数据里一个字段不对，不该让整条作废。
 *
 *     const std::string name = json_read::valueOr(item, "group_name", "");
 *     const int tokens = json_read::valueOr(usage, "prompt_tokens", 0);
 *
 * - 与 item.value(key, fallback) 的差别只在原来会抛异常的地方：目标类型同样由默认值的类型决定，
 *   换算也交给 nlohmann 自己的 get<T>()，不另写一套规则。
 * - 父节点可以是任何形态，先下标再取值也适用：valueOr(doc["data"][0], "url", "")。
 *   下标会不会越界仍由调用方先查。
 * - 要报错的严格校验、要认“数字字符串”的字段，用 member 拿到原值自己判断。
 * - 模型的回答常在 JSON 外面裹着代码围栏或说明，先用 objectText 取出对象那一段。
 */
#include "../../Library/nlohmann/json.hpp"

#include <string>
#include <type_traits>

namespace json_read
{
// 第一个 { 到最后一个 }；没有这样一段时为空串
inline std::string objectText(const std::string &text)
{
    const std::size_t start = text.find('{');
    const std::size_t end = text.rfind('}');
    if (start == std::string::npos || end == std::string::npos || end < start)
        return {};
    return text.substr(start, end - start + 1);
}

// 成员指针：父节点不是对象、键不存在、值是 null 时为空指针。指向 node 内部，node 须活得比它久
inline const nlohmann::json *member(const nlohmann::json &node, const char *key)
{
    const auto found = node.find(key); // 不是对象时 find 返回 end，不抛
    return found != node.end() && !found->is_null() ? &*found : nullptr;
}

// 字符串、有符号与无符号整数、浮点、布尔：T 由默认值推出
template <typename T>
T valueOr(const nlohmann::json &node, const char *key, T fallback)
{
    static_assert(std::is_arithmetic<T>::value || std::is_same<T, std::string>::value,
                  "只读标量；数组与对象用 member 取");
    const nlohmann::json *value = member(node, key);
    if (value == nullptr)
        return fallback;
    try
    {
        return value->get<T>();
    }
    catch (const nlohmann::json::type_error &)
    {
        return fallback;
    }
}

inline std::string valueOr(const nlohmann::json &node, const char *key, const char *fallback)
{
    return valueOr(node, key, std::string(fallback));
}
} // namespace json_read

#endif // JSON_READ_H
