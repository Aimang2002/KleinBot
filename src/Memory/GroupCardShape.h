#ifndef GROUP_CARD_SHAPE_H
#define GROUP_CARD_SHAPE_H

/*
 * 群卡里的“说话形态”项（ADR-044）：这个群的人整体怎么说话（长短、标点、连发、客气或随意、尺度、怎么起哄），
 * 按场合分开记，一种场合一项，属性名写成“说话形态（<什么场合>）”。场合是大家当时在干什么、什么气氛，不是
 * 聊的话题（由回想的提示词定义，代码不判断语义）。它是关于这个群的事实，和群卡其余各项
 * 同一套存储与加载；不同的是下面几处，都按这里的判断认：
 * - 回想时不给她看旧值，只给名字（观察和更新分开：写新值时不照着旧的写）；
 * - 回想里值为空的写入忽略（现场没出现某个场合不等于它不成立：观察不到 ≠ 否定）；
 * - 回想写入要有足够的证据：群友的文字消息够多、不止一个人在说，带引号的标记几个人都在用
 *   （speechShapeHeard，Perception/ReflectionService）；她在群里用工具改时不经过这一道；
 * - 每群另有自己的项数上限 kMaxSpeechShapeItems，不占群卡事实的 8 项；一次回想写几项也另算；
 * - 项名不列给别的群（场合名不跨群统一）。
 * 只是一个名字前缀的判断，不依赖存储，回想（Affect）与群卡（Memory）共用这一处。
 */

#include <cstddef>
#include <string>

// 说话形态项的属性名前缀
inline constexpr const char *kSpeechShapePrefix = "说话形态";
// 每群至多几种场合的说话形态（资源预算：每项一行、每轮都带）；满了不再新增场合名，改写已有的照常
inline constexpr std::size_t kMaxSpeechShapeItems = 6;

// 这一项是不是说话形态（属性名去掉开头的空白后以“说话形态”开头；写入时属性名本来就会去首尾空白）
inline bool isSpeechShapeAttribute(const std::string &attribute)
{
    const std::size_t first = attribute.find_first_not_of(" \t\r\n\v\f");
    return first != std::string::npos && attribute.compare(first, std::string(kSpeechShapePrefix).size(),
                                                           kSpeechShapePrefix) == 0;
}

#endif // GROUP_CARD_SHAPE_H
