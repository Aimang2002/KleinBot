#ifndef TOOL_CONTEXT_H
#define TOOL_CONTEXT_H

#include "../Port/CardNoteReach.h"
#include "../Port/Conversation.h"
#include "../Port/RecallReach.h"
#include <cstdint>
#include <string>
#include <vector>

// 工具调用期上下文：承载每次调用才确定的信息（与工具实例无关）
// 工具是全用户共享单例，user_id 每次对话都变，故走调用参数而非构造注入
struct ToolContext
{
    uint64_t user_id = 0;
    // 这句话在会话历史里的行号；没写进历史时为 0
    int64_t user_message_id = 0;
    std::string user_text;
    // 共享上下文作用域（ADR-019）：群聊时为群号，私聊/无为 0。
    // 图片类工具据此先查该作用域的短时资产库（24h），再回退 user_id 的个人永久库；
    // 生成结果在作用域非 0 时存进作用域库，不进个人库
    uint64_t shared_scope_id = 0;
    // 这次对话的会话标识（Port/Conversation.h）：不透明文字，工具自己调模型时原样带给用量统计
    std::string conversation_id;
    // 召回类工具够得着哪些来源、怎么称呼它们。只由调用方给，工具参数里没有它
    RecallReach recall_reach;
    // 这一轮写进长期记忆时怎么记来源（同 MemoryItem::has_source_rows）。真 = user_message_id 就是说话人自己的行；
    // 假 = 没有自己的行，用 borrowed_source_id，它只用来排先后
    bool has_source_rows = true;
    int64_t borrowed_source_id = 0;
    // 这次回复实际用的模型；空 = 调用方没给
    std::string model_name;
    // 真 = user_id 自己的图片只有给了编号才能取，不拿“最近一张”凑数
    bool user_images_by_id_only = false;
    // 看得到谁的卡片，不在里面的一律看不到。同 recall_reach，只由调用方给。它与召回查谁（user_id）是两回事
    std::vector<uint64_t> readable_cards;
    // 谁的卡片不受 card_notes 限制：可以整张看，看不看得见都能改
    std::vector<uint64_t> whole_cards;
    // 卡片上她记的内容哪些给别人看、怎么说明来源
    CardNoteReach card_notes;
    // 改完卡片念回来时，whole_cards 里的人要不要整张念；假 = 也按 card_notes
    bool echo_whole_cards = false;
    // 列提醒时怎么说每条是在哪设的；空 = 不说
    OriginNameOf reminder_place_of;
};

// 一次对话所在的场合（工具按 Tool::offeredIn 声明自己适用哪里）。
// 群聊 = 有共享作用域（shared_scope_id 非 0），与 ADR-019 同一判据。
// 管理员私聊是私聊的一种，单列出来只为部署者专用的工具（认识账本，ADR-028）：
// 默认 offeredIn 恒真的工具在两种私聊里一样开放，只在群里开放的工具两种私聊里都没有
enum class ToolVenue
{
    Private,
    Group,
    ManagerPrivate,
};

// managerId 为 0（没配管理员）时没有管理员私聊
inline ToolVenue venueOf(uint64_t sharedScopeId, uint64_t userId, uint64_t managerId)
{
    if (sharedScopeId != 0)
        return ToolVenue::Group;
    return managerId != 0 && userId == managerId ? ToolVenue::ManagerPrivate : ToolVenue::Private;
}

#endif // TOOL_CONTEXT_H
