#ifndef ENCODING_H
#define ENCODING_H

/*
 * 外部字节在进入程序的地方转成合法 UTF-8，内部只流通合法文本（#23）。
 * nlohmann::json 遇到不合法的 UTF-8 会抛异常：解析时整条消息作废，序列化时整次请求作废。
 */
#include <optional>
#include <string>

namespace utils
{
    bool isValidUtf8(const std::string &text);

    // 不合法的部分换成 U+FFFD，其余逐字节不变
    std::string toValidUtf8(std::string text);

    // 按声明的字符集（网页的写法，不分大小写）转成 UTF-8，坏字节换成 U+FFFD；
    // 不认识这个字符集、或系统没有它的转换表时返回空
    std::optional<std::string> charsetToUtf8(const std::string &bytes, const std::string &charset);

    // 把 Windows 本地 ANSI 代码页文本（如系统错误消息，中文系统为 GBK）转为 UTF-8，
    // 供日志与文件落盘使用；非 Windows 平台原样返回。
    // 只对系统/第三方库返回的原始消息调用——勿在拼接了自身 UTF-8 文本后再整体转换
    std::string localToUtf8(const std::string &text);
}

#endif // ENCODING_H
