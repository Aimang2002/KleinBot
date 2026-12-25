#include "TextSplit.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace
{
// 行首（fromEnd 时为行尾）空白字符的字节数，不是空白返回 0。全角空格也算
std::size_t blankWidth(const std::string &text, bool fromEnd)
{
    static const std::string wide = "　";
    if (text.empty())
        return 0;
    const char edge = fromEnd ? text.back() : text.front();
    if (edge == ' ' || edge == '\t' || edge == '\r')
        return 1;
    if (text.size() < wide.size())
        return 0;
    const std::size_t pos = fromEnd ? text.size() - wide.size() : 0;
    return text.compare(pos, wide.size(), wide) == 0 ? wide.size() : 0;
}

std::string trimRight(std::string line)
{
    while (const std::size_t width = blankWidth(line, true))
        line.resize(line.size() - width);
    return line;
}

std::string trimLine(const std::string &line)
{
    std::string trimmed = trimRight(line);
    while (const std::size_t width = blankWidth(trimmed, false))
        trimmed.erase(0, width);
    return trimmed;
}

bool isFence(const std::string &trimmed)
{
    return trimmed.rfind("```", 0) == 0;
}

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

bool startsWith(const std::string &text, const char *prefix)
{
    return text.rfind(prefix, 0) == 0;
}

bool endsWith(const std::string &text, const std::string &suffix)
{
    return text.size() >= suffix.size() &&
           text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string withoutBold(const std::string &line)
{
    const std::size_t begin = startsWith(line, "**") ? 2 : 0;
    const std::size_t end = line.size() >= begin + 2 && endsWith(line, "**") ? line.size() - 2 : line.size();
    return line.substr(begin, end - begin);
}

enum class ListMark
{
    None,
    Symbol,
    Number
};

// 清单项：“- ”“• ”一类符号，或“1.”“2、”“（3）”“四、”“⑤”一类编号
ListMark listMarkOf(const std::string &rawLine)
{
    const std::string line = withoutBold(rawLine);
    for (const char *marker : {"- ", "* ", "+ ", "– ", "— ", "•", "·"})
        if (startsWith(line, marker))
            return ListMark::Symbol;
    // “-鸡蛋”是清单项，“-5 度”“---”不是
    if (line.size() > 1 && line[0] == '-' && static_cast<unsigned char>(line[1]) >= 0x80)
        return ListMark::Symbol;
    // ① 到 ⑳
    if (line.size() >= 3 && startsWith(line, "\xE2\x91") &&
        static_cast<unsigned char>(line[2]) >= 0xA0 && static_cast<unsigned char>(line[2]) <= 0xB3)
        return ListMark::Number;

    std::size_t pos = 0;
    for (const char *open : {"(", "（"})
        if (startsWith(line, open))
            pos = std::string(open).size();
    const std::size_t digits = pos;
    while (pos < line.size() && line[pos] >= '0' && line[pos] <= '9')
        ++pos;
    if (pos - digits > 3)
        return ListMark::None;
    bool arabic = pos > digits;
    if (!arabic)
    {
        static const std::string numerals = "一二三四五六七八九十";
        while (pos + 3 <= line.size() && numerals.find(line.substr(pos, 3)) != std::string::npos)
            pos += 3;
        if (pos == digits || pos - digits > 9)
            return ListMark::None;
    }
    const std::string rest = line.substr(pos);
    for (const char *close : {")", "）", "、"})
        if (startsWith(rest, close))
            return ListMark::Number;
    // “1. 某事”是编号，“3.5 倍”不是；1️⃣ 由数字加组合符构成
    const bool numbered =
        arabic && (startsWith(rest, "．") || startsWith(rest, "\xEF\xB8\x8F\xE2\x83\xA3") ||
                   (startsWith(rest, ".") && !(rest.size() > 1 && rest[1] >= '0' && rest[1] <= '9')));
    return numbered ? ListMark::Number : ListMark::None;
}

bool isHeading(const std::string &line)
{
    const std::size_t level = line.find_first_not_of('#');
    return level != std::string::npos && level > 0 && line[level] == ' ';
}

// 引出下文的一行：单独留在上一条的末尾就断了意思
bool leadsIntoNext(const std::string &rawLine)
{
    const std::string line = withoutBold(rawLine);
    return endsWith(line, ":") || endsWith(line, "：") || isHeading(line);
}

// 不可再拆的一块：一行文字，或一整段代码
struct Block
{
    std::string text;
    bool afterBlank = false; // 前面隔着空行
    bool indented = false;
    bool code = false;
    ListMark listMark = ListMark::None;
    bool tableRow = false;
    bool leadsIntoNext = false;
    bool gluedToPrevious = false; // 与上一块之间不能断开
};

std::vector<Block> parseBlocks(const std::string &text)
{
    std::vector<Block> blocks;
    bool blankSeen = false;
    bool inCode = false;
    std::size_t start = 0;
    while (start < text.size())
    {
        const std::size_t newline = std::min(text.find('\n', start), text.size());
        const std::string raw = trimRight(text.substr(start, newline - start));
        start = newline + 1;
        const std::string line = trimLine(raw);
        if (inCode) // 未闭合的围栏一直算到结尾
        {
            blocks.back().text += '\n' + raw;
            inCode = !isFence(line);
            continue;
        }
        if (line.empty())
        {
            blankSeen = true;
            continue;
        }

        Block block;
        block.text = raw; // 保留缩进：嵌套清单靠它看出层次
        block.afterBlank = blankSeen;
        block.indented = blankWidth(raw, false) > 0;
        block.code = inCode = isFence(line);
        if (!inCode)
        {
            block.listMark = listMarkOf(line);
            block.tableRow = line[0] == '|';
            block.leadsIntoNext = leadsIntoNext(line);
        }
        blocks.push_back(std::move(block));
        blankSeen = false;
    }
    return blocks;
}

// 标出哪些块不能与上一块断开
void glueBlocks(std::vector<Block> &blocks)
{
    const std::size_t none = blocks.size();
    std::size_t listEnd = none;    // 当前清单已知的最后一块
    ListMark lastMark = ListMark::None; // 最近一项的标记
    bool itemsHaveNotes = false;   // 这份清单的项下面跟着没缩进的说明
    for (std::size_t index = 1; index <= blocks.size(); ++index)
    {
        if (blocks[index - 1].listMark != ListMark::None)
        {
            listEnd = index - 1;
            lastMark = blocks[listEnd].listMark;
        }
        if (index == blocks.size())
            break;
        Block &block = blocks[index];
        const Block &previous = blocks[index - 1];
        const bool listItem = block.listMark != ListMark::None;
        block.gluedToPrevious = listItem || previous.leadsIntoNext ||
                                (block.tableRow && previous.tableRow);
        if (listEnd == none)
            continue;
        if (listItem)
        {
            // 两项之间夹着的都是上一项的说明。上一行若是新的引导语：标记同类是另起一份清单，
            // 不同类（编号项下面列符号项）是上一项的子清单
            const bool newList = listEnd != index - 1 && previous.leadsIntoNext &&
                                 block.listMark == lastMark;
            if (newList)
                itemsHaveNotes = false;
            else if (listEnd != index - 1)
            {
                itemsHaveNotes = itemsHaveNotes || !blocks[listEnd + 1].afterBlank;
                for (std::size_t note = listEnd + 1; note < index; ++note)
                    blocks[note].gluedToPrevious = true;
            }
        }
        else if (listEnd == index - 1 &&
                 (block.indented || ((itemsHaveNotes || block.code) && !block.afterBlank)))
        {
            block.gluedToPrevious = true;
            listEnd = index;
        }
    }
}

// 选断点：先让断在非空行处的次数最少，再让各条长度的平方和最小（长短接近）。
// 返回每条的起始块下标
std::vector<std::size_t> chooseStarts(const std::vector<Block> &blocks,
                                      std::size_t messageCount)
{
    // 不能断开的块先并成组，断点只在组与组之间
    std::vector<std::size_t> groups;
    for (std::size_t index = 0; index < blocks.size(); ++index)
        if (!blocks[index].gluedToPrevious)
            groups.push_back(index);

    const std::size_t count = groups.size();
    const std::size_t parts = std::min(std::max<std::size_t>(messageCount, 1), count);
    std::vector<double> lengthBefore(count + 1, 0.0);
    for (std::size_t group = 0; group < count; ++group)
    {
        const std::size_t end = group + 1 < count ? groups[group + 1] : blocks.size();
        lengthBefore[group + 1] = lengthBefore[group];
        for (std::size_t index = groups[group]; index < end; ++index)
            lengthBefore[group + 1] += static_cast<double>(blocks[index].text.size());
    }

    using Cost = std::pair<std::size_t, double>; // {非空行断点数, 长度平方和}
    const Cost unreachable{std::numeric_limits<std::size_t>::max(), 0.0};
    // best[p][g]：前 g 组分成 p 条的最小代价；from 记最后一条从哪一组开始
    std::vector<std::vector<Cost>> best(parts + 1, std::vector<Cost>(count + 1, unreachable));
    std::vector<std::vector<std::size_t>> from(parts + 1, std::vector<std::size_t>(count + 1, 0));
    best[0][0] = {0, 0.0};
    for (std::size_t part = 1; part <= parts; ++part)
        for (std::size_t end = part; end <= count; ++end)
            for (std::size_t begin = part - 1; begin < end; ++begin)
            {
                const Cost &previous = best[part - 1][begin];
                if (previous == unreachable)
                    continue;
                const double length = lengthBefore[end] - lengthBefore[begin];
                const bool atText = begin > 0 && !blocks[groups[begin]].afterBlank;
                const Cost cost{previous.first + (atText ? 1 : 0),
                                previous.second + length * length};
                if (cost < best[part][end])
                {
                    best[part][end] = cost;
                    from[part][end] = begin;
                }
            }

    std::vector<std::size_t> starts(parts);
    for (std::size_t part = parts, end = count; part > 0; --part)
    {
        end = from[part][end];
        starts[part - 1] = groups[end];
    }
    return starts;
}
} // namespace

std::size_t replyMessageCount(std::uint32_t randomBits, std::size_t maxMessages)
{
    std::size_t count = 1;
    for (; count < maxMessages && (randomBits & 1U) != 0; randomBits >>= 1)
        ++count;
    return count;
}

std::vector<std::string> splitTextMessages(const std::string &text,
                                           std::size_t messageCount,
                                           std::size_t maxChars)
{
    std::vector<std::string> result;
    std::vector<Block> blocks = parseBlocks(text);
    if (blocks.empty())
        return result;
    glueBlocks(blocks);

    const std::vector<std::size_t> starts = chooseStarts(blocks, messageCount);
    for (std::size_t part = 0; part < starts.size(); ++part)
    {
        const std::size_t end = part + 1 < starts.size() ? starts[part + 1] : blocks.size();
        std::string message = blocks[starts[part]].text;
        for (std::size_t index = starts[part] + 1; index < end; ++index)
            message += '\n' + blocks[index].text;
        hardSplitUtf8(trimLine(message), maxChars, result);
    }
    return result;
}

std::vector<std::string> splitTextWhole(const std::string &text,
                                        std::size_t maxChars)
{
    std::vector<std::string> result;
    if (text.empty())
        return result;
    hardSplitUtf8(text, maxChars, result);
    return result;
}
