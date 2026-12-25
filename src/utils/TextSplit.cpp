#include "TextSplit.h"

namespace
{
// UTF-8 感知硬切：按字符数切段，绝不截断到半个多字节字符
void hardSplitUtf8(const std::string &segment, std::size_t maxChars,
                   std::vector<std::string> &out)
{
    if (segment.size() <= maxChars)
    {
        out.push_back(segment);
        return;
    }
    std::size_t start = 0;
    while (start < segment.size())
    {
        std::size_t charCount = 0;
        std::size_t pos = start;
        while (pos < segment.size() && charCount < maxChars)
        {
            unsigned char lead = static_cast<unsigned char>(segment[pos]);
            std::size_t len = 1;
            if ((lead & 0xF8) == 0xF0)
                len = 4;
            else if ((lead & 0xF0) == 0xE0)
                len = 3;
            else if ((lead & 0xE0) == 0xC0)
                len = 2;
            if (pos + len > segment.size())
                len = segment.size() - pos;
            pos += len;
            ++charCount;
        }
        out.push_back(segment.substr(start, pos - start));
        start = pos;
    }
}
} // namespace

std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars)
{
    std::vector<std::string> result;
    if (text.empty())
        return result;
    hardSplitUtf8(text, maxChars, result);
    return result;
}
