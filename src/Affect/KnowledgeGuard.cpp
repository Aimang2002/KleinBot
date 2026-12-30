#include "KnowledgeGuard.h"

#include "DecisionStore.h"

#include <algorithm>
#include <set>

namespace affect
{
namespace
{
const char *const kOps[] = {"add", "modify", "retire", "withdraw", "confirm", "contradict"};
const char *const kKinds[] = {"habit", "style", "group", "person"};

bool oneOf(const std::string &value, const char *const *begin, const char *const *end)
{
    return std::any_of(begin, end, [&value](const char *item) { return value == item; });
}

std::vector<std::string> codepointsOf(const std::string &text)
{
    std::vector<std::string> units;
    std::size_t pos = 0;
    while (pos < text.size())
    {
        const unsigned char lead = static_cast<unsigned char>(text[pos]);
        std::size_t length = 1;
        if ((lead & 0xF8) == 0xF0)
            length = 4;
        else if ((lead & 0xF0) == 0xE0)
            length = 3;
        else if ((lead & 0xE0) == 0xC0)
            length = 2;
        if (pos + length > text.size())
            length = 1;
        units.push_back(text.substr(pos, length));
        pos += length;
    }
    return units;
}

bool singleLine(const std::string &text)
{
    return text.find('\n') == std::string::npos && text.find('\r') == std::string::npos;
}

bool blank(const std::string &text)
{
    return text.find_first_not_of(" \t\r\n") == std::string::npos;
}

bool validKey(const std::string &key)
{
    if (key.empty() || key.size() > KnowledgeRules::kMaxKeyBytes)
        return false;
    return std::none_of(key.begin(), key.end(), [](char c)
                        { return c == ' ' || c == '\t' || c == '\n' || c == '\r' ||
                                 static_cast<unsigned char>(c) < 0x20; });
}

std::string trimmed(const std::string &text)
{
    const std::size_t first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
        return {};
    const std::size_t last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}



const char *const kExampleMarker = "例：";
const char *const kTemplateHead = "当";
const char *const kTemplateTurn = "时，我";

// 去掉中文引号符号本身、保留引号里的文字：说话方式的照抄按内容查，引号不改变是不是照抄
std::string withoutQuoteMarks(const std::string &text)
{
    std::string plain;
    for (const std::string &unit : codepointsOf(text))
        if (unit != "“" && unit != "”")
            plain += unit;
    return plain;
}
constexpr const char *kMarkerNotHeard = "只有一个人说或只出现一两次，不算群里的说话方式";
} // namespace

bool KnowledgeGuard::templateShaped(const std::string &text, std::string &reason)
{
    const std::size_t marker = text.find(kExampleMarker);
    const std::string body = trimmed(marker == std::string::npos ? text : text.substr(0, marker));
    if (body.rfind(kTemplateHead, 0) != 0 || body.find(kTemplateTurn) == std::string::npos)
    {
        reason = "行为要写成“当…时，我…”";
        return false;
    }
    if (codepointsOf(body).size() > KnowledgeRules::kMaxTextCodepoints)
    {
        reason = "正文超过 80 个字";
        return false;
    }
    if (marker != std::string::npos)
    {
        const std::string example = trimmed(text.substr(marker + std::string(kExampleMarker).size()));
        if (example.empty())
        {
            reason = "“例：”后面要有例子";
            return false;
        }
        if (codepointsOf(example).size() > KnowledgeRules::kMaxExampleCodepoints)
        {
            reason = "例子超过 40 个字";
            return false;
        }
    }
    return true;
}

bool KnowledgeGuard::mentionsNickname(const std::string &text, const std::vector<std::string> &nicknames)
{
    for (const std::string &raw : nicknames)
    {
        const std::string nickname = trimmed(raw);
        if (codepointsOf(nickname).size() < 2)
            continue;
        if (text.find(nickname) != std::string::npos)
            return true;
    }
    return false;
}

bool KnowledgeGuard::hasIdentifierDigits(const std::string &text)
{
    std::size_t run = 0;
    for (const char c : text)
    {
        run = (c >= '0' && c <= '9') ? run + 1 : 0;
        if (run > KnowledgeRules::kMaxDigitRun)
            return true;
    }
    return false;
}

bool KnowledgeGuard::scopeLegal(const std::string &kind, std::uint64_t scopeGroup,
                                std::uint64_t scopeUser, const KnowledgeRunContext &context,
                                std::string &reason)
{
    const bool groupIsHereOrGlobal =
        scopeGroup == 0 || (context.groupId != 0 && scopeGroup == context.groupId);
    if (kind == "habit")
    {
        if (scopeUser != 0 || !groupIsHereOrGlobal)
        {
            reason = "习惯只能是全局的或本群的";
            return false;
        }
        return true;
    }
    if (kind == "style")
    {
        if (scopeGroup != 0 || scopeUser != 0)
        {
            reason = "说话方式只能是全局的";
            return false;
        }
        return true;
    }
    if (kind == "group")
    {
        if (scopeUser != 0 || context.groupId == 0 || scopeGroup != context.groupId)
        {
            reason = "群认识只能写本群";
            return false;
        }
        return true;
    }
    if (kind == "person")
    {
        if (scopeUser == 0 || !groupIsHereOrGlobal)
        {
            reason = "对人的认识要写明是谁，且只能是全局的或本群的";
            return false;
        }
        if (context.origin == "reflection" && context.presentUsers.count(scopeUser) == 0)
        {
            reason = "这个人不在本次材料里";
            return false;
        }
        return true;
    }
    reason = "kind 只能是 habit / style / group / person";
    return false;
}

bool KnowledgeGuard::quotesMaterial(const std::string &text, const std::vector<std::string> &material)
{
    const std::vector<std::string> units = codepointsOf(text);
    if (units.size() < kQuoteRunCodepoints)
        return false;
    for (const std::string &line : material)
    {
        if (line.size() < kQuoteRunCodepoints)
            continue;
        for (std::size_t start = 0; start + kQuoteRunCodepoints <= units.size(); ++start)
        {
            std::string run;
            for (std::size_t offset = 0; offset < kQuoteRunCodepoints; ++offset)
                run += units[start + offset];
            if (line.find(run) != std::string::npos)
                return true;
        }
    }
    return false;
}

std::vector<std::string> KnowledgeGuard::styleMarkers(const std::string &text, MarkerSpan span)
{
    static const std::string kOpen = "“";
    static const std::string kClose = "”";
    const std::size_t example = span == MarkerSpan::BeforeExample ? text.find(kExampleMarker) : std::string::npos;
    const std::string body = example == std::string::npos ? text : text.substr(0, example);
    std::vector<std::string> markers;
    std::size_t pos = 0;
    while (true)
    {
        std::size_t open = body.find(kOpen, pos);
        if (open == std::string::npos)
            break;
        const std::size_t close = body.find(kClose, open + kOpen.size());
        if (close == std::string::npos)
            break; // 只有半个引号：不算
        // 两个左引号之间没有右引号时，从后一个左引号算起
        for (std::size_t inner = body.find(kOpen, open + kOpen.size()); inner != std::string::npos && inner < close;
             inner = body.find(kOpen, inner + kOpen.size()))
            open = inner;
        const std::string marker = body.substr(open + kOpen.size(), close - open - kOpen.size());
        const std::size_t length = codepointsOf(marker).size();
        if (!blank(marker) && length <= kMaxMarkerCodepoints &&
            std::find(markers.begin(), markers.end(), marker) == markers.end())
            markers.push_back(marker);
        pos = close + kClose.size();
    }
    return markers;
}

KnowledgeGuard::MarkerSpread KnowledgeGuard::markerSpread(const std::string &marker,
                                                          const std::vector<KnowledgeUtterance> &utterances)
{
    std::set<std::uint64_t> speakers;
    std::set<std::string> messages;
    for (const KnowledgeUtterance &utterance : utterances)
    {
        if (utterance.speaker == 0 || marker.empty() || utterance.text.find(marker) == std::string::npos)
            continue;
        speakers.insert(utterance.speaker);
        messages.insert(utterance.messageKey);
    }
    return {speakers.size(), messages.size()};
}

std::string KnowledgeGuard::reasonForLog(const std::string &reason)
{
    return reason.find(kMarkerNotHeard) == std::string::npos ? reason : std::string("有个标记") + kMarkerNotHeard;
}

bool KnowledgeGuard::markersHeard(const std::vector<std::string> &markers,
                                  const std::optional<std::vector<KnowledgeUtterance>> &utterances,
                                  std::string &reason)
{
    if (markers.empty())
        return true;
    if (!utterances)
    {
        reason = "不知道材料里的话是谁说的，说话方式核对不了";
        return false;
    }
    for (const std::string &marker : markers)
    {
        const MarkerSpread spread = markerSpread(marker, *utterances);
        if (spread.speakers < kStyleMinSpeakers || spread.messages < kStyleMinMessages)
        {
            reason = "“" + marker + "”" + kMarkerNotHeard;
            return false;
        }
    }
    return true;
}

bool KnowledgeGuard::check(const KnowledgeChange &change, const KnowledgeRunContext &context,
                           std::string &reason)
{
    const bool tidying = context.origin == "consolidation";
    if (context.origin != "reflection" && context.origin != "teaching" && !tidying)
    {
        reason = "来源只能是回想、教导或整理";
        return false;
    }
    // 整理（ADR-041）只做合并与放下；合并也只在整理里做
    const bool isMerge = change.op == "merge";
    if (isMerge != tidying && !(tidying && change.op == "retire"))
    {
        reason = isMerge ? "合并只在整理里做" : "整理只做合并与放下";
        return false;
    }
    if (isMerge)
    {
        std::vector<std::int64_t> sorted = change.mergeFrom;
        std::sort(sorted.begin(), sorted.end());
        if (sorted.empty() || sorted.size() > KnowledgeRules::kMaxMergeSources || sorted.front() <= 0 ||
            std::adjacent_find(sorted.begin(), sorted.end()) != sorted.end() || change.targetId != 0)
        {
            reason = "合并要写明合并哪几条，至多 " + std::to_string(KnowledgeRules::kMaxMergeSources) + " 条，不能重复";
            return false;
        }
    }
    else if (!oneOf(change.op, std::begin(kOps), std::end(kOps)))
    {
        reason = "op 只能是 add / modify / retire / withdraw / confirm / contradict";
        return false;
    }
    // 谁能做什么（ADR-040）：撤回是部署者的事；放下与检验是她自己在回想里的事
    const bool isCheck = change.op == "confirm" || change.op == "contradict";
    if (context.origin == "reflection" && change.op == "withdraw")
    {
        reason = "撤回是部署者的事；她自己放下用 retire";
        return false;
    }
    if (context.origin == "teaching" && (isCheck || change.op == "retire"))
    {
        reason = "检验与放下只在回想里做";
        return false;
    }
    // 一条检验对应一次经历：依据只能是那一次的 decision
    if (isCheck && (change.evidence.size() != 1 || change.evidence.front().rfind("decision:", 0) != 0))
    {
        reason = "检验要指明是哪一次经历";
        return false;
    }
    if (change.targetId == 0)
    {
        if (!oneOf(change.kind, std::begin(kKinds), std::end(kKinds)))
        {
            reason = "kind 只能是 habit / style / group / person";
            return false;
        }
        if (!validKey(change.key))
        {
            reason = "key 不能为空、不能含空白、不超过 64 字节";
            return false;
        }
        // 新条目一律是全局的习惯或说话方式（ADR-035 / ADR-044）：行为不挂群、不挂人；关于群和人的事实
        // 归群卡与人物卡。合并出来的只是习惯（整理不收说话方式，ADR-041）。按 kind/scope/key 找已有旧条目的
        // 其余操作照旧核对作用域
        const bool newKindAllowed = change.kind == "habit" || (change.kind == "style" && !isMerge);
        if ((change.op == "add" || isMerge) &&
            (!newKindAllowed || change.scopeGroup != 0 || change.scopeUser != 0))
        {
            reason = "新的认识一律是全局的习惯或说话方式，不挂群和人";
            return false;
        }
        if (!scopeLegal(change.kind, change.scopeGroup, change.scopeUser, context, reason))
            return false;
    }
    else if (change.targetId < 0)
    {
        reason = "编号不对";
        return false;
    }

    const bool writesText = change.op == "add" || change.op == "modify" || isMerge;
    if (writesText)
    {
        if (blank(change.text))
        {
            reason = "正文不能为空";
            return false;
        }
        if (!singleLine(change.text))
        {
            reason = "正文只能是一行";
            return false;
        }
        if (!templateShaped(change.text, reason))
            return false;
    }
    if ((change.op == "add" || isMerge) && blank(change.searchText))
    {
        reason = "新的认识要写检索词";
        return false;
    }
    if (!singleLine(change.searchText) ||
        codepointsOf(change.searchText).size() > KnowledgeRules::kMaxSearchTextCodepoints)
    {
        reason = "检索词只能是一行、不超过 120 个字";
        return false;
    }
    if (writesText && (hasIdentifierDigits(change.text) || hasIdentifierDigits(change.searchText)))
    {
        reason = "不能写群号或 QQ 号";
        return false;
    }
    if (writesText && (KnowledgeGuard::mentionsNickname(change.text, context.presentNicknames) ||
                       KnowledgeGuard::mentionsNickname(change.searchText, context.presentNicknames)))
    {
        reason = "不能写在场的人的昵称";
        return false;
    }
    // 说话方式（ADR-044）：kind 是这一条自己的（改已有条目时由账本换成那一条的 kind）。正文要有标记；
    // 回想写的，每个标记都要有多人、多条消息的证据——一个人的说法、偶然的一两句不算群里的说话方式
    if (change.kind == "style" && writesText)
    {
        const std::vector<std::string> markers = styleMarkers(change.text, MarkerSpan::BeforeExample);
        if (markers.empty())
        {
            reason = "说话方式要把那个词或符号原样写出来，用引号“”括起（不超过 " +
                     std::to_string(kMaxMarkerCodepoints) + " 个字）";
            return false;
        }
        if (context.origin == "reflection" && !markersHeard(markers, context.utterances, reason))
            return false;
    }
    // 照抄：与 habit 同一条规则查原文。说话方式另把正文、检索词与材料都去掉引号符号再查一次：几个相邻的
    // 标记拼起来、或材料里本来带着引号，都不能让一整句绕过去。单个标记至多 kMaxMarkerCodepoints 个码点，
    // 自己不会凑满照抄的长度，所以原样写出标记不用另开口子
    bool copied = !context.material.empty() && (quotesMaterial(change.text, context.material) ||
                                                quotesMaterial(change.searchText, context.material));
    if (!copied && change.kind == "style" && writesText && !context.material.empty())
    {
        std::vector<std::string> plainMaterial;
        for (const std::string &line : context.material)
            plainMaterial.push_back(withoutQuoteMarks(line));
        copied = quotesMaterial(withoutQuoteMarks(change.text), plainMaterial) ||
                 quotesMaterial(withoutQuoteMarks(change.searchText), plainMaterial);
    }
    if (copied)
    {
        reason = "照抄了群聊原文";
        return false;
    }

    if (context.origin == "reflection" && change.evidence.empty())
    {
        reason = "回想的改动必须带依据";
        return false;
    }
    for (const std::string &id : change.evidence)
    {
        const bool shaped = id.rfind("decision:", 0) == 0 || id.rfind("feedback:", 0) == 0;
        if (!shaped)
        {
            reason = "依据只能是 decision:<id> 或 feedback:<id>";
            return false;
        }
        if (!context.evidenceExists || !context.evidenceExists(id))
        {
            reason = "依据不存在";
            return false;
        }
    }
    return true;
}

std::function<bool(const std::string &)> evidenceCheckerFor(const DecisionStore &store)
{
    return [&store](const std::string &id)
    {
        static const std::string kDecision = "decision:";
        static const std::string kFeedback = "feedback:";
        if (id.rfind(kDecision, 0) == 0)
            return store.findDecision(id.substr(kDecision.size())).has_value();
        if (id.rfind(kFeedback, 0) == 0)
            return store.feedbackExists(id.substr(kFeedback.size()));
        return false;
    };
}
} // namespace affect
