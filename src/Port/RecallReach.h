#ifndef RECALL_REACH_H
#define RECALL_REACH_H

#include <functional>
#include <string>

// 一次召回够得着哪些来源、怎么称呼它们（ADR-049）。来源就是会话标识（Port/Conversation.h），不透明，
// 空 = 不知道来源。两个函数由调用方给，召回只调用、不解释。都不给 = 全部可见、不加称呼。
// 查库途中会调用它们，记忆库的锁还没放：函数里不要再去查记忆
struct RecallReach
{
    // 这个来源的内容能不能出现在这次召回里
    std::function<bool(const std::string &origin)> visible;
    // 给模型看的来源称呼；返回空串 = 这一条不加
    std::function<std::string(const std::string &origin)> nameOf;

    bool canSee(const std::string &origin) const { return !visible || visible(origin); }
    std::string nameFor(const std::string &origin) const { return nameOf ? nameOf(origin) : std::string(); }
};

#endif // RECALL_REACH_H
