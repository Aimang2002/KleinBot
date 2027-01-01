#ifndef AFFECT_SELF_PORTRAIT_H
#define AFFECT_SELF_PORTRAIT_H

/*
 * “揉成自己的样子”（#7）的纯函数部分：材料怎么写成请求、她的回答怎么读、哪些改动收得下。
 * 不碰数据库、不调模型、不看时钟。目前只有离线工具（tools/replay/SelfDraft）在用，没有接进她平时的运行。
 *
 * 材料里的每一条都有一个称呼，请求里怎么写，她回答时就怎么引用：“第 1 处”“做法 12”“样子 3”“教导 5”。
 * 材料的类型里没有群号、人的号码和名字的位置：装不进来，就不会写出去。也因此这里查不了回答里有没有
 * 别人的昵称；接到线上时，由知道在场有谁的那一层再查。
 *
 * 代码只查格式、出处、条数、长度和能不能长期保存，不判断像不像、好不好。写的和教导有没有相反，代码也看不出来，
 * 只在提示里说明。
 */
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace affect
{
struct SelfPortraitRules
{
    static constexpr std::size_t kMaxEntries = 6;
    static constexpr std::size_t kMaxTextCodepoints = 40;
    // 已经有了自己的样子之后，一次至多动几条：人是慢慢变的。第一次写不受它限制
    static constexpr std::size_t kMaxLaterChanges = 2;
};

// 某一处在一种场合下的说话形态，写法同群卡的一项
struct SpeechShape
{
    std::string attribute; // 例如“说话形态（平时闲聊）”
    std::string value;
};

struct SpeechPlace
{
    int number = 0;
    // 她在那里说过多少句、待了多少天；没有值 = 数不出来
    std::optional<std::int64_t> said;
    std::optional<std::int64_t> days;
    std::vector<SpeechShape> shapes;
};

// 她自己学来的一条做法
struct OwnPractice
{
    std::int64_t id = 0;
    std::string text;
    int held = 0;
    int failed = 0;
};

// 部署者教的一条，只供对照
struct TaughtPractice
{
    std::int64_t id = 0;
    std::string text;
};

// “我自己的样子”里的一条
struct SelfEntry
{
    std::int64_t id = 0;
    std::string text;
    std::int64_t ageDays = 0;
    std::vector<std::string> from; // 取自哪几处，写的是称呼
};

struct SelfPortraitMaterial
{
    std::string soul; // 人格原文，可空
    std::vector<SelfEntry> self;
    std::vector<SpeechPlace> places;
    std::vector<OwnPractice> practices;
    std::vector<TaughtPractice> taught;
};

std::string placeLabel(int number);
std::string practiceLabel(std::int64_t id);
std::string selfLabel(std::int64_t id);
std::string taughtLabel(std::int64_t id);

std::string selfPortraitSystemPrompt();
std::string selfPortraitUserPrompt(const SelfPortraitMaterial &material);

struct SelfChange
{
    std::string op;     // add / change / drop
    std::string target; // change、drop 动的是哪一条
    std::string text;
    std::vector<std::string> from;
};

// 读她的回答。空数组是“什么都不改”；读不出来时没有值，error 写原因，两者不能混
std::optional<std::vector<SelfChange>> parseSelfChanges(const std::string &answer, std::string &error);

struct RefusedSelfChange
{
    SelfChange change;
    std::string reason;
};

struct SelfPortraitOutcome
{
    std::vector<SelfChange> accepted;
    std::vector<RefusedSelfChange> refused;
    std::vector<SelfEntry> self; // 改完之后的全部几条
};

// 按她写的先后一条一条查，合格的当场用上：后面的条数限制要算上前面已经收下的
SelfPortraitOutcome applySelfChanges(const SelfPortraitMaterial &material, const std::vector<SelfChange> &changes);
} // namespace affect

#endif // AFFECT_SELF_PORTRAIT_H
