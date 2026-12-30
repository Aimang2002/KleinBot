#ifndef CARD_NOTE_REACH_H
#define CARD_NOTE_REACH_H

#include <functional>
#include <string>
#include <vector>

// 卡片上的备注按来源怎么摆（ADR-050）。来源就是会话标识（Port/Conversation.h），不透明，空 = 不知道来源。
// 三个函数由调用方给，卡片只调用、不解释。都不给 = 全部摆出来，不加称呼，也不加那一句
struct CardNoteReach
{
    // 这个来源的备注要不要自动摆在她眼前
    std::function<bool(const std::string &origin)> shownUnasked;
    // 她自己去看时，这条备注是在哪记的；返回空串 = 不加
    std::function<std::string(const std::string &origin)> nameOf;
    // 有没摆出来的时候，接在那个人那一行后面的一句事实。origins 是没摆出来的那几条各自的来源
    std::function<std::string(const std::vector<std::string> &origins)> withheldFact;

    bool showsUnasked(const std::string &origin) const { return !shownUnasked || shownUnasked(origin); }
    std::string nameFor(const std::string &origin) const { return nameOf ? nameOf(origin) : std::string(); }
    std::string factAbout(const std::vector<std::string> &withheld) const
    {
        return withheld.empty() || !withheldFact ? std::string() : withheldFact(withheld);
    }
};

#endif // CARD_NOTE_REACH_H
