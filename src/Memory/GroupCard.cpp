#include "GroupCard.h"

#include "../utils/StoredText.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <set>

namespace
{
const char *const kPredicatePrefix = "card.";

std::size_t codepointCount(const std::string &text)
{
    std::size_t count = 0;
    for (const unsigned char byte : text)
        if ((byte & 0xC0) != 0x80)
            ++count;
    return count;
}

bool singleLine(const std::string &text)
{
    return text.find('\n') == std::string::npos && text.find('\r') == std::string::npos;
}

std::string subjectOf(std::uint64_t groupId)
{
    return "group:" + std::to_string(groupId);
}

SubjectSlotWrite slotWrite(std::uint64_t groupId, const std::string &attribute, const std::string &value)
{
    SubjectSlotWrite write;
    write.subjectKey = subjectOf(groupId);
    write.subjectType = "group";
    write.subjectName = write.subjectKey; // 只进实体表，不渲染给她看
    write.predicate = kPredicatePrefix + attribute;
    // 属主 0 下所有群共用一个命名空间：memory_key 带上群号才唯一
    write.memoryKey = write.subjectKey + "|" + write.predicate;
    write.value = value;
    write.canonicalText = value.empty() ? std::string() : attribute + "：" + value;
    write.sourceId = 0; // 群卡不随任何一个人的对话回滚
    return write;
}
} // namespace

GroupCards::GroupCards(GroupCardBackend backend) : backend(std::move(backend)) {}

bool GroupCards::enabled() const
{
    return backend.enabled && backend.enabled() && backend.slots && backend.set;
}

std::vector<GroupCardItem> GroupCards::load(std::uint64_t groupId)
{
    return read(groupId).value_or(std::vector<GroupCardItem>{});
}

std::optional<std::vector<GroupCardItem>> GroupCards::read(std::uint64_t groupId)
{
    if (groupId == 0 || !enabled())
        return std::vector<GroupCardItem>{};
    const std::uint64_t generation = backend.generation ? backend.generation() : 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(groupId);
        if (it != cache.end() && it->second.generation == generation)
            return it->second.card;
    }
    std::vector<GroupCardItem> card;
    const std::string prefix = kPredicatePrefix;
    const std::optional<std::vector<SubjectSlot>> slots = backend.slots(subjectOf(groupId), prefix);
    if (!slots)
        return std::nullopt; // 不进缓存：下次再读
    for (const SubjectSlot &slot : *slots)
    {
        if (slot.predicate.size() <= prefix.size() || slot.value.empty())
            continue;
        card.push_back({slot.predicate.substr(prefix.size()), slot.value});
    }
    std::lock_guard<std::mutex> lock(mutex);
    cache[groupId] = {generation, card};
    return card;
}

GroupCards::WriteResult GroupCards::write(std::uint64_t groupId, const std::string &rawAttribute,
                                          const std::string &rawValue)
{
    WriteResult result;
    if (!enabled())
    {
        result.error = "功能未开启";
        return result;
    }
    if (groupId == 0)
    {
        result.error = "这里不是群聊，没有群卡";
        return result;
    }
    const std::string attribute = utils::trim(rawAttribute);
    const std::string value = utils::trim(rawValue);
    if (attribute.empty())
    {
        result.error = "要写是哪一项（attribute）";
        return result;
    }
    if (!singleLine(attribute) || !singleLine(value))
    {
        result.error = "只能是一行";
        return result;
    }
    if (codepointCount(attribute) > GroupCardRules::kMaxAttributeCodepoints)
    {
        result.error = "这一项的名字超过 " + std::to_string(GroupCardRules::kMaxAttributeCodepoints) + " 个字";
        return result;
    }
    if (codepointCount(value) > GroupCardRules::kMaxValueCodepoints)
    {
        result.error = "超过 40 个字";
        return result;
    }
    if (utils::hasLongNumber(attribute) || utils::hasLongNumber(value))
    {
        result.error = "不能写群号或 QQ 号";
        return result;
    }
    const std::optional<std::vector<GroupCardItem>> known = read(groupId);
    if (!known)
    {
        // 不知道有哪几项：既不能保证不超项数，也不能说要清的那项本来就没有
        result.storageFailed = true;
        result.error = "群卡没读出来";
        return result;
    }
    const std::vector<GroupCardItem> &current = *known;
    const bool exists = std::any_of(current.begin(), current.end(),
                                    [&attribute](const GroupCardItem &item) { return item.attribute == attribute; });
    // 项数上限：说话形态与其余的事实各算各的（ADR-044），互不挤占
    const bool shape = isSpeechShapeAttribute(attribute);
    const std::size_t sameSort = static_cast<std::size_t>(
        std::count_if(current.begin(), current.end(),
                      [shape](const GroupCardItem &item) { return isSpeechShapeAttribute(item.attribute) == shape; }));
    if (!value.empty() && !exists && shape && sameSort >= kMaxSpeechShapeItems)
    {
        result.error = "说话形态已经记了 " + std::to_string(kMaxSpeechShapeItems) +
                       " 种场合，不再新增场合，改写已有的那几项";
        return result;
    }
    if (!value.empty() && !exists && !shape && sameSort >= GroupCardRules::kMaxItems)
    {
        result.error = "群卡已经有 " + std::to_string(GroupCardRules::kMaxItems) + " 项了，先清掉一项再加";
        return result;
    }
    if (value.empty() && !exists)
    {
        // 清掉本来就没有的一项：什么都不写
        result.ok = true;
        result.card = current;
        return result;
    }
    if (!backend.set(slotWrite(groupId, attribute, value)))
    {
        result.storageFailed = true;
        result.error = "群卡没写上";
        return result;
    }
    {
        // 代数通常已由后端推进；这里再丢掉这一群的缓存，保证写完立即可见
        std::lock_guard<std::mutex> lock(mutex);
        cache.erase(groupId);
    }
    result.ok = true;
    result.card = load(groupId);
    return result;
}

std::optional<std::size_t> GroupCards::clear(std::uint64_t groupId)
{
    if (groupId == 0 || !backend.clear || !(backend.enabled && backend.enabled()))
        return 0;
    const std::optional<std::size_t> removed = backend.clear(subjectOf(groupId));
    std::lock_guard<std::mutex> lock(mutex);
    cache.erase(groupId);
    return removed;
}

std::string GroupCards::render(const std::vector<GroupCardItem> &card)
{
    std::string text;
    for (const GroupCardItem &item : card)
        text += (text.empty() ? "" : "\n") + item.attribute + "：" + item.value;
    return text;
}

std::string GroupCards::section(std::uint64_t groupId)
{
    const std::string lines = render(load(groupId));
    if (lines.empty())
        return {};
    return "[本群]（关于这个群的事实，你自己记下的；同一项以最新的为准）\n" + lines;
}

std::vector<std::string> GroupCards::namesElsewhere(std::uint64_t groupId)
{
    std::vector<std::string> names;
    if (groupId == 0 || !enabled() || !backend.namesInUse)
        return names;
    std::set<std::string> own;
    for (const GroupCardItem &item : load(groupId))
        own.insert(item.attribute);
    const std::string prefix = kPredicatePrefix;
    for (const std::string &predicate : backend.namesInUse(prefix))
    {
        if (predicate.size() <= prefix.size() || predicate.compare(0, prefix.size(), prefix) != 0)
            continue;
        const std::string name = predicate.substr(prefix.size());
        // 说话形态属于各自的群，场合名不跨群统一（ADR-044）：不列，也不占事实项名的名额
        if (own.count(name) != 0 || isSpeechShapeAttribute(name))
            continue;
        names.push_back(name);
        if (names.size() >= GroupCardRules::kMaxItems)
            break;
    }
    return names;
}
