#ifndef MEMORY_STORE_H
#define MEMORY_STORE_H

#include "MemoryItem.h"
#include "StructuredFact.h"
#include "../Port/RecallReach.h"
#include "../utils/WallClock.h"
#include "../Persistence/SqliteConnection.h"
#include <cstddef>
#include <mutex>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

// 某个主体的一项事实的写入（人物卡、群卡共用，ADR-032 / ADR-036）
struct SubjectSlotWrite
{
    std::string subjectKey;  // user:self / group:<群号> …
    std::string subjectType; // user / group …
    std::string subjectName; // 进实体表的名字（不渲染给她看）
    std::string predicate;   // 谓词（含保留前缀，如 card.）
    std::string memoryKey;   // 属主下唯一
    std::string value;       // 空 = 清掉这一项（当前事实停用、历史关闭）
    std::string canonicalText; // 给召回看的一句；空 = 召回与提取里都不出现（程序自己用的记号）
    int64_t sourceId = 0;      // 来源号：0 = 不随任何一轮对话回滚
    std::string origin;        // 在哪个会话里写下的（同 MemoryItem::origin）；空 = 不知道
    bool hasSourceRows = true; // 同 MemoryItem::has_source_rows
};

// 一句话写进记忆库的结果
enum class MemoryWriteResult
{
    Written,
    Forgotten,
    Unchanged, // 已经有更晚的说法、或之后要求过忘掉：现在的记忆没动，早的事实至多进历史
    NotFound,  // 要忘的没找到
    Failed,    // 库没写成，什么都没动
};

// 一批写入里各有几条
struct MemoryWriteCounts
{
    std::size_t written = 0;
    std::size_t forgotten = 0;
    std::size_t unchanged = 0;
    std::size_t notFound = 0;
};

class MemoryStore
{
public:
    // clock：记忆的写入时间按它记（召回时同分的新的在前）；空 = 系统时钟
    explicit MemoryStore(const std::string &dbPath, WallClock clock = {});

    MemoryStore(const MemoryStore &) = delete;
    MemoryStore &operator=(const MemoryStore &) = delete;

    bool isOpen() const;
    // 从对话里整理出来的写入（ADR-054）。现在的值按来源行号定（相同算后写的新）：说得比现在的早，事实只进历史，
    // 开放记忆没有历史就不留；说得比“忘掉它”早的都不留。
    // 一项事实就是 subject_key · predicate，模型怎么称呼它都认到这一项上（factNamed），它在 memories 里只留一条
    MemoryWriteResult upsert(const MemoryItem &item);
    // named 里只看名字（主体与谓词、memory_key，给哪样都行）与来源；撤不掉在它之后说的
    MemoryWriteResult forget(const MemoryItem &named);
    // 一批一起写，action 为 delete 的是忘掉。有一条没写成就整批都不写，返回空
    std::optional<MemoryWriteCounts> apply(const std::vector<MemoryMutation> &mutations);
    // 撤回来源行号 ≥ firstSourceId 的记忆，事实退回之前的一版；行号是借来的（has_source_rows 为假）不受影响
    void deactivateBySourceFrom(uint64_t user_id, int64_t firstSourceId);
    // 仍有效的记忆与事实里，来源跨过 firstSourceId 的那些各出自哪一批（起点在它之前，终点不在）。
    // 撤回会把它们整批停用，之前的轮次要重新提取
    std::vector<SourceSpan> spansAcross(uint64_t user_id, int64_t firstSourceId);
    // 这个人的全部记忆一起删；没删成返回假，一条都不会少
    bool clearUser(uint64_t user_id);
    // 下面的查询都收 reach（ADR-049）：够不着的来源当它不存在，不占条数，也不参与打分与规划。
    // 实体的名字与别名按实体行自己的来源算，够不着时只剩 subject_key。
    // 返回 std::optional 的查询，空 = 不知道（库没打开或没读成），和“没有”是两回事；别的查询没读成时当作没有
    std::optional<std::vector<MemoryItem>> search(uint64_t user_id, const std::vector<std::string> &queries,
                                                  std::size_t limit, const RecallReach &reach = {});
    std::optional<std::vector<StructuredFactResult>> searchFacts(
        uint64_t user_id, const std::vector<StructuredFactQuery> &queries, std::size_t limit,
        const RecallReach &reach = {});
    std::vector<StructuredFactQuery> planFactQueries(uint64_t user_id,
                                                    const std::string &text,
                                                    std::size_t limit = 5, const RecallReach &reach = {});

    // 人物卡（ADR-032）：卡片的槽位存成事实表里 subject_key='user:self'、谓词以 card. 开头的当前事实，
    // 历史、按来源回滚、按人清除都沿用事实表的；不建新表、不加列。
    // cardSlots：某人当前有效的卡片事实；setCardSlot：写一个槽位，value 为空 = 清掉，
    // canonicalText 同 SubjectSlotWrite
    std::optional<std::vector<SubjectSlot>> cardSlots(uint64_t user_id);
    bool setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                     const std::string &canonicalText, int64_t sourceId, const std::string &origin = {},
                     bool hasSourceRows = true);

    // 某个主体的一组事实（人物卡与群卡共用的机制，ADR-036）。属主 owner 是这些事实属于谁：人物卡是那个人，
    // 群卡不属于任何一个人，记为 0（QQ 号与群号同是数字、可能重号，群号不放进属主）。
    // subjectSlots：属主下主体 subjectKey 里谓词以 predicatePrefix 开头的当前事实（按谓词排序）；
    // setSubjectSlot：写一项，同主体同谓词的新值取代旧值、旧值在历史里记 superseded；value 为空 = 清掉；
    // 当场写的就是现在的值，不和已有的比来源先后。没写成返回假；
    // clearSubject：删掉属主下这个主体的全部事实（当前、历史、实体行），返回删掉的当前事实条数；没删成返回空，什么都不少
    std::optional<std::vector<SubjectSlot>> subjectSlots(uint64_t owner, const std::string &subjectKey,
                                                         const std::string &predicatePrefix);
    bool setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write);
    std::optional<std::size_t> clearSubject(uint64_t owner, const std::string &subjectKey);
    // 属主下主体以 subjectPrefix 开头、谓词以 predicatePrefix 开头的当前事实用过的谓词，按用过的主体数从多到少
    //（群卡的跨群项名用，S3c）
    std::vector<std::string> predicatesInUse(uint64_t owner, const std::string &subjectPrefix,
                                             const std::string &predicatePrefix);

    // 写之前先查（S3c，ADR-038）：这个人名下的主体（text 里提到名字或别名的排前面，其余按最近更新）与和 text
    // 相关的已有事实、记忆（与聊天召回同一套打分）；人物卡的槽位不列。只读，代码不判断语义
    ExtractionContext extractionContext(uint64_t user_id, const std::string &text, const RecallReach &reach = {});
    // 别名展开（S3c）：queries 里提到某个主体的名字或别名时，补上它的其他叫法（至多 limit 个，已在查询里的不补）
    std::vector<std::string> aliasExpansions(uint64_t user_id, const std::vector<std::string> &queries,
                                             std::size_t limit, const RecallReach &reach = {});

private:
    // 下面这些在 MemoryStoreWrites.cpp，都在已持 dbMutex 时调用；出错抛 SqliteError
    struct FactId
    {
        std::string subject;
        std::string predicate;
    };
    MemoryWriteResult applyOne(const MemoryMutation &mutation);
    // 现在的记忆动了返回真
    bool writeStatement(MemoryItem item);
    // 忘掉了什么返回真；不管有没有都留一块墓碑
    bool forgetNamed(const MemoryItem &named);
    // 模型给的名字说的是哪一项已知的事实；不是事实、分不清是哪一项时为空
    std::optional<FactId> factNamed(const MemoryItem &item);
    // 沿用这项事实已有的 memory_key，缺的结构化字段补上
    void adoptIdentity(MemoryItem &item, const FactId &fact);

    bool newerMemoryExists(const MemoryItem &item);
    // 同一项还在用的事实比 item 说得晚时，返回它是哪一行说的
    std::optional<int64_t> newerFactSaidAt(const MemoryItem &item);
    // item 说过之后又要求忘掉它
    bool forgottenLater(const MemoryItem &item, const std::optional<FactId> &fact);
    // fact 为空 = 没认出是哪一项，按给的 memory_key 记。forgottenType：忘掉的那条开放记忆的类型，空 = 当时没有这条；
    // “忘掉”被撤回时据此知道要不要把它放回来
    void leaveTombstone(const MemoryItem &named, const std::optional<FactId> &fact, const std::string &forgottenType);

    void writeMemory(const MemoryItem &item);
    // 按 memory_key 停用一条开放记忆，返回它的类型；没有返回空
    std::string forgetMemory(const MemoryItem &named);
    // 停用这项事实在 memories 里的各条（以前用过的 memory_key 与 givenKey），keptKey 那条留下；返回停用几条
    std::size_t retireCopies(uint64_t user_id, const FactId &fact, const std::string &givenKey,
                             const std::string &keptKey, int64_t said);

    void upsertStructuredFact(const MemoryItem &item);
    void upsertEntity(const MemoryItem &item);
    // 把比当前值早的说法插进历史里它该在的位置，不动当前值
    void insertEarlierVersion(const MemoryItem &item, int64_t currentSaidAt);
    // 历史里加一版。validTo 为空 = 现在还在用的那一版
    void insertFactVersion(const MemoryItem &item, std::optional<int64_t> validTo);
    // 撤销一项事实里不晚于 said 说的（0 = 全部）；历史记到 closedAt 为止（0 = 记到各自的来源）。返回动了几行
    std::size_t retractFact(uint64_t user_id, const FactId &fact, int64_t said, int64_t closedAt);

    // 撤掉从这一行起的开放记忆
    void withdrawMemoriesFrom(uint64_t user_id, int64_t firstSourceId);
    // “忘掉”那句话也被撤回：墓碑作废，它撤销的放回来。返回涉及的事实
    std::vector<FactId> liftTombstonesFrom(uint64_t user_id, int64_t firstSourceId);
    void reopenMemory(uint64_t user_id, const std::string &memoryKey, int64_t firstSourceId);
    void reopenVersions(uint64_t user_id, const FactId &fact, int64_t forgottenAt);
    // 当前值不撤（行号是借来的，或说得比撤回点早），但历史里由被撤回的对话写下的版本要处理
    void withdrawVersionsBehindKeptFacts(uint64_t user_id, int64_t firstSourceId);
    // 当前值要撤的退回最近的一版；reopened 里现在没有值的也是
    void restoreStructuredFactsBefore(uint64_t user_id, int64_t firstSourceId, const std::vector<FactId> &reopened);
    const WallClock clock;
    SqliteConnection db;
    mutable std::mutex dbMutex;
};

#endif // MEMORY_STORE_H
