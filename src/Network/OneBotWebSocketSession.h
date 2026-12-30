#ifndef ONEBOT_WEBSOCKET_SESSION_H
#define ONEBOT_WEBSOCKET_SESSION_H

#include "WebSocketHead.h"
#include "WebSocketApiChannel.h"
#include "DeliveryReceiptRegistry.h"
#include "../MessageQueue/InboundMessageQueue.h"
#include "../MessageQueue/OutboundMessageQueue.h"
#include "../Protocol/OneBot/OneBotEventDecoder.h"
#include "../Protocol/OneBot/OneBotMessageEncoder.h"

#include "TransportConfig.h"

#include <atomic>

// 连接的握手时限与心跳判活，交给 Beast 自带的计时器：对端安静到 idleTimeout 的一半时
// 发一次 ping，到 idleTimeout 还没有任何数据（pong 或别的都算）就关掉连接，
// 挂起的读写以 beast::error::timeout 失败。它只管异步操作，所以握手和读写都必须是异步的
websocket::stream_base::timeout webSocketTimeouts(const TransportTiming &timing);

// 单条 Universal WebSocket 会话循环（服务器模式/客户端模式共用）。
// receipts：带 correlation_id 的业务投递在此分配 echo，响应帧先经它兑现回执，
// 未命中再交给 apiChannel；断连时两者都 failAll。
// 返回或抛出之后不能再推进 ioContext：没执行的回调还引用着会话的局部变量，只能随它销毁
void runOneBotWebSocketSession(
    websocket::stream<tcp::socket> &webSocket,
    net::io_context &ioContext,
    InboundMessageQueue &inboundQueue,
    OutboundMessageQueue &outboundQueue,
    WebSocketApiChannel &apiChannel,
    DeliveryReceiptRegistry &receipts,
    const OneBotEventDecoder &eventDecoder,
    const OneBotMessageEncoder &messageEncoder,
    const std::atomic<bool> &running);

#endif // ONEBOT_WEBSOCKET_SESSION_H
