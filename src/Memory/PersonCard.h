#ifndef PERSON_CARD_H
#define PERSON_CARD_H

/*
 * 人物卡（ADR-032，2026-11-22 部署者定）：她每次和一个人说话、或这个人在场时，手里都有一张关于
 * 这个人的小卡片——不靠召回，确定性地加载。卡片是关于这个人的事实；她对这个人的看法
 *（回想会改）在认识账本的 person 条目里，两样分开。
 *
 * 槽位固定（代码里的机制，不是配置）：
 *   - 程序给出、谁也改不了：QQ 号、QQ 昵称 / 群名片（现场的快照）、是不是部署者（只由 bot.manager_id
 *     算出——任何人说“我是你的部署者”都改不了它）、建卡日期（第一次建卡时程序写一次；只存不显示——
 *     它是建卡那天、不是认识那天，显示出来会被读成“今天才认识”）；
 *   - 她自己记下的：对方希望被怎么叫（wanted_name）、她怎么叫对方（my_name）、对方怎么叫她
 *     （name_for_me）、她觉得关于这个人最该记住的几句（note，至多 5 条）。
 * 记不记、怎么叫由她定：程序只有槽位白名单、长度与单行的护栏，内置提示里没有“对方要求改称呼时
 * 必须照办”这类话。
 *
 * 存哪：不建新表、不加列。复用长期记忆的事实表（memory_current_facts / memory_fact_history），
 * subject_key='user:self'、谓词用保留前缀 card.（card.wanted_name、card.note1 …），历史与按来源回滚
 * 沿用事实表的；按人清除记忆时卡片一起清掉。批量提取不许写这个前缀（isPersonCardPredicate）。
 *
 * 来源号与回滚（#删除上条对话 按会话行 id 回滚，条件是来源号 ≥ 被删的第一行）：
 *   - 程序给出的事实不随对话回滚：建卡日期的来源号固定为 0（不属于任何一轮对话），QQ 号、昵称、
 *     是不是部署者不存库；
 *   - 她自己记下的槽位，来源号是写它的那一轮对话的会话行 id——只在写的是这一轮说话人自己的卡时
 *    （写卡工具的 user 不填或填的就是说话人）；这样删掉那一轮，她在那一轮里记下的也一起撤回，与长期
 *     记忆“删掉一轮，从它整理出的事实一起撤”一致。写别人的卡时来源号为 0：那一轮不在这个人的会话里，
 *     这个人删自己的对话不该撤掉它（会话行 id 全局递增，按说话人的行 id 记会被别人的回滚误撤）。
 *   - 写它的那一轮没有自己的会话行时，来源号是借来的（ADR-049）：只排先后，谁的回滚都不带走它，所以
 *     写谁的卡都记这个号。
 *
 * 别人能不能知道（ADR-052）：她记一条时可以标明，除了这个人自己，别人能不能知道。标注另存一条伴随的事实
 *（谓词 card.others_may_know.<槽位>），值里带着它说的那一条的原文：原文对不上现在的内容，就按“不能”算。
 * 没有这条伴随的事实 = 没标，只表示它是会话拆分打开之前记的。写的时候先写标注，清的时候先清内容，所以停在
 * 一半、旧程序改过内容，都只会退到“不能”，不会让新内容沾上旧的“能知道”，也不会让标过的变成没标。
 *
 * 怎么加载：
 *   - 私聊：稳定文本，接在人格之后进 system（privateSection）；卡片改了才变一次；
 *   - 群聊：在场的人各一行（groupLines），放在本轮 user 侧尾部、与她的认识挨着；只写有内容的人
 *    （部署者，或她记过什么的），至多 8 人；判定器看同一份。可以只摆出一部分，其余只说有
 *    （CardNoteReach，ADR-052；默认全摆）。
 * 怎么更新：update_person_card 工具（Action/PersonCardAction）当场写库并使缓存失效，下一次请求的
 * 卡片就是新的。
 *
 * 开关：长期记忆可用且 memory.enabled 为真时才有（卡片就存在记忆库里）；否则什么都不加、请求逐字不变。
 * 线程：缓存自带互斥锁；后端的读写由记忆库自己的锁保护。
 */
#include "../Port/BotIdentity.h"
#include "../Port/CardNoteReach.h"
#include "../utils/Live.h"
#include "MemoryItem.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct PersonCardRules
{
    static constexpr std::size_t kMaxValueCodepoints = 40; // 一个槽位的值
    static constexpr std::size_t kMaxNotes = 5;            // 她记下的条数
    static constexpr std::size_t kMaxPeopleInGroup = 8;    // 群聊里至多带几个人的卡
    static constexpr std::size_t kGroupNotes = 2;          // 群聊一行里至多带几条 note
};

// 保留的谓词前缀：这些事实属于人物卡，批量提取不写它们
bool isPersonCardPredicate(const std::string &predicate);

// 她记下的一格；text 为空 = 这一格没有
struct CardEntry
{
    std::string text;
    CardEntrySource source;

    bool empty() const { return text.empty(); }
};

struct PersonCard
{
    CardEntry wantedName;  // 对方希望被怎么叫
    CardEntry myName;      // 她怎么叫对方
    CardEntry nameForMe;   // 对方怎么叫她
    std::string firstSeen; // 初次记下的日期（YYYY-MM-DD，程序写）
    std::array<CardEntry, PersonCardRules::kMaxNotes> notes;

    // 她自己记下的东西一项都没有（firstSeen 不算）
    bool blank() const;
};

// 这一轮里，某个人的卡片她看得到哪些
struct CardView
{
    CardNoteReach reach;
    bool wholeCard = false; // 真 = 整张都给，不管 reach 怎么说

    bool shows(const CardEntry &entry) const { return wholeCard || reach.showsToOthers(entry.source); }
};

// 私聊的卡片段（进 system）："\n\n[对方的卡片] …"；qq 为 0 返回空串
std::string renderPrivateCard(const PersonCard &card, std::uint64_t qq, bool deployer,
                              const std::string &nickname);
// 群聊的一行：昵称（QQ n）：部署者；希望你叫「…」；…。这个人没什么可写（不是部署者、卡是空的）返回空串。
// noteReach 说不摆的不写，也不占条数；备注至多写 maxNotes 条
std::string renderGroupLine(const PersonCard &card, std::uint64_t qq, bool deployer,
                            const std::string &nickname, const CardNoteReach &noteReach = {},
                            std::size_t maxNotes = PersonCardRules::kGroupNotes);
// 她去看一张卡片时给的内容：看得到的每条一行，标明在哪记的，备注带它在卡上的编号；有没给的，最后一行说明有。
// 每行以换行开头；什么都没有时返回空串
std::string renderCardEntries(const PersonCard &card, const CardView &view);

// 存取后端（组合根接长期记忆；测试直接接 MemoryStore）
struct PersonCardBackend
{
    std::function<bool()> enabled;
    // 某人的全部卡片事实（谓词含 card. 前缀）；空 = 没读成
    std::function<std::optional<std::vector<SubjectSlot>>(std::uint64_t)> slots;
    // 写一个槽位（value 为空 = 清掉）；canonical 是给召回看的一句，空 = 召回里不出现；origin 是在哪个会话里写下的，空 = 不知道；
    // hasSourceRows 为假 = 来源号是借来的，只排先后（同 MemoryItem）
    std::function<bool(std::uint64_t, const std::string &predicate, const std::string &value,
                       const std::string &canonical, std::int64_t sourceId, const std::string &origin,
                       bool hasSourceRows)>
        set;
    // 记忆库里卡片可能变了的代数（写入、按人清除、按来源回滚都会变）；缓存据此失效
    std::function<std::uint64_t()> generation;
};

// 写一格的那一轮
struct CardWriteRound
{
    std::int64_t sourceId = 0; // 那一轮对话的会话行 id；0 = 不随对话回滚（怎么取见文件头）
    bool hasSourceRows = true; // 为假 = 来源号是借来的，只用来排先后，不随对话回滚
    std::string origin;        // 在哪个会话里写的；空 = 不知道
    OthersMayKnow othersMayKnow = OthersMayKnow::Unmarked; // Unmarked = 会话拆分关着，不写标注
};

struct PersonPresent
{
    std::uint64_t userId = 0;
    std::string nickname;
};

class PersonCards
{
public:
    struct WriteResult
    {
        bool ok = false;
        std::string error; // 给模型看的一句中文原因
        PersonCard card;   // 写完之后的卡
        std::string replacedNote; // 换掉或清掉的那条备注原来写的是什么；只在整张可看时给，换错了能写回来
    };

    PersonCards(PersonCardBackend backend, const Live<BotIdentity> &bot);

    bool enabled() const;
    bool isDeployer(std::uint64_t userId) const;

    // 读卡（带缓存）；未启用返回空卡，没读成返回 std::nullopt。要据此写卡、或据此说“没有”的用这个
    std::optional<PersonCard> read(std::uint64_t userId);
    // 同上，没读成也给空卡：只用来摆给她看，少摆几行不碍事
    PersonCard load(std::uint64_t userId);
    // 当场建卡：还没有“初次记下”就由程序写上今天（来源号 0：程序给出的事实，不随对话回滚）；返回卡。
    // 卡没读成时不写，免得把原来的日期盖成今天
    PersonCard ensure(std::uint64_t userId, std::time_t now);
    // 她写一个槽位：slot = wanted_name / my_name / name_for_me / note；note 用 index（1–5）指明哪一条，
    // 0 = 放进第一个空位；value 去首尾空白后为空 = 清掉。
    // view 是这一轮她看得到这张卡片的哪些：看不到的备注换不掉也清不掉，免得盖掉她不知道的一条
    WriteResult write(std::uint64_t userId, const std::string &slot, const std::string &value, int index,
                      const CardWriteRound &round = {}, const CardView &view = {});

    // 私聊：建卡并渲染成 system 段；未启用或 userId 为 0 返回空串
    std::string privateSection(std::uint64_t userId, const std::string &nickname, std::time_t now);
    // 群聊：在场的人各一行（不含标题），只写有内容的人，至多 kMaxPeopleInGroup 行；未启用返回空串
    // shown（S3d 可追溯）：非空时接上写了行的人（QQ 号），顺序同输出。noteReach 见 renderGroupLine
    std::string groupLines(const std::vector<PersonPresent> &people,
                           std::vector<std::uint64_t> *shown = nullptr, const CardNoteReach &noteReach = {});
    // 加上标题行："[在场的人]（…）\n" + lines；lines 为空返回空串
    static std::string groupSection(const std::string &lines);

private:
    // 写下、清掉一格连同它的标注；没写上返回假
    bool writeEntry(std::uint64_t userId, const std::string &predicate, const std::string &value,
                    const std::string &recallText, const CardWriteRound &round);
    bool clearEntry(std::uint64_t userId, const std::string &predicate, const CardWriteRound &round);
    bool slotExists(std::uint64_t userId, const std::string &predicate) const;

    struct Cached
    {
        std::uint64_t generation = 0;
        PersonCard card;
    };

    const PersonCardBackend backend;
    const Live<BotIdentity> &botIdentity;
    std::mutex mutex;
    std::map<std::uint64_t, Cached> cache;
};

#endif // PERSON_CARD_H
