#ifndef CONTINUOUS_CONTEXT_H
#define CONTINUOUS_CONTEXT_H

/*
 * 只往后接的上下文（ADR-056）：多人会话里，每一轮在上一轮的请求后面接新的一段，发过的一个字都不改，
 * 后一轮的请求就以前一轮的请求开头，供应商的前缀缓存才用得上。
 *
 * 它只认四样东西：带编号的一行文字、一组有键的资料、此刻与提问、插在行与行之间的说明。
 * 行和说明怎么写、资料从哪来，都由调用方给。
 *
 * 重开 = 丢掉发过的各段，用还留着的行重新拼第一段。只在这几种情况：
 *   - 隔得太久（maxIdle）：缓存已经冷了，从最近几行开始，摘要也不带；
 *   - 太长（highWater）：旧的行并进摘要，留下不超过 lowWater 的原文；
 *   - 写过的资料不再成立；
 *   - 有行超过了 maxAge；
 *   - 被要求忘掉（forget）。
 *
 * 线程安全：每一轮在锁内接上自己那段并拷一份出去，之后用那一份。做摘要要调模型，在锁外。
 */
#include "../Port/ChatRequest.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct ContextLine
{
    std::int64_t seq = 0; // 编号，越晚越大；接没接过按它认
    std::int64_t at = 0;  // 时刻（unix 秒）
    std::string text;
    int revision = 0;      // 内容改过几回，越大越新
    std::string amendment; // 接过之后内容才改的，在新的一段里补这一句
};

// 一轮做完之后补记的说明：排在那一轮看得到的行之后，和行一样重开时留着、并进摘要、到期就删
struct ContextNote
{
    std::int64_t at = 0; // 内容最早是什么时候的，到期按它算
    std::string text;
};

struct ContextFact
{
    std::string heading; // 标题相同且挨着的写在一个标题下；可空
    std::string key;
    std::string text; // 空 = 这一轮没有
    // 假：写过的一旦不再成立就得重开。真：以最新的为准，变了就接着写新的
    bool latestWins = false;
    // 一开始就是这样，不必写；写过别的说法之后变回来才写
    bool impliedAtStart = false;
};

struct ContextTurn
{
    std::vector<ContextLine> lines; // 手头全部的行，编号从小到大；哪些是新的由上下文自己判断
    std::vector<ContextFact> facts;
    std::string moment; // 此刻
    std::string ask;    // 提问
    std::int64_t now = 0;
};

struct ContextRequest
{
    std::vector<ChatMessage> messages;
    std::vector<std::int64_t> seqs;    // 原文在请求里的行
    std::int64_t upToSeq = 0;          // 接到哪一行了，addNotes 用
    std::vector<std::string> factKeys; // 写在请求里的资料，包括以前几轮写的
    std::string digest;
    std::string openedBecause; // 这一轮重新拼了第一段时的原因，写日志用；空 = 接着上一轮
};

struct ContextWording
{
    std::string digestHeading;   // 更早的摘要
    std::string linesHeading;    // 第一段里的行
    std::string newLinesHeading; // 之后各段里的行
};

// 资源预算，初值；token 是估算（utils::estimateTokens）
struct ContextLimits
{
    std::size_t highWater = 10000;
    std::size_t lowWater = 4000;
    std::size_t openingLines = 30;
    std::int64_t maxIdle = 30 * 60;
    std::int64_t maxAge = 24 * 60 * 60;
};

class ContinuousContext
{
public:
    using Mark = std::uint64_t;
    // 写过的这条资料现在还成立吗。在锁内调用，不能做网络请求
    using StillTrue = std::function<bool(const ContextFact &)>;
    // 把一段原文并进旧摘要，没做成返回空串。在锁外调用
    using Summarise = std::function<std::string(const std::string &oldDigest, const std::string &lines)>;

    explicit ContinuousContext(ContextWording wording, ContextLimits limits = {});

    // 读这一轮的材料之前取；取了之后被要求忘掉，append 就不再收这份材料
    Mark mark() const;
    // 接上这一轮，返回整份请求历史。返回空 = 材料读完之后被要求忘掉了，调用方重新读一遍再来
    std::optional<ContextRequest> append(Mark mark, const ContextTurn &turn, const StillTrue &stillTrue,
                                         const Summarise &summarise);
    // 记下这一轮的说明，写进下一轮的请求。afterSeq 是这一轮请求的 upToSeq，mark 是这一轮用的那个；
    // 这期间被要求忘掉，或隔得太久已经清掉，就不收
    void addNotes(Mark mark, std::int64_t afterSeq, const std::vector<ContextNote> &added, std::int64_t now);
    void forget();
    // 清掉过期的内容：没有新的一轮时，内存里也不多留
    void expire(std::int64_t now);

private:
    struct Note
    {
        std::uint64_t id = 0;
        std::int64_t afterSeq = 0;
        std::int64_t at = 0;
        std::string text;
        bool written = false; // 写进发过的某一段了
    };
    // 行与说明排在一起之后的一项；说明的 seq 是它前面那一行的
    struct Piece
    {
        std::int64_t seq = 0;
        std::uint64_t noteId = 0; // 0 = 这是一行
        std::string text;
    };
    // 正在并进摘要的一段
    struct Folding
    {
        std::uint64_t ticket = 0;
        std::string digest;
        std::string text;
        std::int64_t upToSeq = 0;          // 并进去的行到哪一条；0 = 没有行
        std::vector<std::uint64_t> noteIds; // 并进去的说明
        bool overdue = false; // 长得不能再等：没做成也要丢掉这一段
    };

    std::optional<Folding> beginFolding(Mark mark, const ContextTurn &turn);
    void finishFolding(const Folding &folding, const std::string &merged);

    // 以下都要求已持锁
    void clear(const std::string &reason);
    void reopen(const std::string &reason);
    void dropStale(std::int64_t now);
    std::size_t tokensInUse() const;
    std::vector<ContextLine> newLinesOf(const ContextTurn &turn) const;
    std::vector<Piece> inOrder(const std::vector<ContextLine> &someLines) const;
    static std::size_t piecesToFold(const std::vector<Piece> &pieces, std::size_t budget);
    std::string unwrittenNotes() const;
    std::string amendLines(const std::vector<ContextLine> &latest);
    bool allStillTrue(const StillTrue &stillTrue) const;
    std::string takeInLines(const ContextTurn &turn);
    std::string writeFacts(const std::vector<ContextFact> &facts);
    bool needsWriting(const ContextFact &fact) const;
    void remember(const ContextFact &fact);
    ContextRequest copyOut();

    const ContextWording wording;
    const ContextLimits limits;

    mutable std::mutex mutex;
    Mark forgets = 0;
    std::string digest;
    std::vector<ContextLine> lines;   // 原文还在请求里的行
    std::vector<Note> notes;          // 原文还在请求里或等着写进下一段的说明，按 afterSeq、先后排
    std::vector<ContextFact> written; // 写在请求里的资料
    std::vector<ChatMessage> messages; // 发过的各段；空 = 下一轮拼第一段
    std::int64_t lastSeq = 0;          // 接到哪一行了；0 = 还没开始
    std::int64_t lastUsed = 0;
    std::string openedBecause = "第一次";
    std::uint64_t tickets = 0;
    std::uint64_t lastNoteId = 0;
    std::uint64_t foldingNow = 0; // 正在做的是哪一次摘要；0 = 没有
};

#endif // CONTINUOUS_CONTEXT_H
