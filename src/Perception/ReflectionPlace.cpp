#include "ReflectionPlace.h"

#include <tuple>

namespace affect
{
bool operator==(const ReflectionPlace &left, const ReflectionPlace &right)
{
    return left.kind == right.kind && left.id == right.id;
}

bool operator<(const ReflectionPlace &left, const ReflectionPlace &right)
{
    return std::tie(left.kind, left.id) < std::tie(right.kind, right.id);
}

std::string progressKey(const ReflectionPlace &place)
{
    const std::string prefix =
        place.kind == ConversationKind::Multi ? "affect.reflection." : "affect.reflection.private.";
    return prefix + std::to_string(place.id);
}

std::string placeNoun(ConversationKind kind)
{
    return kind == ConversationKind::Multi ? "群" : "私聊";
}

std::string placeLabel(const ReflectionPlace &place)
{
    return placeNoun(place.kind) + " " + std::to_string(place.id);
}
} // namespace affect
