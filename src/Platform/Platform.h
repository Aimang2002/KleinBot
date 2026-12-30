#ifndef PLATFORM_H
#define PLATFORM_H

#include "../Port/Conversation.h"
#include "../Port/InboundEvent.h"
#include "../Port/OutboundMessage.h"
#include "../Port/Participant.h"
#include "../Port/PlatformCapabilities.h"
#include "../Tool/Tool.h"

#include <memory>
#include <string>
#include <vector>

// 平台知道、核心不知道的一件事，如“群名片：小林”。核心以“名称：内容”原样给她看，不解释。
// 只写事实，不写“你应该怎么做”。摆给她看时各占一行，换行会被换成空格
struct PlatformFact
{
    std::string name;
    std::string content;
};

// 平台把收到的消息交到这里
class InboundSink
{
public:
    virtual ~InboundSink() = default;

    // 在调用方的线程里处理，处理完才返回。同一个会话的消息要一条一条交，先后由平台保证
    virtual void receive(const InboundEvent &event) = 0;
};

// 一个平台要接进来，实现这几件事。核心只认这个接口，不认识任何具体平台（ADR-051）
class Platform
{
public:
    virtual ~Platform() = default;

    // 有什么、限制是什么；运行期间不变
    virtual PlatformCapabilities capabilities() const = 0;

    // 开始收消息，有人说话就交给 sink。返回表示这个平台不会再有消息；怎么叫停由各平台的构造参数定
    virtual void run(InboundSink &sink) = 0;

    // 替她往某个会话里说一条。conversation 是入站时平台自己给的那个引用，原样交回
    virtual void send(const ConversationRef &conversation, const OutboundMessage &message) = 0;

    // 这个平台多带来的工具，可以为空。启动时取一次，放进工具表，权限与可用性由工具表和工具循环
    // 统一检查。工具可以引用平台自己，所以平台要比工具表活得久
    virtual std::vector<std::unique_ptr<Tool>> tools() = 0;

    // 关于这个人、这个会话，平台还知道什么，可以为空。每次回复前各取一次
    virtual std::vector<PlatformFact> about(const Participant &participant) = 0;
    virtual std::vector<PlatformFact> about(const ConversationRef &conversation) = 0;
};

#endif // PLATFORM_H
