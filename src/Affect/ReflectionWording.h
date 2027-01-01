#ifndef AFFECT_REFLECTION_WORDING_H
#define AFFECT_REFLECTION_WORDING_H

/*
 * 回想的提示词里随场合不同的几段话。共用的话在 Reflection.cpp，拼的时候把这几段插到各自的位置上。
 * 一段留空 = 这种场合没有这样东西（例如一对一时没有“她没参与的群聊”），拼出来就没有这一段。
 */
#include <string>

namespace affect
{
struct ReflectionWording
{
    // 系统提示，按出现的先后
    std::string opening;       // 这次看的是哪里的经历、材料里有什么
    std::string cardFormat;    // 输出格式里卡片那一项，以逗号开头
    std::string factRule;      // 认识的增改：关于这个场合的事实写到哪
    std::string observeRules;  // 认识的增改：从现场的其他人身上看什么
    std::string cardRules;     // 卡片怎么写
    std::string untrustedNote; // 哪些材料不可信

    // 用户侧，按出现的先后
    std::string placeIdLead;      // 后面接场合的号
    std::string managerLead;      // 后面接部署者在这里的昵称
    std::string cardHeading;      // 空 = 没有卡片
    std::string cardNamesLead;    // 后面接同类场合的卡片用过的项名
    std::string bystanderHeading; // 空 = 没有她没参与的现场
};

const ReflectionWording &groupReflectionWording();
} // namespace affect

#endif // AFFECT_REFLECTION_WORDING_H
