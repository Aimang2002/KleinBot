#include "TextSplit.h"

#include <algorithm>

namespace utils
{
std::size_t utf8CharLength(const std::string &text, std::size_t pos)
{
    const auto lead = static_cast<unsigned char>(text[pos]);
    std::size_t length = 1;
    if ((lead & 0xF8) == 0xF0)
        length = 4;
    else if ((lead & 0xF0) == 0xE0)
        length = 3;
    else if ((lead & 0xE0) == 0xC0)
        length = 2;
    return std::min(length, text.size() - pos);
}

std::size_t utf8PrefixByBytes(const std::string &text, std::size_t maxBytes)
{
    if (text.size() <= maxBytes)
        return text.size();
    // 切口落在字符中间时退到它的首字节，合法文本至多退 3 字节
    std::size_t cut = maxBytes;
    for (int step = 0; step < 3 && cut > 0; ++step)
    {
        if ((static_cast<unsigned char>(text[cut]) & 0xC0) != 0x80)
            break;
        --cut;
    }
    return cut;
}

std::size_t utf8PrefixByChars(const std::string &text, std::size_t maxChars)
{
    std::size_t pos = 0;
    for (std::size_t count = 0; count < maxChars && pos < text.size(); ++count)
        pos += utf8CharLength(text, pos);
    return pos;
}

std::string truncateUtf8(const std::string &text, std::size_t maxBytes)
{
    if (text.size() <= maxBytes)
        return text;
    return text.substr(0, utf8PrefixByBytes(text, maxBytes)) + "…";
}

std::string truncateToWholeLines(const std::string &text, std::size_t maxBytes)
{
    if (text.size() <= maxBytes)
        return text;
    const std::size_t cut = utf8PrefixByBytes(text, maxBytes);
    const std::size_t lineEnd = text.rfind('\n', cut);
    const bool keepsMost = lineEnd != std::string::npos && lineEnd >= cut / 2;
    return text.substr(0, keepsMost ? lineEnd : cut);
}
} // namespace utils

std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars)
{
    std::vector<std::string> parts;
    std::string rest = text;
    while (rest.size() > maxChars) // 字节数不超过上限时字符数一定不超过，整段发
    {
        const std::size_t cut = utils::utf8PrefixByChars(rest, maxChars);
        parts.push_back(rest.substr(0, cut));
        rest.erase(0, cut);
    }
    if (!rest.empty())
        parts.push_back(rest);
    return parts;
}
