#include "ConsolePlatform.h"

#include "../Log/Log.h"
#include "../utils/Encoding.h"

#include <ctime>
#include <istream>
#include <ostream>
#include <string>
#include <variant>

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
        // 终端里退格删中文可能只删掉半个字：它一旦写进历史，之后每次请求都带着
        event.content.push_back(TextBlock{utils::toValidUtf8(line)});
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
