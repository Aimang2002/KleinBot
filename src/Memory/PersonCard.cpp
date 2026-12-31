#include "PersonCard.h"

#include "../utils/LocalDate.h"
#include "../utils/Utils.hpp"

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <optional>

namespace
{
const char *const kPrefix = "card.";
const char *const kFirstSeen = "card.first_seen";
const char *const kNotePrefix = "card.note";
const char *const kMarkPrefix = "card.others_may_know.";
const char *const kNoteRecallLabel = "关于这个人我记下的：";

// 三种称呼，每种只有一格
struct NameSlot
{
    const char *slot;
    CardEntry PersonCard::*entry;
    const char *cardLabel;   // 卡片上怎么写
    const char *groupLabel;  // 群里那一行怎么写
    const char *recallLabel; // 给召回看的那句怎么写
};
constexpr NameSlot kNameSlots[] = {
    {"wanted_name", &PersonCard::wantedName, "对方希望你叫：", "希望你叫", "对方希望被叫作："},
    {"my_name", &PersonCard::myName, "你叫对方：", "你叫对方", "我叫对方："},
    {"name_for_me", &PersonCard::nameForMe, "对方叫你：", "对方叫你", "对方叫我："},
};

std::size_t codepointCount(const std::string &text)
{
    std::size_t count = 0;
    for (const unsigned char byte : text)
        if ((byte & 0xC0) != 0x80)
            ++count;
    return count;
}

std::string dateOf(std::time_t now)
{
    const std::tm local = localTimeOf(now);
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02d", local.tm_year + 1900, local.tm_mon + 1,
                  local.tm_mday);
    return buffer;
}

std::string notePredicate(std::size_t index) // 0 起
{
    return std::string(kNotePrefix) + std::to_string(index + 1);
}

// 这个谓词存的是卡片上的哪一格；不是她记的那几格返回空指针
CardEntry *entryAt(PersonCard &card, const std::string &predicate)
{
    for (const NameSlot &name : kNameSlots)
        if (predicate == std::string(kPrefix) + name.slot)
            return &(card.*name.entry);
    for (std::size_t index = 0; index < card.notes.size(); ++index)
        if (predicate == notePredicate(index))
            return &card.notes[index];
    return nullptr;
}

std::string markPredicate(const std::string &entryPredicate)
{
    return kMarkPrefix + entryPredicate.substr(std::string(kPrefix).size());
}

// 标注的值 = 答案 + 它说的那一条的原文
std::string markValue(OthersMayKnow answer, const std::string &text)
{
    return (answer == OthersMayKnow::Yes ? "yes|" : "no|") + text;
}

// 标注说的不是现在这段文字时按“不能”算
OthersMayKnow answerFor(const std::string &mark, const std::string &text)
{
    return mark == markValue(OthersMayKnow::Yes, text) ? OthersMayKnow::Yes : OthersMayKnow::No;
}

CardEntryKind kindOfEntry(const std::string &predicate)
{
    return predicate.rfind(kNotePrefix, 0) == 0 ? CardEntryKind::Note : CardEntryKind::Name;
}

PersonCard cardFrom(const std::vector<SubjectSlot> &slots)
{
    PersonCard card;
    for (const SubjectSlot &slot : slots)
    {
        if (slot.predicate == kFirstSeen)
            card.firstSeen = slot.value;
        else if (CardEntry *entry = entryAt(card, slot.predicate))
            *entry = {slot.value, {slot.origin, OthersMayKnow::Unmarked, kindOfEntry(slot.predicate)}};
    }
    // 标注要和内容对照，所以等内容都读进来再看
    const std::string markPrefix = kMarkPrefix;
    for (const SubjectSlot &slot : slots)
    {
        if (slot.predicate.rfind(markPrefix, 0) != 0)
            continue;
        if (CardEntry *entry = entryAt(card, kPrefix + slot.predicate.substr(markPrefix.size())))
            entry->source.othersMayKnow = answerFor(slot.value, entry->text);
    }
    return card;
}

std::string valueError(const std::string &value)
{
    if (value.find('\n') != std::string::npos || value.find('\r') != std::string::npos)
        return "只能是一行";
    if (codepointCount(value) > PersonCardRules::kMaxValueCodepoints)
        return "超过 40 个字";
    return {};
}

// 备注放满了怎么说：只引导她去换看得到的
std::string fullNotesError(const PersonCard &card, const CardView &view)
{
    std::string replaceable;
    std::size_t count = 0;
    for (std::size_t index = 0; index < card.notes.size(); ++index)
    {
        if (!view.shows(card.notes[index]))
            continue;
        replaceable += (count == 0 ? "" : "、") + std::to_string(index + 1);
        ++count;
    }
    if (count == card.notes.size())
        return "已经有 5 条了，填 index 指明换掉哪一条";
    if (count == 0)
        return "备注已经放满了，这里没有换得掉的";
    return "备注已经放满了，这里换得掉的是第 " + replaceable + " 条，填 index 指明换掉哪一条";
}

// 这条备注写在第几格（0 起）；写不了时返回空，原因放进 error
std::optional<std::size_t> notePosition(const PersonCard &card, int index, bool clearing, const CardView &view,
                                        std::string &error)
{
    if (index < 0 || index > static_cast<int>(PersonCardRules::kMaxNotes))
    {
        error = "index 只能是 1 到 5";
        return std::nullopt;
    }
    if (index == 0)
    {
        if (clearing)
        {
            error = "要清掉哪一条，填 index";
            return std::nullopt;
        }
        const auto free = std::find_if(card.notes.begin(), card.notes.end(),
                                       [](const CardEntry &note) { return note.empty(); });
        if (free == card.notes.end())
        {
            error = fullNotesError(card, view);
            return std::nullopt;
        }
        return static_cast<std::size_t>(free - card.notes.begin());
    }
    const std::size_t position = static_cast<std::size_t>(index - 1);
    if (!card.notes[position].empty() && !view.shows(card.notes[position]))
    {
        error = "第 " + std::to_string(index) + " 条已经记着别的，这里看不到它，所以换不掉也清不掉";
        return std::nullopt;
    }
    return position;
}
} // namespace

bool isPersonCardPredicate(const std::string &predicate)
{
    return predicate.rfind(kPrefix, 0) == 0;
}

bool PersonCard::blank() const
{
    return wantedName.empty() && myName.empty() && nameForMe.empty() &&
           std::all_of(notes.begin(), notes.end(), [](const CardEntry &note) { return note.empty(); });
}

std::string renderPrivateCard(const PersonCard &card, std::uint64_t qq, bool deployer,
                              const std::string &nickname)
{
    if (qq == 0)
        return {};
    std::string text = "\n\n[对方的卡片] 正在跟你说话的这个人（QQ 号、昵称、是不是部署者由程序给出，"
                       "其余是你自己记下的）：\nQQ：" +
                       std::to_string(qq);
    if (!nickname.empty())
        text += "\nQQ 昵称：" + nickname;
    if (deployer)
        text += "\n身份：部署者";
    // 建卡日期只存不显示（2026-11-22 部署者定）：它是建卡那天，不是认识那天，聊了几个月的人
    // 看到“初次记下：今天”会被读成“今天才认识”
    for (const NameSlot &name : kNameSlots)
        if (const CardEntry &entry = card.*name.entry; !entry.empty())
            text += "\n" + std::string(name.cardLabel) + entry.text;
    bool noteHeader = false;
    for (std::size_t index = 0; index < card.notes.size(); ++index)
    {
        if (card.notes[index].empty())
            continue;
        if (!noteHeader)
        {
            text += "\n你记下的：";
            noteHeader = true;
        }
        text += "\n" + std::to_string(index + 1) + ". " + card.notes[index].text;
    }
    return text;
}

std::string renderGroupLine(const PersonCard &card, std::uint64_t qq, bool deployer,
                            const std::string &nickname, const CardNoteReach &noteReach, std::size_t maxNotes)
{
    if (qq == 0 || (!deployer && card.blank()))
        return {};
    std::vector<std::string> parts;
    if (deployer)
        parts.push_back("部署者");
    std::vector<std::string> withheld;
    const auto shows = [&noteReach, &withheld](const CardEntry &entry)
    {
        if (entry.empty())
            return false;
        if (noteReach.showsToOthers(entry.source))
            return true;
        withheld.push_back(entry.source.origin);
        return false;
    };
    for (const NameSlot &name : kNameSlots)
        if (const CardEntry &entry = card.*name.entry; shows(entry))
            parts.push_back(std::string(name.groupLabel) + "「" + entry.text + "」");
    std::string notes;
    std::size_t shown = 0;
    for (const CardEntry &note : card.notes)
    {
        if (!shows(note) || shown >= maxNotes)
            continue;
        notes += (notes.empty() ? "" : "；") + note.text;
        ++shown;
    }
    if (!notes.empty())
        parts.push_back("你记下：" + notes);
    const std::string withheldFact = noteReach.factAbout(withheld);
    if (parts.empty() && withheldFact.empty())
        return {};
    std::string line = (nickname.empty() ? std::string("（没看到昵称）") : nickname) + "（QQ " +
                       std::to_string(qq) + "）：";
    for (std::size_t index = 0; index < parts.size(); ++index)
        line += (index == 0 ? "" : "；") + parts[index];
    return line + withheldFact;
}

std::string renderCardEntries(const PersonCard &card, const CardView &view)
{
    std::string lines;
    std::vector<std::string> withheld;
    const auto addLine = [&](const std::string &number, const char *label, const CardEntry &entry)
    {
        if (entry.empty())
            return;
        if (!view.shows(entry))
        {
            withheld.push_back(entry.source.origin);
            return;
        }
        const std::string place = view.reach.nameFor(entry.source.origin);
        lines += "\n" + number + (place.empty() ? "" : "[" + place + "] ") + label + entry.text;
    };
    for (const NameSlot &name : kNameSlots)
        addLine("", name.cardLabel, card.*name.entry);
    for (std::size_t index = 0; index < card.notes.size(); ++index)
        addLine(std::to_string(index + 1) + ". ", "", card.notes[index]);
    const std::string withheldFact = view.reach.factAbout(withheld);
    return withheldFact.empty() ? lines : lines + "\n" + withheldFact;
}

PersonCards::PersonCards(PersonCardBackend backend, const Live<BotIdentity> &bot)
    : backend(std::move(backend)), botIdentity(bot)
{
}

bool PersonCards::enabled() const
{
    return backend.enabled && backend.enabled() && backend.slots && backend.set;
}

bool PersonCards::isDeployer(std::uint64_t userId) const
{
    const std::uint64_t managerId = botIdentity.get()->managerId;
    return managerId != 0 && userId == managerId;
}

PersonCard PersonCards::load(std::uint64_t userId)
{
    return read(userId).value_or(PersonCard{});
}

std::optional<PersonCard> PersonCards::read(std::uint64_t userId)
{
    if (userId == 0 || !enabled())
        return PersonCard{};
    const std::uint64_t generation = backend.generation ? backend.generation() : 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(userId);
        if (it != cache.end() && it->second.generation == generation)
            return it->second.card;
    }
    const std::optional<std::vector<SubjectSlot>> slots = backend.slots(userId);
    if (!slots)
        return std::nullopt; // 不进缓存：下次再读
    const PersonCard card = cardFrom(*slots);
    std::lock_guard<std::mutex> lock(mutex);
    cache[userId] = {generation, card};
    return card;
}

PersonCard PersonCards::ensure(std::uint64_t userId, std::time_t now)
{
    const std::optional<PersonCard> card = read(userId);
    if (!card)
        return {};
    if (userId == 0 || !enabled() || !card->firstSeen.empty())
        return *card;
    const std::string date = dateOf(now);
    // 来源号 0：建卡日期是程序给出的事实，不属于哪一轮对话，#删除上条对话 不撤它
    if (backend.set(userId, kFirstSeen, date, "初次记下这个人的日期：" + date, 0, {}, true))
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.erase(userId);
    }
    return load(userId);
}

bool PersonCards::slotExists(std::uint64_t userId, const std::string &predicate) const
{
    const std::optional<std::vector<SubjectSlot>> slots = backend.slots(userId);
    if (!slots)
        return true; // 不知道有没有就当有：再清一遍没有坏处，漏清会留下一条对不上内容的标注
    return std::any_of(slots->begin(), slots->end(),
                       [&predicate](const SubjectSlot &slot) { return slot.predicate == predicate; });
}

bool PersonCards::writeEntry(std::uint64_t userId, const std::string &predicate, const std::string &value,
                             const std::string &recallText, const CardWriteRound &round)
{
    // 先写标注：停在中间时标注对不上内容，按“不能”算。它的召回文字留空，召回里不出现
    if (round.othersMayKnow != OthersMayKnow::Unmarked &&
        !backend.set(userId, markPredicate(predicate), markValue(round.othersMayKnow, value), {}, round.sourceId,
                     round.origin, round.hasSourceRows))
        return false;
    return backend.set(userId, predicate, value, recallText, round.sourceId, round.origin, round.hasSourceRows);
}

bool PersonCards::clearEntry(std::uint64_t userId, const std::string &predicate, const CardWriteRound &round)
{
    // 先清内容：反过来停在中间，标过“不能”的会变成没标
    if (!backend.set(userId, predicate, {}, {}, round.sourceId, round.origin, round.hasSourceRows))
        return false;
    const std::string mark = markPredicate(predicate);
    return !slotExists(userId, mark) ||
           backend.set(userId, mark, {}, {}, round.sourceId, round.origin, round.hasSourceRows);
}

PersonCards::WriteResult PersonCards::write(std::uint64_t userId, const std::string &slot,
                                            const std::string &rawValue, int index, const CardWriteRound &round,
                                            const CardView &view)
{
    WriteResult result;
    if (!enabled())
    {
        result.error = "功能未开启";
        return result;
    }
    if (userId == 0)
    {
        result.error = "要写明是谁（user 填 QQ 号）";
        return result;
    }
    const std::string value = utils::trim(rawValue);
    result.error = valueError(value);
    if (!result.error.empty())
        return result;
    std::string predicate;
    std::string recallLabel;
    std::string replacedNote;
    if (slot == "note")
    {
        const std::optional<PersonCard> current = read(userId);
        if (!current)
        {
            result.error = "卡片没读出来，请稍后再试"; // 不知道哪几格写了，放下去会盖掉别的
            return result;
        }
        const std::optional<std::size_t> position = notePosition(*current, index, value.empty(), view, result.error);
        if (!position)
            return result;
        predicate = notePredicate(*position);
        recallLabel = kNoteRecallLabel;
        if (view.wholeCard && current->notes[*position].text != value)
            replacedNote = current->notes[*position].text;
    }
    else
    {
        const auto name = std::find_if(std::begin(kNameSlots), std::end(kNameSlots),
                                       [&slot](const NameSlot &candidate) { return slot == candidate.slot; });
        if (name == std::end(kNameSlots))
        {
            // QQ 号、昵称、是不是部署者、初次记下的日期都由程序给出，不在可写的槽位里
            result.error = "slot 只能是 wanted_name / my_name / name_for_me / note";
            return result;
        }
        predicate = std::string(kPrefix) + name->slot;
        recallLabel = name->recallLabel;
    }
    const bool written = value.empty() ? clearEntry(userId, predicate, round)
                                       : writeEntry(userId, predicate, value, recallLabel + value, round);
    {
        std::lock_guard<std::mutex> lock(mutex);
        cache.erase(userId);
    }
    if (!written)
    {
        result.error = "没写上";
        return result;
    }
    result.ok = true;
    result.card = load(userId);
    result.replacedNote = std::move(replacedNote);
    return result;
}

std::string PersonCards::privateSection(std::uint64_t userId, const std::string &nickname,
                                        std::time_t now)
{
    if (userId == 0 || !enabled())
        return {};
    return renderPrivateCard(ensure(userId, now), userId, isDeployer(userId), nickname);
}

std::string PersonCards::groupLines(const std::vector<PersonPresent> &people,
                                    std::vector<std::uint64_t> *shown, const CardNoteReach &noteReach)
{
    if (!enabled())
        return {};
    std::string lines;
    std::size_t count = 0;
    // 部署者排最前，其余按给定顺序；同一个人只写一次
    std::vector<PersonPresent> ordered;
    for (const PersonPresent &person : people)
        if (isDeployer(person.userId))
            ordered.push_back(person);
    for (const PersonPresent &person : people)
        if (!isDeployer(person.userId))
            ordered.push_back(person);
    std::vector<std::uint64_t> seen;
    for (const PersonPresent &person : ordered)
    {
        if (count >= PersonCardRules::kMaxPeopleInGroup)
            break;
        if (person.userId == 0 || std::find(seen.begin(), seen.end(), person.userId) != seen.end())
            continue;
        seen.push_back(person.userId);
        const std::string line = renderGroupLine(load(person.userId), person.userId, isDeployer(person.userId),
                                                 person.nickname, noteReach);
        if (line.empty())
            continue;
        lines += (lines.empty() ? "" : "\n") + line;
        ++count;
        if (shown != nullptr)
            shown->push_back(person.userId);
    }
    return lines;
}

std::string PersonCards::groupSection(const std::string &lines)
{
    if (lines.empty())
        return {};
    return "[在场的人]（QQ 号与是不是部署者由程序给出，其余是你自己记下的）\n" + lines;
}
