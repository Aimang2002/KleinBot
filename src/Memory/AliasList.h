#ifndef ALIAS_LIST_H
#define ALIAS_LIST_H

// 主体的别名在库里是一串，用空格分隔
#include <string>
#include <vector>

inline std::vector<std::string> splitAliases(const std::string &aliases)
{
    std::vector<std::string> result;
    std::string current;
    for (const char character : aliases)
    {
        if (character == ' ')
        {
            if (!current.empty())
                result.push_back(current);
            current.clear();
            continue;
        }
        current.push_back(character);
    }
    if (!current.empty())
        result.push_back(current);
    return result;
}

inline std::string joinAliases(const std::vector<std::string> &aliases)
{
    std::string result;
    for (const auto &alias : aliases)
    {
        if (alias.empty())
            continue;
        if (!result.empty())
            result += " ";
        result += alias;
    }
    return result;
}

#endif // ALIAS_LIST_H
