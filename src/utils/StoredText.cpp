#include "StoredText.h"

#include "TextSplit.h"

#include <regex>
#include <utility>

namespace utils
{
namespace
{
bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}

// 全角字符与常见的横线、间隔点换成 ASCII，后面只认一种写法
std::string withAsciiMarks(const std::string &text)
{
    static const std::pair<const char *, char> kMarks[] = {{"　", ' '}, {"–", '-'}, {"—", '-'}, {"·", '.'}};
    std::string plain;
    for (std::size_t pos = 0; pos < text.size();)
    {
        std::string unit = text.substr(pos, utf8CharLength(text, pos));
        pos += unit.size();
        // U+FF01–U+FF3F（全角数字与标点）的末字节比对应的 ASCII 大 0x60
        if (unit.size() == 3 && unit.compare(0, 2, "\xEF\xBC") == 0)
            unit = std::string(1, static_cast<char>(static_cast<unsigned char>(unit[2]) - 0x60));
        for (const auto &[mark, ascii] : kMarks)
            if (unit == mark)
                unit = std::string(1, ascii);
        plain += unit;
    }
    return plain;
}

// 整段就是一个日期、时刻，或两者用 - 连成的一段时间
bool isDateOrTime(const std::string &piece)
{
    static const std::string kYear = "(?:19|20)[0-9]{2}";
    static const std::string kMonth = "(?:0?[1-9]|1[0-2])";
    static const std::string kDay = "(?:0?[1-9]|[12][0-9]|3[01])";
    static const std::string kMark = "[-./]";
    static const std::string kMoment = "(?:" + kYear + kMark + kMonth + kMark + kDay + "|" + kYear + kMark + kMonth +
                                       "|" + kMonth + kMark + kDay + "|(?:[01]?[0-9]|2[0-4]):[0-5][0-9](?::[0-5][0-9])?)";
    static const std::regex kPattern(kMoment + "(?:-" + kMoment + ")?|" + kYear + "-" + kYear);
    constexpr std::size_t kLongest = 40; // 再长不会是日期，也不让正则去跑很长的输入
    return piece.size() <= kLongest && std::regex_match(piece, kPattern);
}

std::string withoutDatesAndTimes(const std::string &text)
{
    const auto joins = [&text](std::size_t pos)
    { return std::string("-./:").find(text[pos]) != std::string::npos && pos + 1 < text.size() && isDigit(text[pos + 1]); };
    std::string rest;
    for (std::size_t pos = 0; pos < text.size();)
    {
        std::size_t end = pos;
        while (end < text.size() && (isDigit(text[end]) || (end > pos && joins(end))))
            ++end;
        if (end == pos)
        {
            rest += text[pos++];
            continue;
        }
        const std::string piece = text.substr(pos, end - pos);
        rest += isDateOrTime(piece) ? "|" : piece; // 留个记号，两边的数字不会因此连起来
        pos = end;
    }
    return rest;
}
} // namespace

bool quotesMaterial(const std::string &text, const std::vector<std::string> &material)
{
    std::vector<std::size_t> starts; // 每个字从哪个字节开始，末尾补上总长
    for (std::size_t pos = 0; pos < text.size(); pos += utf8CharLength(text, pos))
        starts.push_back(pos);
    starts.push_back(text.size());
    for (std::size_t first = 0; first + kQuoteRunCodepoints < starts.size(); ++first)
    {
        const std::string run = text.substr(starts[first], starts[first + kQuoteRunCodepoints] - starts[first]);
        if (run.find_first_not_of(' ') == std::string::npos)
            continue;
        for (const std::string &line : material)
            if (line.find(run) != std::string::npos)
                return true;
    }
    return false;
}

bool hasLongNumber(const std::string &text)
{
    const std::string rest = withoutDatesAndTimes(withAsciiMarks(text));
    std::size_t run = 0;   // 连着的几个
    std::size_t total = 0; // 连同隔着一个分隔符的前几段
    for (std::size_t pos = 0; pos < rest.size(); ++pos)
    {
        if (isDigit(rest[pos]))
        {
            if (++run > kMaxDigitRun || ++total > kMaxSplitDigits)
                return true;
            continue;
        }
        run = 0;
        const bool separator = std::string(" -._").find(rest[pos]) != std::string::npos;
        if (!separator || pos + 1 >= rest.size() || !isDigit(rest[pos + 1]))
            total = 0;
    }
    return false;
}

std::string whyNotStorable(const std::string &text, const std::vector<std::string> &material)
{
    if (quotesMaterial(text, material))
        return "quotes_material";
    return hasLongNumber(text) ? "long_number" : "";
}
} // namespace utils
