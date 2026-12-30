#ifndef MEMORY_STORE_H
#define MEMORY_STORE_H

#include "MemoryItem.h"
#include "StructuredFact.h"
#include "../Port/RecallReach.h"
#include "../utils/WallClock.h"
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
    std::string memoryKey;   // 属主下唯一：清掉这一项时按它找
    std::string value;       // 空 = 清掉这一项（当前事实停用、历史关闭）
    std::string canonicalText; // 给召回看的一句；空 = 召回与提取里都不出现（程序自己用的记号）
    int64_t sourceId = 0;      // 来源号：0 = 不随任何一轮对话回滚
    std::string origin;        // 在哪个会话里写下的（同 MemoryItem::origin）；空 = 不知道
    bool hasSourceRows = true; // 同 MemoryItem::has_source_rows
};

class MemoryStore
{
public:
    // clock：记忆的写入时间按它记（召回时同分的新的在前）；空 = 系统时钟
    explicit MemoryStore(const std::string &dbPath, WallClock clock = {});
    ~MemoryStore();

    MemoryStore(const MemoryStore &) = delete;
    MemoryStore &operator=(const MemoryStore &) = delete;

    bool isOpen() const;
    // rule 为 NewestSource 时只和还在用的那条比来源行号（相同算后写的新）：比它小的事实只进历史；
    // 开放记忆没有历史，这一条就不留
    void upsert(const MemoryItem &item, CurrentValueRule rule = CurrentValueRule::LastWritten);
    // saidAt：撤销的话出自哪一行。给了就不撤比它更晚说的
    void deactivate(uint64_t user_id, const std::string &memoryKey, std::optional<int64_t> saidAt = std::nullopt);
    // 撤回来源行号 ≥ firstSourceId 的记忆，事实退回之前的一版；行号是借来的（has_source_rows 为假）不受影响
    void deactivateBySourceFrom(uint64_t user_id, int64_t firstSourceId);
    // 仍有效的记忆与事实里，来源跨过 firstSourceId 的那些各出自哪一批（起点在它之前，终点不在）。
    // 撤回会把它们整批停用，之前的轮次要重新提取
    std::vector<SourceSpan> spansAcross(uint64_t user_id, int64_t firstSourceId);
    void clearUser(uint64_t user_id);
    // 下面的查询都收 reach（ADR-049）：够不着的来源当它不存在，不占条数，也不参与打分与规划。
    // 实体的名字与别名按实体行自己的来源算，够不着时只剩 subject_key
    std::vector<MemoryItem> search(uint64_t user_id, const std::vector<std::string> &queries,
                                   std::size_t limit, const RecallReach &reach = {});
    std::vector<StructuredFactResult> searchFacts(
        uint64_t user_id, const std::vector<StructuredFactQuery> &queries, std::size_t limit,
        const RecallReach &reach = {});
    std::vector<StructuredFactQuery> planFactQueries(uint64_t user_id,
                                                    const std::string &text,
                                                    std::size_t limit = 5, const RecallReach &reach = {});

    // 人物卡（ADR-032）：卡片的槽位存成事实表里 subject_key='user:self'、谓词以 card. 开头的当前事实，
    // 历史、按来源回滚、按人清除都沿用事实表的；不建新表、不加列。
    // cardSlots：某人当前有效的卡片事实；setCardSlot：写一个槽位，value 为空 = 清掉，
    // canonicalText 同 SubjectSlotWrite
    std::vector<SubjectSlot> cardSlots(uint64_t user_id);
    bool setCardSlot(uint64_t user_id, const std::string &predicate, const std::string &value,
                     const std::string &canonicalText, int64_t sourceId, const std::string &origin = {},
                     bool hasSourceRows = true);

    // 某个主体的一组事实（人物卡与群卡共用的机制，ADR-036）。属主 owner 是这些事实属于谁：人物卡是那个人，
    // 群卡不属于任何一个人，记为 0（QQ 号与群号同是数字、可能重号，群号不放进属主）。
    // subjectSlots：属主下主体 subjectKey 里谓词以 predicatePrefix 开头的当前事实（按谓词排序）；
    // setSubjectSlot：写一项，同主体同谓词的新值取代旧值、旧值在历史里记 superseded；value 为空 = 清掉；
    // clearSubject：删掉属主下这个主体的全部事实（当前、历史、实体行），返回删掉的当前事实条数
    std::vector<SubjectSlot> subjectSlots(uint64_t owner, const std::string &subjectKey,
                                          const std::string &predicatePrefix);
    bool setSubjectSlot(uint64_t owner, const SubjectSlotWrite &write);
    std::size_t clearSubject(uint64_t owner, const std::string &subjectKey);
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
    // 下面这些都在已持 dbMutex 时调用
    bool newerMemoryExists(uint64_t user_id, const std::string &memoryKey, int64_t sourceStartId);
    // 同一项还在用的事实比 item 说得晚时，返回它的来源行号
    std::optional<int64_t> newerFactStart(const MemoryItem &item);
    bool writeMemory(const MemoryItem &item, int64_t now);
    void upsertStructuredFact(const MemoryItem &item, int64_t now);
    // 把比当前值早的说法插进历史里它该在的位置，不动当前值；currentStartId 是当前值的来源行号
    void insertEarlierVersion(const MemoryItem &item, int64_t currentStartId, int64_t now);
    // 历史里加一版。validTo 为空 = 现在还在用的那一版
    void insertFactVersion(const MemoryItem &item, std::optional<int64_t> validTo, int64_t now);
    void deactivateStructuredFact(uint64_t user_id, const std::string &memoryKey,
                                  int64_t validToSourceId, const std::string &status);
    void restoreStructuredFactsBefore(uint64_t user_id, int64_t firstSourceId);
    // 撤掉从这一行起的开放记忆
    void withdrawMemoriesFrom(uint64_t user_id, int64_t firstSourceId);
    // 当前值不撤（行号是借来的，或说得比撤回点早），但历史里由被撤回的对话写下的版本要处理
    void withdrawVersionsBehindKeptFacts(uint64_t user_id, int64_t firstSourceId);
    const WallClock clock;
    sqlite3 *db = nullptr;
    mutable std::mutex dbMutex;
};

#endif // MEMORY_STORE_H
