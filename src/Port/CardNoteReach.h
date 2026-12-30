#ifndef CARD_NOTE_REACH_H
#define CARD_NOTE_REACH_H

#include <functional>
#include <string>
#include <vector>

// 她记这一条时标的：除了卡片上这个人自己，别人能不能知道（ADR-052）
enum class OthersMayKnow
{
    Unmarked, // 会话拆分打开之前记的，那时还没有标注
    Yes,
    No,
};

enum class CardEntryKind
{
    Note,
    Name, // 三种称呼都算
};

// 卡片上的一条是什么、怎么来的。origin 是写它的会话标识（Port/Conversation.h），不透明，空 = 不知道来源
struct CardEntrySource
{
    std::string origin;
    OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked;
    CardEntryKind kind = CardEntryKind::Note;
};

// 卡片上她记的内容（称呼与备注）哪些给别人看、怎么说明来源（ADR-050、ADR-052）。
// 三个函数由调用方给，卡片只调用、不解释。都不给 = 全部摆出来，不加称呼，也不加那一句
struct CardNoteReach
{
    // 这一条要不要自动摆在她眼前；别人打听时给不给，也是同一个答案
    std::function<bool(const CardEntrySource &source)> shownToOthers;
    // 她自己去看时，这一条是在哪记的；返回空串 = 不加
    std::function<std::string(const std::string &origin)> nameOf;
    // 有没给的时候，接在后面的一句事实。origins 是没给的那几条各自的来源
    std::function<std::string(const std::vector<std::string> &origins)> withheldFact;

    bool showsToOthers(const CardEntrySource &source) const { return !shownToOthers || shownToOthers(source); }
    std::string nameFor(const std::string &origin) const { return nameOf ? nameOf(origin) : std::string(); }
    std::string factAbout(const std::vector<std::string> &withheld) const
    {
        return withheld.empty() || !withheldFact ? std::string() : withheldFact(withheld);
    }
};

#endif // CARD_NOTE_REACH_H
