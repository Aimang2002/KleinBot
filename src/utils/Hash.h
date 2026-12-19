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

// FNV-1a 64 位，按字节：对照分组用（ADR-042）。不是密码学哈希，只求各处算出同一个数——
// scripts/affect_eval/evallib.py 的 fnv1a64 必须给出同一个值（两边的测试钉着同一组向量）
std::uint64_t fnv1a64(std::string_view text);

// 64 位终混（MurmurHash3 的 fmix64）：把一个 64 位值的每一位都均匀地搅到各位上。FNV-1a 的最后一步是
// 乘法，只差末尾几个字符的键高位几乎不变；要把哈希当成 [0,1) 里的均匀数用时，先过一遍它
std::uint64_t mix64(std::uint64_t value);
}

#endif // UTILS_HASH_H
