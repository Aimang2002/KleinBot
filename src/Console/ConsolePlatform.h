#ifndef CONSOLE_PLATFORM_H
#define CONSOLE_PLATFORM_H

#include "../Platform/Platform.h"

#include <atomic>
#include <iosfwd>

// 命令行：读一行就是对方说了一句，她的话写到输出流。只有一个会话、一个人
class ConsolePlatform final : public Platform
{
public:
    // running 变假后不再读下一行；要让正在等输入的那次读取也停下，得由调用方结束输入流
    ConsolePlatform(std::istream &input, std::ostream &output, const std::atomic<bool> &running);

    PlatformCapabilities capabilities() const override;
    void run(InboundSink &sink) override; // 输入结束就返回
    void send(const ConversationRef &conversation, const OutboundMessage &message) override;
    std::vector<std::unique_ptr<Tool>> tools() override { return {}; }
    std::vector<PlatformFact> about(const Participant &) override { return {}; }
    std::vector<PlatformFact> about(const ConversationRef &) override { return {}; }

private:
    std::istream &input;
    std::ostream &output;
    const std::atomic<bool> &running;
};

#endif // CONSOLE_PLATFORM_H
