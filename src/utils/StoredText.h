#ifndef STORED_TEXT_H
#define STORED_TEXT_H

#include <cstddef>
#include <string>
#include <vector>

// 模型写的文字能不能长期保存：不能带着别人的原话和号码留在库里。
// 凡是模型写的、要入库的文字都用这一份检查，不按字段各写一套
namespace utils
{
inline constexpr std::size_t kQuoteRunCodepoints = 8; // 与原文连续相同这么多个字就算照抄
inline constexpr std::size_t kMaxDigitRun = 4;        // 数字至多连着几个：再长就像群号、QQ 号
// 分段写的数字至多共几个：放宽一些，“1.21.100”这样的版本号、“200-300”这样的区间才记得下来
inline constexpr std::size_t kMaxSplitDigits = 6;

// text 与 material 的某一段连续 kQuoteRunCodepoints 个字相同
bool quotesMaterial(const std::string &text, const std::vector<std::string> &material);

// 有像号码的长数字：全角数字、中间夹单个空格、连字符、点或下划线的都算；日期与时刻不算
bool hasLongNumber(const std::string &text);

// 不能保存的原因："quotes_material" / "long_number"；能保存时为空串。不带原文，可以直接写进提示与日志
std::string whyNotStorable(const std::string &text, const std::vector<std::string> &material);
} // namespace utils

#endif // STORED_TEXT_H
