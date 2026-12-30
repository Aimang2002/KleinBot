#include "LogText.h"

#include <algorithm>
#include <cstddef>

namespace log_text
{
std::string charCount(const std::string &text)
{
    const auto count = std::count_if(text.begin(), text.end(), [](char byte)
                                     { return (static_cast<unsigned char>(byte) & 0xC0) != 0x80; });
    return std::to_string(count) + " 字";
}

std::string reasonOf(const std::exception &error)
{
    std::string reason = error.what();
    // JSON 解析失败与数字溢出这两种异常，从这里往后是出错位置附近的输入
    for (const char *beforeInput : {"; last read: '", " parsing '"})
    {
        const std::size_t position = reason.find(beforeInput);
        if (position != std::string::npos)
            reason.resize(position);
    }
    return reason;
}
} // namespace log_text
