#ifndef MEMORY_ITEM_H
#define MEMORY_ITEM_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct MemoryItem
{
    int64_t id = 0;
    uint64_t user_id = 0;
    std::string memory_key;
    std::string memory_type;
    std::string canonical_text;
    std::string search_text;
    std::string subject_key;
    std::string subject_type;
    std::string subject_name;
    std::vector<std::string> subject_aliases;
    std::string predicate;
    std::string value_text;
    double importance = 0.5;
    double confidence = 0.5;
    int64_t source_start_id = 0;
    int64_t source_end_id = 0;
    // 来自哪个会话（ADR-049）：不透明的会话标识，空 = 不知道来源
    std::string origin;
    // 来源行号是否指向 conversations 里它自己的行。假 = 行号是借来的，只用来排先后：不能拿它取原文，也不按它撤回
    bool has_source_rows = true;
    int64_t created_at = 0;
    int64_t updated_at = 0;
    bool active = true;
    double relevance = 0.0;
};

// 某个主体的一项当前事实（人物卡、群卡的一格）
struct SubjectSlot
{
    std::string predicate;
    std::string value;
    std::string origin; // 同 MemoryItem::origin
};

struct MemoryTurn
{
    std::string user_text;
    std::string assistant_text;
    int64_t source_start_id = 0;
    int64_t source_end_id = 0;
    std::string origin;          // 同 MemoryItem::origin
    bool has_source_rows = true; // 同 MemoryItem::has_source_rows
};

// 两句话都没落库的一轮：没有行号，分不清它在别的轮次之前还是之后
inline bool isUnsaved(const MemoryTurn &turn)
{
    return turn.source_start_id <= 0 && turn.source_end_id <= 0;
}

// 一批对话的来源行号从哪到哪、来自哪个会话（空 = 不知道，或混着几个会话）
struct SourceSpan
{
    int64_t start_id = 0;
    int64_t end_id = 0;
    std::string origin;
};

// 同一件事有两种说法时，哪一种算现在的
enum class CurrentValueRule
{
    LastWritten,  // 后写进来的
    NewestSource, // 来源行号大的：早说的话晚写进来时，不改现在的值
};

struct MemoryMutation
{
    std::string action;
    MemoryItem item;
};

// 写之前先查（S3c，ADR-038）：提取一批对话前列给提取模型的、这个人已有的主体与已有记忆。只读，代码不判断语义
struct KnownSubject
{
    std::string key;     // subject_key
    std::string name;    // 规范名
    std::string aliases; // 别名，空格分隔
};

struct KnownMemory
{
    std::string label; // memory_key，或“subject_key · predicate”
    std::string text;
};

struct ExtractionContext
{
    std::vector<KnownSubject> subjects;
    std::vector<KnownMemory> related;
};

// 写入质量的规则常量（S3c，ADR-038）
struct MemoryWriteQualityRules
{
    static constexpr std::size_t kMaxSubjects = 30;        // 列给提取模型的主体至多几个（这段对话提到的排前面）
    static constexpr std::size_t kMaxRelatedFacts = 12;    // 相关的已有事实至多几条
    static constexpr std::size_t kMaxRelatedMemories = 12; // 相关的已有记忆至多几条
    static constexpr std::size_t kMaxAliases = 16;         // 一个主体至多记几个别名（多了留最近的）
    static constexpr std::size_t kMaxAliasExpansions = 8;  // 召回时一次至多补几个别名
};

#endif // MEMORY_ITEM_H
