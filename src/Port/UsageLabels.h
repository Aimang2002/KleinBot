#ifndef USAGE_LABELS_H
#define USAGE_LABELS_H

/*
 * 对话用的几个用途标签，以及“哪些标签算私聊、哪些算群聊”的名单（唯一定义处）。
 * 起标签的地方与算命中率的地方都引用这里，免得改了一边忘了另一边。
 * 不在名单里的标签都是后台工作，仍由各个调用方自己写。
 * 文字就是库里的分组名：改了它，以前的记录不会跟着改名。
 */
#include <string>
#include <vector>

inline constexpr const char *kPrivateReplyUsageLabel = "私聊回复";
inline constexpr const char *kGroupReplyUsageLabel = "群聊回复";
inline constexpr const char *kTopicSessionUsageLabel = "话题会话";

// 同一次回复里第一次请求之后的各轮，标签后面加“后续”：它们的前缀刚发过一遍，
// 缓存命中的情况与第一次不同，库里分开记。调用方没标的，后续各轮也算没标
inline std::string followUpUsageLabel(const std::string &label)
{
    return label.empty() ? std::string{} : label + "后续";
}

// 每个标签连同它的“后续”：在哪里说的话，后续各轮就还算在哪里
inline std::vector<std::string> withFollowUps(const std::vector<std::string> &labels)
{
    std::vector<std::string> all;
    for (const std::string &label : labels)
    {
        all.push_back(label);
        all.push_back(followUpUsageLabel(label));
    }
    return all;
}

inline std::vector<std::string> privateChatUsageLabels()
{
    return withFollowUps({kPrivateReplyUsageLabel});
}

inline std::vector<std::string> groupChatUsageLabels()
{
    return withFollowUps({kGroupReplyUsageLabel, kTopicSessionUsageLabel});
}

#endif // USAGE_LABELS_H
