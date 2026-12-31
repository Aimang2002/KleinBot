#include "ContinuousContext.h"

#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../utils/TextTokenize.h"

#include <algorithm>
#include <exception>
#include <utility>

namespace
{
std::string textOf(const std::vector<ContextLine> &lines)
{
    std::string text;
    for (const ContextLine &line : lines)
        text += line.text + "\n";
    return text;
}

// 并进摘要的行原文就没了，内容后来改过的要用新的那份
std::vector<ContextLine> newestOf(std::vector<ContextLine> lines, const std::vector<ContextLine> &latest)
{
    for (ContextLine &line : lines)
        for (const ContextLine &candidate : latest)
            if (candidate.seq == line.seq && candidate.revision > line.revision)
                line = candidate;
    return lines;
}

// 从最旧的一行数起，要并进摘要的有几行：剩下的不超过 budget，最新的一行总是留着
std::size_t linesToFold(const std::vector<ContextLine> &lines, std::size_t budget)
{
    std::size_t kept = 0;
    std::size_t first = lines.size();
    while (first > 0)
    {
        kept += utils::estimateTokens(lines[first - 1].text);
        if (kept > budget && first < lines.size())
            break;
        --first;
    }
    return first;
}

// 摘要抛了异常也只算没做成，否则“正在做”的记号会一直留着
std::string summaryOrEmpty(const ContinuousContext::Summarise &summarise, const std::string &digest,
                           const std::string &text)
{
    if (!summarise)
        return {};
    try
    {
        return summarise(digest, text);
    }
    catch (const std::exception &error)
    {
        LOG_WARNING("连续上下文做摘要出错：" + log_text::reasonOf(error));
        return {};
    }
}
} // namespace

ContinuousContext::ContinuousContext(ContextWording wording, ContextLimits limits)
    : wording(std::move(wording)), limits(limits)
{
}

ContinuousContext::Mark ContinuousContext::mark() const
{
    std::lock_guard<std::mutex> lock(mutex);
    return forgets;
}

std::optional<ContextRequest> ContinuousContext::append(Mark mark, const ContextTurn &turn,
                                                        const StillTrue &stillTrue, const Summarise &summarise)
{
    if (const std::optional<Folding> folding = beginFolding(mark, turn))
        finishFolding(*folding, summaryOrEmpty(summarise, folding->digest, folding->text));

    std::lock_guard<std::mutex> lock(mutex);
    if (mark != forgets)
        return std::nullopt;
    dropStale(turn.now);
    const std::string amendments = amendLines(turn.lines);
    if (!allStillTrue(stillTrue))
        reopen("写过的资料变了");

    // 重开时整段用的是改过的行，不用再补
    const bool opening = messages.empty();
    std::string content = takeInLines(turn);
    if (!opening)
        content += amendments;
    content += writeFacts(turn.facts);
    messages.push_back({"user", content + turn.moment + turn.ask});
    lastUsed = std::max(lastUsed, turn.now);
    return copyOut();
}

void ContinuousContext::forget()
{
    std::lock_guard<std::mutex> lock(mutex);
    ++forgets;
    clear("被要求忘掉");
}

void ContinuousContext::expire(std::int64_t now)
{
    std::lock_guard<std::mutex> lock(mutex);
    dropStale(now);
}

std::optional<ContinuousContext::Folding> ContinuousContext::beginFolding(Mark mark, const ContextTurn &turn)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (mark != forgets)
        return std::nullopt;
    dropStale(turn.now);
    // 别的轮次正在做：不等它，先接着往后写
    if (foldingNow != 0)
        return std::nullopt;

    std::vector<ContextLine> all = newLinesOf(turn);
    const std::size_t size = tokensInUse() + utils::estimateTokens(textOf(all));
    if (size <= limits.highWater)
        return std::nullopt;
    all.insert(all.begin(), lines.begin(), lines.end());
    all.resize(linesToFold(all, limits.lowWater));
    if (all.empty())
    {
        // 长出来的都是以前各轮的资料与提问，原文并不多：重开就够了
        reopen("太长");
        return std::nullopt;
    }

    Folding folding;
    folding.ticket = ++tickets;
    folding.digest = digest;
    folding.text = textOf(newestOf(all, turn.lines));
    folding.upToSeq = all.back().seq;
    folding.overdue = size > limits.highWater + limits.highWater / 2;
    foldingNow = folding.ticket;
    return folding;
}

void ContinuousContext::finishFolding(const Folding &folding, const std::string &merged)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (foldingNow != folding.ticket)
        return; // 这期间被清掉了，这份摘要已经没有对应的原文
    foldingNow = 0;
    if (merged.empty() && !folding.overdue)
    {
        LOG_WARNING("连续上下文的摘要没做成：先接着往后写，下一轮再试");
        return;
    }
    if (merged.empty())
        LOG_WARNING("连续上下文的摘要一直没做成，已经太长：丢掉最旧的一段重开");
    else
        digest = merged;
    lines.erase(std::remove_if(lines.begin(), lines.end(),
                               [&folding](const ContextLine &line) { return line.seq <= folding.upToSeq; }),
                lines.end());
    lastSeq = std::max(lastSeq, folding.upToSeq);
    reopen("太长");
}

void ContinuousContext::clear(const std::string &reason)
{
    digest.clear();
    lines.clear();
    lastSeq = 0;
    lastUsed = 0;
    foldingNow = 0;
    reopen(reason);
}

void ContinuousContext::reopen(const std::string &reason)
{
    messages.clear();
    written.clear();
    openedBecause = reason;
}

void ContinuousContext::dropStale(std::int64_t now)
{
    if (lastUsed > 0 && now - lastUsed >= limits.maxIdle)
    {
        clear("隔得太久");
        return;
    }
    const auto expired = std::remove_if(lines.begin(), lines.end(), [this, now](const ContextLine &line)
                                        { return now - line.at > limits.maxAge; });
    if (expired == lines.end())
        return;
    lines.erase(expired, lines.end());
    reopen("有原文过期");
}

std::size_t ContinuousContext::tokensInUse() const
{
    if (messages.empty())
        return utils::estimateTokens(digest) + utils::estimateTokens(textOf(lines));
    std::size_t tokens = 0;
    for (const ChatMessage &message : messages)
        tokens += utils::estimateTokens(message.content);
    return tokens;
}

std::vector<ContextLine> ContinuousContext::newLinesOf(const ContextTurn &turn) const
{
    std::vector<ContextLine> fresh;
    for (const ContextLine &line : turn.lines)
        if (line.seq > lastSeq && turn.now - line.at <= limits.maxAge)
            fresh.push_back(line);
    const bool starting = lastSeq == 0;
    if (starting && fresh.size() > limits.openingLines)
        fresh.erase(fresh.begin(), fresh.end() - static_cast<std::ptrdiff_t>(limits.openingLines));
    return fresh;
}

// 已经接过的行，内容后来改了的换成新的；返回要补的几句
std::string ContinuousContext::amendLines(const std::vector<ContextLine> &latest)
{
    std::string amendments;
    for (const ContextLine &line : latest)
    {
        const auto known = std::find_if(lines.begin(), lines.end(), [&line](const ContextLine &candidate)
                                        { return candidate.seq == line.seq; });
        if (known == lines.end() || known->revision >= line.revision)
            continue;
        *known = line;
        amendments += line.amendment + "\n";
    }
    return amendments;
}

bool ContinuousContext::allStillTrue(const StillTrue &stillTrue) const
{
    return std::all_of(written.begin(), written.end(), [&stillTrue](const ContextFact &fact)
                       { return fact.latestWins || stillTrue(fact); });
}

std::string ContinuousContext::takeInLines(const ContextTurn &turn)
{
    const std::vector<ContextLine> fresh = newLinesOf(turn);
    lines.insert(lines.end(), fresh.begin(), fresh.end());
    if (!fresh.empty())
        lastSeq = fresh.back().seq;

    if (!messages.empty())
        return fresh.empty() ? std::string() : wording.newLinesHeading + "\n" + textOf(fresh);
    std::string content;
    if (!digest.empty())
        content = wording.digestHeading + "\n" + digest + "\n\n";
    if (!lines.empty())
        content += wording.linesHeading + "\n" + textOf(lines);
    return content;
}

std::string ContinuousContext::writeFacts(const std::vector<ContextFact> &facts)
{
    std::string text;
    std::string heading;
    for (const ContextFact &fact : facts)
    {
        if (!needsWriting(fact))
            continue;
        if (fact.heading != heading && !fact.heading.empty())
            text += fact.heading + "\n";
        heading = fact.heading;
        text += fact.text + "\n";
        remember(fact);
    }
    return text;
}

bool ContinuousContext::needsWriting(const ContextFact &fact) const
{
    if (fact.text.empty())
        return false;
    const auto known = std::find_if(written.begin(), written.end(),
                                    [&fact](const ContextFact &candidate) { return candidate.key == fact.key; });
    if (known == written.end())
        return !fact.impliedAtStart;
    // 不许变的那种写过就不再写：上面刚核对过它现在仍成立
    return fact.latestWins && known->text != fact.text;
}

void ContinuousContext::remember(const ContextFact &fact)
{
    const auto known = std::find_if(written.begin(), written.end(),
                                    [&fact](const ContextFact &candidate) { return candidate.key == fact.key; });
    if (known == written.end())
        written.push_back(fact);
    else
        *known = fact;
}

ContextRequest ContinuousContext::copyOut()
{
    ContextRequest request;
    request.messages = messages;
    for (const ContextLine &line : lines)
        request.seqs.push_back(line.seq);
    for (const ContextFact &fact : written)
        request.factKeys.push_back(fact.key);
    request.digest = digest;
    request.openedBecause = std::exchange(openedBecause, std::string());
    return request;
}
