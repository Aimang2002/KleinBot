#ifndef MEMORY_QUERY_PLANNER_H
#define MEMORY_QUERY_PLANNER_H

#include <string>

bool hasExplicitRecallIntent(const std::string &text);
bool looksLikeFactQuestion(const std::string &text);
std::string detectFactTemporal(const std::string &text);

// 去掉问句里只表示“在问、在回忆”的说法，留下问的那件事：“你还记得我最近为什么睡不好吗” → “最近 睡不好”。
// 这些说法闲聊里到处都是，拿去检索会把不相干的话排到真正的记忆前面。去掉后什么都不剩时原样返回
std::string recallSubject(const std::string &query);

#endif // MEMORY_QUERY_PLANNER_H
