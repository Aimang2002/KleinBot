#ifndef LOG_TEXT_H
#define LOG_TEXT_H

#include <exception>
#include <string>

// 日志里代替原文的写法：聊天、记忆、模型输出的正文一律不进日志，只写能定位问题的派生信息
namespace log_text
{
// “12 字”。按 UTF-8 码点数，标点、空格、换行都算
std::string charCount(const std::string &text);

// 异常的原因，去掉 nlohmann::json 附带的那段输入原文，行列号与错误种类保留
std::string reasonOf(const std::exception &error);
} // namespace log_text

#endif // LOG_TEXT_H
