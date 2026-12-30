#include "Encoding.h"

#include <cctype>
#include <cstddef>

#if defined(_WIN32)
#include <windows.h>
#else
#include <iconv.h>
#endif

namespace
{
const char *const kReplacement = "\xEF\xBF\xBD"; // U+FFFD

struct ByteRange
{
    unsigned char low;
    unsigned char high;
};

struct Sequence
{
    std::size_t length; // 不合法时是应当整体换掉的字节数
    bool valid;
};

// pos 处的一个字符（Unicode 标准表 3-7：排除超长编码、代理区与超过 U+10FFFF 的写法）
Sequence sequenceAt(const std::string &text, std::size_t pos)
{
    const auto lead = static_cast<unsigned char>(text[pos]);
    if (lead < 0x80)
        return {1, true};
    if (lead < 0xC2 || lead > 0xF4)
        return {1, false};

    const std::size_t length = lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
    ByteRange allowed{0x80, 0xBF}; // 只有第二个字节的范围随首字节变
    if (lead == 0xE0)
        allowed.low = 0xA0;
    else if (lead == 0xED)
        allowed.high = 0x9F;
    else if (lead == 0xF0)
        allowed.low = 0x90;
    else if (lead == 0xF4)
        allowed.high = 0x8F;

    for (std::size_t offset = 1; offset < length; ++offset)
    {
        if (pos + offset >= text.size())
            return {offset, false};
        const auto byte = static_cast<unsigned char>(text[pos + offset]);
        if (byte < allowed.low || byte > allowed.high)
            return {offset, false};
        allowed = {0x80, 0xBF};
    }
    return {length, true};
}

// 从 pos 起第一处不合法的位置，没有时是末尾
std::size_t findInvalid(const std::string &text, std::size_t pos)
{
    while (pos < text.size())
    {
        const Sequence sequence = sequenceAt(text, pos);
        if (!sequence.valid)
            break;
        pos += sequence.length;
    }
    return pos;
}

struct Charset
{
    const char *label;       // 网页里的写法，小写
    const char *iconvName;   // Linux
    unsigned int codePage;   // Windows
};

// 与浏览器的做法一致：gb2312、gbk 按 GB18030 解，iso-8859-1 按 windows-1252 解，都是后者的子集
const Charset kCharsets[] = {
    {"gb18030", "GB18030", 54936},   {"gbk", "GB18030", 54936},
    {"gb2312", "GB18030", 54936},    {"x-gbk", "GB18030", 54936},
    {"big5", "BIG5-HKSCS", 950},     {"big5-hkscs", "BIG5-HKSCS", 950},
    {"shift_jis", "CP932", 932},     {"shift-jis", "CP932", 932},
    {"sjis", "CP932", 932},          {"x-sjis", "CP932", 932},
    {"euc-jp", "EUC-JP", 20932},     {"euc-kr", "CP949", 949},
    {"ks_c_5601-1987", "CP949", 949}, {"iso-8859-1", "CP1252", 1252},
    {"latin1", "CP1252", 1252},      {"windows-1252", "CP1252", 1252},
};

const Charset *findCharset(std::string label)
{
    for (char &character : label)
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    for (const Charset &charset : kCharsets)
        if (label == charset.label)
            return &charset;
    return nullptr;
}

#if defined(_WIN32)
// 宽松转换：非法字节尽力映射而不是失败，宁要个别乱码不丢整段。转不了时返回空
std::optional<std::string> codePageToUtf8(const std::string &text, unsigned int codePage)
{
    if (text.empty())
        return text;
    const int wideLength = MultiByteToWideChar(
        codePage, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0);
    if (wideLength <= 0)
        return std::nullopt;
    std::wstring wide(static_cast<std::size_t>(wideLength), L'\0');
    MultiByteToWideChar(codePage, 0, text.c_str(), static_cast<int>(text.size()),
                        wide.data(), wideLength);

    const int utf8Length = WideCharToMultiByte(
        CP_UTF8, 0, wide.c_str(), wideLength, nullptr, 0, nullptr, nullptr);
    if (utf8Length <= 0)
        return std::nullopt;
    std::string utf8(static_cast<std::size_t>(utf8Length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), wideLength,
                        utf8.data(), utf8Length, nullptr, nullptr);
    return utf8;
}

std::optional<std::string> convert(const std::string &bytes, const Charset &charset)
{
    return codePageToUtf8(bytes, charset.codePage);
}
#else
std::optional<std::string> convert(const std::string &bytes, const Charset &charset)
{
    const iconv_t converter = iconv_open("UTF-8", charset.iconvName);
    if (converter == reinterpret_cast<iconv_t>(-1))
        return std::nullopt;

    std::string output;
    char *input = const_cast<char *>(bytes.data()); // iconv 的接口不带 const，不会改输入
    std::size_t inputLeft = bytes.size();
    while (inputLeft > 0)
    {
        char buffer[4096];
        char *next = buffer;
        std::size_t spaceLeft = sizeof(buffer);
        const std::size_t result = iconv(converter, &input, &inputLeft, &next, &spaceLeft);
        output.append(buffer, sizeof(buffer) - spaceLeft);
        // 有产出就先接着转：装满了，或停在坏字节前（下一轮开头再处理它）
        if (result != static_cast<std::size_t>(-1) || next != buffer)
            continue;
        output += kReplacement;
        ++input;
        --inputLeft;
    }
    // Big5 有的字转出来是两个码点，缓冲恰好在中间装满时，后一个还压在转换器里
    char tail[16];
    char *next = tail;
    std::size_t spaceLeft = sizeof(tail);
    iconv(converter, nullptr, nullptr, &next, &spaceLeft);
    output.append(tail, sizeof(tail) - spaceLeft);
    iconv_close(converter);
    return output;
}
#endif
} // namespace

namespace utils
{
    bool isValidUtf8(const std::string &text)
    {
        return findInvalid(text, 0) == text.size();
    }

    std::string toValidUtf8(std::string text)
    {
        std::size_t bad = findInvalid(text, 0);
        if (bad == text.size())
            return text;

        std::string repaired;
        std::size_t kept = 0;
        while (bad < text.size())
        {
            repaired.append(text, kept, bad - kept);
            repaired += kReplacement;
            kept = bad + sequenceAt(text, bad).length;
            bad = findInvalid(text, kept);
        }
        repaired.append(text, kept, std::string::npos);
        return repaired;
    }

    std::optional<std::string> charsetToUtf8(const std::string &bytes, const std::string &charset)
    {
        const Charset *known = findCharset(charset);
        return known != nullptr ? convert(bytes, *known) : std::nullopt;
    }

    std::string localToUtf8(const std::string &text)
    {
#if defined(_WIN32)
        std::string utf8 = codePageToUtf8(text, CP_ACP).value_or(text);
        while (!utf8.empty() && utf8.back() == '\0')
            utf8.pop_back();
        return utf8;
#else
        return text;
#endif
    }
}
