#ifndef IMAGE_MIME_TYPE_H
#define IMAGE_MIME_TYPE_H

#include <cstddef>
#include <string>

/*
 * 按图片数据开头的几个字节（文件头）认格式：看图请求（两个适配器）与图片资产库共用这一份规则。
 * 适配器手里只有 base64：它每 4 个字符固定对应 3 个字节，所以文件头编码后的样子也是固定的，直接比文字，不必解码。
 */
namespace image_mime
{
// PNG：以 0x89 "PNG" 回车 换行 开头
inline constexpr const char *kPngHead = "iVBORw0K";
// GIF：以 "GIF87a" 或 "GIF89a" 开头
inline constexpr const char *kGif87Head = "R0lGODdh";
inline constexpr const char *kGif89Head = "R0lGODlh";
// WebP：前 4 字节 "RIFF"，接 4 字节文件长度，再接 "WEBP"。
// 长度每张不同，只比两边能对齐到 4 个字符的部分：第 0 字节起的 "RIF"、第 9 字节起的 "EBP"
inline constexpr const char *kWebpHead = "UklG";
inline constexpr const char *kWebpTag = "RUJQ";
inline constexpr std::size_t kWebpTagPosition = 12;
// JPEG：以 0xFF 0xD8 0xFF 开头
inline constexpr const char *kJpegHead = "/9j/";
// 认格式最多用到前面这么多字节（WebP 最长）
inline constexpr std::size_t kHeadBytes = 12;

inline bool hasTextAt(const std::string &base64, std::size_t position, const std::string &text)
{
    return base64.size() >= position + text.size() &&
           base64.compare(position, text.size(), text) == 0;
}

// 认不出返回空串
inline std::string recognize(const std::string &base64)
{
    if (hasTextAt(base64, 0, kPngHead))
        return "image/png";
    if (hasTextAt(base64, 0, kGif87Head) || hasTextAt(base64, 0, kGif89Head))
        return "image/gif";
    if (hasTextAt(base64, 0, kWebpHead) && hasTextAt(base64, kWebpTagPosition, kWebpTag))
        return "image/webp";
    if (hasTextAt(base64, 0, kJpegHead))
        return "image/jpeg";
    return "";
}

// 认不出时按 JPEG 报
inline std::string fromBase64(const std::string &base64)
{
    const std::string recognized = recognize(base64);
    return recognized.empty() ? "image/jpeg" : recognized;
}
} // namespace image_mime

#endif // IMAGE_MIME_TYPE_H
