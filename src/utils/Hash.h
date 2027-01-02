#ifndef UTILS_HASH_H
#define UTILS_HASH_H

/*
 * HMAC-SHA1 与十六进制编码：Webhook 签名（Network 模块）与观察通道
 * speaker 伪名化（Perception 模块）共用的最小哈希工具；另有 FNV-1a 与 64 位终混。
 * 实现自 WebhookSignature 提升而来，行为逐字节一致
 * （NetworkAuthTests 的已知向量兜底）。
 */
#include <cstdint>
#include <string>
#include <string_view>

namespace utils
{
// HMAC-SHA1(key, message) → 40 位小写十六进制
std::string hmacSha1Hex(std::string_view key, std::string_view message);

// FNV-1a 64 位，按字节。不是密码学哈希，只求同样的内容每次、在哪台机器上都算出同一个数
inline constexpr std::uint64_t kFnv1a64Start = 14695981039346656037ULL;
// 内容太大时可以分几段算：把上一段的结果当 soFar 传进来，与一次算完的结果相同
std::uint64_t fnv1a64(std::string_view text, std::uint64_t soFar = kFnv1a64Start);

// 64 位终混（MurmurHash3 的 fmix64）：把一个 64 位值的每一位都均匀地搅到各位上。FNV-1a 的最后一步是
// 乘法，只差末尾几个字符的键高位几乎不变；要把哈希当成 [0,1) 里的均匀数用时，先过一遍它
std::uint64_t mix64(std::uint64_t value);
}

#endif // UTILS_HASH_H
