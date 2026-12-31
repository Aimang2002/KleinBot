#ifndef RECALL_TRACE_H
#define RECALL_TRACE_H

/*
 * 可追溯（S3d，ADR-039）：一次回应拿到了哪些条目。只记编号，正文在各自的表里；回应不如预期时据此
 * 分清是没记、记错，还是没召回到。
 *
 * 一次回应记两份，执行记录的 recall_json 里分开存（recallJson）：
 *   - before：回复前放进请求的——她的认识、人物卡、群卡、自动召回到的事实 / 记忆 / 原始对话；
 *   - tools：她在工具里查到的——recall_conversation、会话轮的 recall_context。
 * 每种按拿到的先后排、去重；没有的种类不写，两份都空时是 "{}"。
 */
#include "../../Library/nlohmann/json.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

struct RecallTrace
{
    std::vector<std::int64_t> knowledge;     // 认识账本的编号（affect_knowledge.id）
    std::vector<std::uint64_t> personCards;  // 人物卡：谁的（QQ 号）
    std::vector<std::uint64_t> groupCards;   // 群卡：哪个群
    std::vector<std::string> facts;          // 结构化事实：factRef(主人, subject_key, predicate)
    std::vector<std::int64_t> memories;      // 开放长期记忆（memories.id）
    std::vector<std::int64_t> conversations; // 原始对话（conversations.id）
    std::vector<std::int64_t> groupMessages; // 群缓冲里的消息（group_messages.seq）
    // 事实、记忆、原始对话（连同随它们带出的证据）各从哪个会话来，空串 = 不知道。
    // 只给程序判断能不能留给别人看，不写进执行记录
    std::vector<std::string> origins;

    bool empty() const
    {
        return knowledge.empty() && personCards.empty() && groupCards.empty() && facts.empty() &&
               memories.empty() && conversations.empty() && groupMessages.empty();
    }

    // 把 other 的条目接在后面；已有的（包括 other 自己重复的）不再加
    void merge(const RecallTrace &other)
    {
        appendNew(knowledge, other.knowledge);
        appendNew(personCards, other.personCards);
        appendNew(groupCards, other.groupCards);
        appendNew(facts, other.facts);
        appendNew(memories, other.memories);
        appendNew(conversations, other.conversations);
        appendNew(groupMessages, other.groupMessages);
        appendNew(origins, other.origins);
    }

    nlohmann::json toJson() const
    {
        nlohmann::json out = nlohmann::json::object();
        put(out, "knowledge", knowledge);
        put(out, "person_cards", personCards);
        put(out, "group_cards", groupCards);
        put(out, "facts", facts);
        put(out, "memories", memories);
        put(out, "conversations", conversations);
        put(out, "group_messages", groupMessages);
        return out;
    }

    // toJson 的反向；认不出的种类与值跳过
    static RecallTrace fromJson(const nlohmann::json &in)
    {
        RecallTrace trace;
        if (!in.is_object())
            return trace;
        take(in, "knowledge", trace.knowledge);
        take(in, "person_cards", trace.personCards);
        take(in, "group_cards", trace.groupCards);
        take(in, "facts", trace.facts);
        take(in, "memories", trace.memories);
        take(in, "conversations", trace.conversations);
        take(in, "group_messages", trace.groupMessages);
        return trace;
    }

private:
    template <typename T>
    static void appendNew(std::vector<T> &into, const std::vector<T> &from)
    {
        for (const T &value : from)
            if (std::find(into.begin(), into.end(), value) == into.end())
                into.push_back(value);
    }

    template <typename T>
    static void put(nlohmann::json &out, const char *key, const std::vector<T> &values)
    {
        if (!values.empty())
            out[key] = values;
    }

    template <typename T>
    static void take(const nlohmann::json &in, const char *key, std::vector<T> &into)
    {
        const auto found = in.find(key);
        if (found == in.end() || !found->is_array())
            return;
        for (const auto &value : *found)
        {
            try
            {
                into.push_back(value.get<T>());
            }
            catch (const nlohmann::json::exception &)
            {
            }
        }
    }
};

// 结构化事实的编号：“主人|subject_key|predicate”（同一个主人下这两项唯一）。当时的值按决策时间查事实历史
inline std::string factRef(std::uint64_t owner, const std::string &subjectKey, const std::string &predicate)
{
    return std::to_string(owner) + "|" + subjectKey + "|" + predicate;
}

// 执行记录的 recall_json：{"before":{…},"tools":{…}}，空的那份不写；两份都空时为 "{}"
inline std::string recallJson(const RecallTrace &before, const RecallTrace &tools)
{
    nlohmann::json out = nlohmann::json::object();
    if (!before.empty())
        out["before"] = before.toJson();
    if (!tools.empty())
        out["tools"] = tools.toJson();
    return out.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

#endif // RECALL_TRACE_H
