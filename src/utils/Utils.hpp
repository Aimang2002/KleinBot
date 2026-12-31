#ifndef UTILS_HPP
#define UTILS_HPP

#include <cctype>
#include <string>

namespace utils
{
    // 命令prompt提取
    inline std::string commandPromptDraw(const std::string prompt)
    {
        std::string commandFrefix = prompt.substr(0, 10);
        std::string result;
        if (commandFrefix.find(":") != std::string::npos)
        {
            result = prompt.substr(commandFrefix.find(":") + 1);
        }
        else if (commandFrefix.find("：") != std::string::npos)
        {
            result = prompt.substr(commandFrefix.find("：") + 3);
        }
        return result;
    }

    // 分离Command和Prompt
    inline std::string CP_split(std::string message, std::string command)
    {
        const std::string::size_type command_size = command.size();
        std::string res;
        std::string subs = message.substr(0, command_size + 3);
        if (message.size() < command_size)
        {
            return "";
        }

        if (subs.find(command + ":") != subs.npos)
        {
            res = message.substr(command_size + 1);
        }
        else if (subs == (command + "："))
        {
            res = message.substr(command_size + std::string("：").size());
        }
        return res;
    }

    // 判断命令是否存在
    inline bool check_command_exists(const std::string &message, const std::string command)
    {
        const std::string::size_type command_size = command.size();
        std::string res;
        std::string subs = message.substr(0, command_size + 3);
        if (message.size() < command_size)
        {
            return false;
        }

        if (subs.find((command + ":")) != subs.npos || subs.find((command + "：")) != subs.npos)
        {
            return true;
        }
        return false;
    }

    // 去除前后空白字符（空格、制表符、换行等）
    inline std::string trim(const std::string &str)
    {
        size_t start = 0;
        while (start < str.size() && std::isspace(static_cast<unsigned char>(str[start])))
        {
            ++start;
        }

        if (start == str.size())
        {
            return "";
        }

        size_t end = str.size() - 1;
        while (end > start && std::isspace(static_cast<unsigned char>(str[end])))
        {
            --end;
        }
        return str.substr(start, end - start + 1);
    }
}

#endif // UTILS_HPP
