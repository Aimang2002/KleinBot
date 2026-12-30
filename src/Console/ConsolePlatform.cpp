#include "ConsolePlatform.h"

#include "../Log/Log.h"
#include "../../Library/nlohmann/json.hpp"

#include <ctime>
#include <istream>
#include <ostream>
#include <string>
#include <variant>

namespace
{
// 终端里退格删中文可能只删掉半个字，留下不合法的 UTF-8。它一旦写进历史，之后每次请求都会编码失败，
// 所以在入口就把坏字节换成替换符
std::string validUtf8(const std::string &line)
{
    using nlohmann::json;
    return json::parse(json(line).dump(-1, ' ', false, json::error_handler_t::replace)).get<std::string>();
}
} // namespace

ConsolePlatform::ConsolePlatform(std::istream &input, std::ostream &output, const std::atomic<bool> &running)
    : input(input), output(output), running(running)
{
}

PlatformCapabilities ConsolePlatform::capabilities() const
{
    PlatformCapabilities capabilities;
    capabilities.platformName = "命令行";
    return capabilities;
}

void ConsolePlatform::run(InboundSink &sink)
{
    std::string line;
    while (std::getline(input, line) && running.load())
    {
        InboundEvent event;
        event.conversation.id = "console:dm:local";
        event.conversation.kind = ConversationKind::Direct;
        event.sender.id = "console:user:local";
        event.timestamp = static_cast<std::int64_t>(std::time(nullptr));
        event.content.push_back(TextBlock{validUtf8(line)});
        event.sizeBytes = line.size();
        sink.receive(event);
    }
}

void ConsolePlatform::send(const ConversationRef &, const OutboundMessage &message)
{
    if (const auto *text = std::get_if<TextMessage>(&message))
        output << text->content << std::endl;
    else
        LOG_WARNING("命令行只能显示文字，这一条没有送出");
}
