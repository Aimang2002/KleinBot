#include "MemoryQueryPlanner.h"
#include "../utils/TextTokenize.h"
#include <algorithm>
#include <array>
#include <vector>

namespace
{
    template <std::size_t Size>
    bool containsAny(const std::string &text, const std::array<const char *, Size> &terms)
    {
        for (const char *term : terms)
        {
            if (text.find(term) != std::string::npos)
                return true;
        }
        return false;
    }

    bool isOneOf(const std::vector<std::string> &values, const std::string &value)
    {
        return std::find(values.begin(), values.end(), value) != values.end();
    }

    // 一段话两头的人称与语气字；中间的不动，免得拆散“吉他”这样的词
    std::string trimQuestionEdges(const std::string &segment)
    {
        static const std::vector<std::string> leading = {"我", "你", "他", "她"};
        static const std::vector<std::string> trailing = {"吗", "呢", "哪"};
        std::vector<std::string> characters = utils::utf8Characters(segment);
        while (!characters.empty() && isOneOf(leading, characters.front()))
            characters.erase(characters.begin());
        while (!characters.empty() && isOneOf(trailing, characters.back()))
            characters.pop_back();
        std::string trimmed;
        for (const std::string &character : characters)
            trimmed += character;
        return trimmed;
    }
}

bool hasExplicitRecallIntent(const std::string &text)
{
    static constexpr std::array recallTerms = {
        "以前", "之前", "曾经", "过去", "上次", "原来", "最早", "一开始",
        "还记得", "记不记得", "说过", "提过", "告诉过", "聊过", "历史",
        "当时", "后来", "改之前", "上一版", "上一个"};
    return containsAny(text, recallTerms);
}

bool looksLikeFactQuestion(const std::string &text)
{
    static constexpr std::array questionTerms = {
        "是什么", "叫什么", "是谁", "哪一个", "哪个", "哪里", "在哪", "多少",
        "多大", "几岁", "什么时候", "哪年", "住哪", "用什么", "用的是",
        "喜欢什么", "最喜欢", "现在是", "目前是", "配置是什么", "什么配置",
        "版本是多少", "什么版本", "有没有"};
    return containsAny(text, questionTerms);
}

std::string detectFactTemporal(const std::string &text)
{
    static constexpr std::array timelineTerms = {
        "时间线", "变化过程", "历史记录", "都用过", "全部版本", "怎么变", "哪些版本"};
    if (containsAny(text, timelineTerms))
        return "timeline";

    static constexpr std::array previousTerms = {
        "上一个", "上一版", "改之前", "更新之前", "之前那个", "前一个"};
    if (containsAny(text, previousTerms))
        return "previous";

    static constexpr std::array earliestTerms = {
        "最早", "一开始", "最开始", "起初", "原先", "最初"};
    if (containsAny(text, earliestTerms))
        return "earliest";
    return "current";
}

std::string recallSubject(const std::string &query)
{
    // 长的在前：先去掉“什么时候”，不然会剩下到处都是的“时候”
    static constexpr std::array questionWords = {
        "什么时候", "记不记得", "还记得", "告诉过", "跟你说", "是不是", "有没有", "是什么", "为什么", "哪一个",
        "记得", "之前", "以前", "曾经", "上次", "现在", "说过", "提过", "聊过", "来着", "什么",
        "怎么", "多少", "哪个", "哪里", "这个", "那个", "我们", "你们", "他们"};
    std::string text = utils::normalizeText(query);
    for (const std::string word : questionWords)
        for (std::size_t at = text.find(word); at != std::string::npos; at = text.find(word, at))
            text.replace(at, word.size(), " ");

    std::string subject;
    std::string singleCharacters;
    for (const std::string &segment : utils::splitWords(text))
    {
        const std::string kept = trimQuestionEdges(segment);
        if (kept.empty())
            continue;
        // 单个字到处都能碰上，有更长的就不用它；“我住哪”这样只剩一个字的，它就是问的事
        const bool single = utils::hasNonAscii(kept) && utils::utf8Characters(kept).size() == 1;
        std::string &target = single ? singleCharacters : subject;
        target += (target.empty() ? "" : " ") + kept;
    }
    if (subject.empty())
        subject = singleCharacters;
    return subject.empty() ? query : subject;
}
