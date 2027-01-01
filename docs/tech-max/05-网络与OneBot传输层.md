# 卷 05 · 网络与 OneBot 传输层

> 源码基准：`src/Network/` + `src/Protocol/OneBot/`。本层位于系统边缘：将 QQ 侧的 OneBot JSON 转换为内部 `InboundMessage`，将内部 `OutboundDelivery` 转换回 OneBot action。

## 1. 全景：三种传输模式

`communication.active_transport` 三选一，一次运行只启动一个传输线程：

```mermaid
flowchart TB
    subgraph FWS[forward_websocket 服务器模式]
        F1[Klein 作为 WS 客户端] -->|连| F2[协议端 host:port/path]
    end
    subgraph RWS[reverse_websocket 客户端模式]
        R1[协议端作为 WS 客户端] -->|连| R2[Klein 监听 bind:port/path]
    end
    subgraph HTTP[http]
        H1[Klein 的 API sender<br/>POST base_url/action] -->|调| H2[协议端 HTTP API]
        H3[协议端上报] -->|POST bind:port/path| H4[Klein 的事件服务]
    end
    F2 & R2 & H4 --> DEC[OneBotEventDecoder] --> IQ[入站队列]
    OQ[出站队列] --> ENC[OneBotMessageEncoder] --> F2 & R2 & H1
```

配置数据结构（`TransportConfig.h`）：`TransportMode` 枚举 + 三个模式各自的 Config 结构 + 公共 `connectTimeoutMs / requestTimeoutMs / maxBodyBytes`（来自 communication.defaults，默认值见[卷04 §1.11](04-配置系统.md)）。

### 时限（`TransportTiming`）

三种传输的时限与重试间隔都在 `TransportConfig.h` 的 `TransportTiming` 里，是代码默认值，不是配置键（测试会调短）：

| 时限 | 值 | 为什么 |
| --- | --- | --- |
| 解析域名、连接（每个地址）、WebSocket 握手；客户端模式读升级请求 | 各 10 秒 | 正常都在一秒内完成；10 秒够系统重发几次丢掉的连接请求 |
| 判活 `idleTimeout` | 90 秒（45 秒时发 ping） | 协议端可能在另一台机器上：宁可晚几十秒发现，也不误断安静的连接 |
| 主动连的重连间隔 | 5 秒 | 协议端重启后尽快连回 |
| 监听失败的重建间隔 | 10 秒 | 端口多半还被占着 |
| HTTP 事件为先到者等待 `eventOrderGrace` | 1 秒 | 保住消息先后，又不被一条慢连接卡住 |

## 2. 共享 WS 会话（OneBotWebSocketSession.cpp，服务器/客户端模式复用）

`runOneBotWebSocketSession(ws, ioContext, inbound, outbound, apiChannel, decoder, encoder, running)` 是两种 WS 模式的会话核心——**单线程同时驱动一个异步读 + 至多一个异步写**：

```cpp
// 伪代码还原（真实实现为 lambda 状态机）
startRead();                                  // 挂起 async_read，完成置 readCompleted
while (running) {
    if (!writePending)                        // ① 没有在途写 → 先弹 API action（有调用方在等），
        if (apiChannel.tryPopAction(a))       //    再弹业务投递；同一写槽串行发出
            writePayload = a.toJson().dump();
        else if (auto d = outbound.tryPop()) {
            voiceCleanup.hold(voiceAttachmentPath(d->message));   // 语音附件登记
            writePayload = encoder.encode(*d).toJson().dump();
        }
        if (writePayload) {
            webSocket.text(true);
            async_write(writePayload);        // 挂起，完成置 writeCompleted
        }
    ioContext.run_for(50ms); ioContext.restart();   // ② 泵 50ms 异步事件
    if (writeCompleted) {                     // ③ 写落定：清 payload、删语音附件；错误→抛异常断线
        ...
        if (writeError) throw beast::system_error(writeError);
    }
    if (readCompleted) {                      // ④ 读落定：先试 API 响应帧（resolve 兑现），
        payload = buffers_to_string(readBuffer);   //   再试事件帧→入队；解析异常只记日志不断线
        try {
            if (auto r = decoder.decodeResponse(payload)) apiChannel.resolve(*r);
            else if (auto e = decoder.decode(payload)) inbound.push(*e);
        }
        catch (...) { LOG_ERROR("OneBot WebSocket数据解析失败"); }
        startRead();                          // 继续挂下一个读
    }
}
// 退出路径：failAll 兑现全部未决 API 调用 → close（不再 run：心跳计时器还挂着，没执行的回调随 io_context 销毁）
```

关键行为：

- **出队即编码**：业务投递的 OneBot action JSON 在这里才生成（队列里是协议无关的 OutboundDelivery）。
- **写是串行的**（`writePending` 门闩）：同一时刻最多一条在途写，天然避免 Beast 不允许并发写的问题；代价是吞吐受限——每 50ms 最多处理一条写+一条读。
- **API 调用优先**：`WebSocketApiChannel` 的 action 队列先于业务投递出队——`call()` 的调用方在同步等响应，不能排在 may-lose 的业务消息后面。异常断线与正常退出都会 `failAll()` 把未决调用按 `networkError` 兑现，调用方不会悬挂到超时。
- **读到的 API 响应**（协议端对 action 的 echo 回包）：`decoder.decodeResponse` 识别"无 `post_type` 且带 `echo`"的帧，先交 `DeliveryReceiptRegistry` 兑现业务投递回执（echo 高段，见附录），未命中再按 echo 兑现 `WebSocketApiChannel` 的 promise；超时已放弃的 echo 迟到到达时静默丢弃。带 `correlation_id` 的业务投递因此能拿到 `sent`/`failed`/`unknown` 与协议端真实 `message_id`（R0.2，见本章附录）；无 `correlation_id` 的投递仍不带 echo，保持历史的 fire-and-forget。
- **语音附件清理**（`VoiceAttachmentCleanup`，RAII）：`hold()` 登记本条投递的音频路径，写完成回调后 `cleanup()` 删除文件——无论成功失败（队列无重试，离队即终态）。前提注释说明：同机部署下 NapCat/Lagrange 等在动作处理时同步读取 record 文件，发送返回后删除是安全的。进程崩溃残留交给系统临时目录清理。
- **退出不阻塞**：`running=false` 后循环退出，直接关 socket 返回，不再推进 io_context；没执行的回调随它析构时销毁、不被调用。所以会话结束后，调用方不能再推进同一个 io_context。
- **心跳判活**（#40，`webSocketTimeouts`）：用 Beast 自带的 `stream_base::timeout`，不另造。对端安静到 `idleTimeout` 的一半时发一次 ping，满 `idleTimeout`（[时限表](#时限transporttiming)）还没有收到任何数据就关掉连接，挂起的读写以 `beast::error::timeout` 失败，走异常断线的那条路。pong、事件、API 响应都算“有动静”，所以不回 pong 但自己发 OneBot 心跳的协议端，间隔小于 `idleTimeout` 就不会被断；既不回 pong、又一直没有任何数据的，每隔 `idleTimeout` 会被断开重连一次。

## 3. 服务器模式 WebSocket（MyWebSocket.cpp，forward_websocket）

```
while (running) {
    try {
        addresses = HostResolver.resolve(host, port);      // 有时限
        io_context ioc;
        websocket::stream<tcp::socket> ws(ioc);
        ws.set_option(webSocketTimeouts(timing));          // 握手时限 + 心跳判活（§2）
        if (token 非空) ws.set_option(decorator{Authorization: Bearer <token>});  // 升级请求头
        connectToAny(addresses);                           // 逐个地址试，每个有时限
        ws.async_handshake(host:port, path);               // 有时限
        retryLog.succeeded("WebSocket（服务器模式）连接成功");
        runOneBotWebSocketSession(...);
    } catch (boost::system::system_error &se) { failure = localToUtf8(se.what()); }
      catch (e) { failure = log_text::reasonOf(e); }
    if (running) { retryLog.failed("WebSocket（服务器模式）<哪一步>失败（目标 host:port/path）：" + failure); waitBeforeRetry(重连间隔); }
}
```

每一步都是异步操作，由 `IoPump.h` 的 `pumpUntil` / `runToCompletion` 边推进边看停止信号（50ms 粒度），任何一步都能在停止时立即放弃（#40）。重连是**全新 io_context + 全新连接**，无状态残留。

**域名解析为什么单独一个线程**（`HostResolver`）：系统的解析函数开始后没法中断，Asio 的异步解析在析构时也会等它做完。所以放进一个分离的线程，到时限或要停止时不再等它，它自己查完就结束；上一次还没查完时接着等同一次，至多有一个这样的线程。

**`TransportRetry`（三种传输共用）**：`waitBeforeRetry` 等一会儿、100ms 粒度听停止信号。`RetryLog` 管重试时的日志：同一原因第一次记清楚，之后每 10 分钟记一次（带持续时长与次数）；恢复时记一条 WARNING（日志文件只收 WARNING 及以上）。连上又马上断的反复只算一次故障，稳定 5 分钟以上再断才重新从头记。

**错误日志三条纪律**：① `boost::system::system_error` 单独 catch（`beast::system_error` 是其子类，一并接住），消息经 `utils::localToUtf8` 转码——Windows 系统错误消息是本地 ANSI 代码页（中文系统为 GBK），直接进 UTF-8 日志即乱码；自家 UTF-8 异常绝不能过该转换（会把 UTF-8 当 GBK 二次转坏），所以两条 catch 分立（2026-09-19 真机回归）。② 错误消息内嵌的编译期源位置（构建机路径）已在 `kleinbot_boost` INTERFACE 层禁用（见卷02），服务器/客户端模式 WS 与 HTTP 事件服务三处接入。③ **日志必须自带本程序配置的端点**：`Connection refused`、`bind: Address already in use` 等系统原文不含地址，服务器模式记 `host:port/path`，客户端模式 / HTTP 事件服务记监听的 `bind:port`；客户端模式对 `address_in_use` 额外提示“协议端服务器模式是否也用了该地址”（2026-10-19）。

## 4. 客户端模式 WebSocket（MyReverseWebSocket.cpp，reverse_websocket）

Klein 当服务端，**同一时刻只服务一个连接**（单 socket 模型，无多客户端/广播）。监听器在传输线程存活期间常驻，只有监听本身失败才重建；单个连接的失败只结束这一个连接：

```
while (running) {                                        // 一个监听周期
    try {
        io_context acceptorIoc;                          // acceptor 专用，长寿命
        acceptor: open(v4) + reuse_address + bind(bindHost,bindPort) + listen()
        while (running) {                                // 每圈接一个连接
            io_context ioc; tcp::socket socket{ioc};     // 每个连接一个新的 io_context
            acceptor.async_accept(socket)（泵 acceptorIoc；停止时关闭监听器后退出两层循环）
            accept 出错 → throw，交给外层重建监听
            try {
                async_read HTTP 升级请求（泵 ioc，同样可取消；到时限截止，超时先关连接（关即取消读）再排干 ioc，然后 continue）
                ① Bearer 校验：isAuthorized 不匹配 → 写 401 (WWW-Authenticate: Bearer) → 关连接 → Warning → continue
                ② 路径校验：request.target() != path → 404 → Warning → continue
                websocket::stream ws{move(socket)}; ws.async_accept(request);  // 完成 WS 升级；时限与心跳判活见 §2
                runOneBotWebSocketSession(ws, ioc, ...);
            } catch (连接级错误，系统错误同样单独 catch 并转码) {
                握手完成前（连上即断、非 HTTP 数据、读请求出错、ws.accept 失败）→ Warning "连接在握手完成前失败，已断开该连接（监听 bind:port）"
                会话中 → Error "已失联（监听 bind:port）：原因；继续监听，等待协议端重新连接"（经 RetryLog 限频）
            }
            // 立即回到内层接下一个连接：不销毁 acceptor、不等待
        }
    } catch (监听失败：open/bind/listen/accept) {
        系统错误转码并带 bind:port 记日志（address_in_use 单独文案）
    }
    if (running) { listenLog.failed("…监听异常（监听 bind:port）：原因；稍后自动重新监听"); waitBeforeRetry(重建间隔); }
}
```

**为什么监听器常驻**（2026-11-26）：旧实现每个连接都新建 acceptor、连接结束即析构。协议端收到 401 后立即重连时，新连接可能已排进旧 acceptor 的积压队列，析构时被内核 RST，对端读响应头得到 connection reset（契约测试在 CI 上偶发失败，绑单核可复现）；握手前出错和会话结束后还要停听一阵。现在等待只留给监听本身失败。

**io_context 生命周期**：acceptor 用自己的长寿命 io_context，每个连接仍用新的 io_context 构造 socket（Asio 允许 accept 到属于另一个执行上下文的 socket）。读请求和会话循环（§2）的回调按引用捕获局部变量，连接异常退出时可能留下已取消、未执行的回调；连接作用域结束时它的 io_context 一并析构，这些回调只被销毁、不被调用。若与 acceptor 共用一个长寿命 io_context，它们会在下一个连接的 `run_for` 里对着已销毁的变量执行。

细节：鉴权先于路径（401 优先于 404）；`Server: KleinBot` 响应头；keep_alive(false)。`bind()` 抛 `address_in_use` 时单独走一条日志，明确写出被占用的 `bind:port` 并提示协议端服务器模式与 Klein 监听不能共用同一地址；该分支同样等重建间隔后重试，不退出进程。停止（`running=false`）时取消等待中的 accept 或请求读取、关闭后退出；会话中途停止由会话循环自行取消收尾。读升级请求有时限（见[时限表](#时限transporttiming)）：超时先关闭该连接（关闭即取消挂起的读，回调里再发起的读也会立刻失败）、把回调跑完、记 Warning，然后继续接下一个，不重建监听器。

## 5. HTTP 传输（OneBotHttpTransport.cpp）

`run()` 里启动**两个角色**：API sender 子线程（出站）+ 事件服务（入站，本线程）。

### 5.1 API sender（Klein → 协议端）

```
while (transportRunning && running) {
    delivery = outbound.tryPop();  没有就睡 50ms
    VoiceAttachmentCleanup cleanup{voiceAttachmentPath(delivery)};   // 离队即登记，迭代结束删除
    action = encoder.encode(delivery);
    url = base_url + "/" + action.action      // base_url 尾带 / 则直接拼
    POST url, body=action.params.dump(), Content-Type: application/json
    可选 Authorization: Bearer <api.access_token>
    超时/取消：connectTimeoutMs/requestTimeoutMs + 双开关 progress callback
    （HttpCancellationState 观察 transportRunning 与 running 两个原子量）
    失败：CURLE 错误→LOG_ERROR；HTTP 非 2xx→LOG_ERROR 状态码；body 有内容则解析并检查
    status!="ok" || retcode!=0 → LOG_ERROR。响应体无重试语义。
}
```

SSL：`VERIFYPEER=1, VERIFYHOST=2`（默认证书校验）。

### 5.2 事件服务（协议端 → Klein）

Beast 实现的极简 HTTP 服务器（`EventServer`，一个对象 = 一个监听周期），每条连接只收一个请求（accept → 读请求 → 响应 → 关闭 keep_alive=false）。单线程，但多条连接同时读（#40）：

- **慢的不挡别人**：连上不发数据、或发得极慢的连接只占着自己那一条，到 `requestTimeoutMs` 关掉。同时至多保留 64 条（`kMaxConnections`），再多就断开最早的。
- **保住消息先后**：处理按连上的先后；先到的还没发完时，后到的最多为它等 `eventOrderGrace`。
- **监听失败会重建**：端口被占、accept 出错时，先把已经连上的请求答完，等重建间隔后重新监听，直到成功或停止。此前出错一次整个 HTTP 传输就结束，连发送线程也一起停。
- 单个请求处理中的异常只记日志，不影响监听与其他请求。

每个请求的检查：

| 检查（顺序固定） | 失败响应 |
| --- | --- |
| 读取请求（超时=requestTimeoutMs，体上限=maxBodyBytes） | body_limit → `413 Payload Too Large`；其他读错误 → `400` |
| 方法必须 POST | `405` |
| 路径必须 == eventPath | `404` |
| Content-Type 前缀必须 `application/json` | `400` |
| 认证（二选一通过即可，仅当配置了任一凭据） | `401` + Warning 日志 |
| body 必须是含 `post_type` 的 JSON 对象 | `400` |
| 全过 → decode → 入队 → **`204 No Content`** | |

认证规则：`bearerAuthorized = eventAuthToken 非空 且 Bearer 匹配`；`signatureAuthorized = eventSignatureSecret 非空 且 X-Signature 匹配 HMAC-SHA1(secret, raw_body)`。`authenticationConfigured = 任一凭据非空`。两者都没配则放行（内网部署场景）。事件服务的系统异常日志统一携带监听的 `events.bind:events.port`，`address_in_use` 单独提示端口已被占用。

## 6. 鉴权与签名（BearerAuth / WebhookSignature）

### BearerAuth（BearerAuth.cpp）

- `buildAuthorizationValue(token)` → `"Bearer " + token`。
- `isAuthorization(header, expected)`：
  - `expected` 为空 → **true**（没配就放行）；
  - 按第一个空格切 scheme，大小写不敏感比较 "Bearer"；跳过多余空格；
  - token 比较用**常数时间** `constantTimeEqual`：`difference = len1^len2`，逐位 OR 进 `difference`，最后判 0——耗时与内容无关，防时序侧信道。

### WebhookSignature（WebhookSignature.cpp）

纯 C++ 实现的 SHA-1 + HMAC-SHA1（无 OpenSSL 依赖）：

- `sha1(input)`：标准实现（填充 0x80 → 补到 56 mod 64 → 8 字节大端位长 → 80 轮压缩 → 20 字节摘要）。
- `hmacSha1(body, secret)`：密钥 >64 字节先 SHA-1 归一；`inner = (key⊕0x36)||body`、`outer = (key⊕0x5c)||sha1(inner)`。
- `signSha1` → `"sha1=" + 40 位小写十六进制`。
- `isAuthorized(signatureValue, body, secret)`：secret 空 → true；否则常数时间比较"来的签名"与"本地重算的签名"。

日志约定：不输出 Secret 或签名原文。

## 7. curl 请求控制（CurlRequestControl）

`src/` 里每个 curl 请求发出前都要经过这套配置（`configure`），由 `architecture_dependency_test.py` 机检（#41）：

| 设置 | 值 | 目的 |
| --- | --- | --- |
| `CURLOPT_NOSIGNAL` | 1 | 多线程安全（不用 SIGALRM） |
| `CURLOPT_CONNECTTIMEOUT_MS` / `TIMEOUT_MS` | 默认各 300000（`kDefaultTimeoutMs`，模型场景 5 分钟）；调用方可传自定义 | 模型长思考不被掐 |
| `CURLOPT_NOPROGRESS=0` + `XFERINFOFUNCTION=cancelWhenStopped` | running 指针 | **优雅退出的取消机制**：progress 回调每次被 curl 调用时检查 `running`，为 false 返回 1 → curl 以 `CURLE_ABORTED_BY_CALLBACK` 终止 |

辅助函数：`cancellationRequested(running)`、`wasCancelled(code,running)`（= code 是 ABORTED_BY_CALLBACK 或现在 running 已 false——后者覆盖"回调没来得及触发但已经在停"的窗口）、`failureStatusCode`（TIMEOUT→504，其他→503）、`failureMessage`（对应中文提示"模型请求超时，请稍后重试。"/"无法连接模型服务，请稍后重试。"）。

`LimitedBody` 与 `receiveInto`：有上限的响应体，超过就中止传输并置 `exceeded`。搜歌、查公网 IP、下载图片用它；搜索与抓网页的上限来自配置，仍用各自的缓冲。

OneBot HTTP API sender 的时限也经 `configure`，但停止信号用自己的双开关回调（同时观察 transportRunning 与 running）。面板拉模型列表、探测看图能力，以及下载图片，没有接停止信号，最多等到各自的时限（[卷04 §8](04-配置系统.md#8-web-配置面板后端configpanelservercpp)、[卷16 §2](16-图片资产系统.md)）。

## 8. OneBot 编解码（Protocol/OneBot）

### 8.1 OneBotAction（OneBotAction.h）

```json
{"action": "send_private_msg", "params": {...}}
```

WS 模式整体 toJson().dump() 后作为一帧文本发出；HTTP 模式 action 拼 URL、params 当 POST body。

### 8.2 事件解码（OneBotEventDecoder.cpp）

输入：WS 文本帧或 HTTP 事件 body。流程：

1. `json::parse(payload)`——**非法 JSON 抛异常**（由调用点捕获：WS 会话记日志继续；HTTP 事件服务回 400）。
2. 不是对象或无 `post_type` → nullopt（**这就是 API 响应被丢弃的地方**）。
3. `post_type` 为空或 `"meta_event"`（心跳）→ nullopt（网络层噪声过滤）。
4. 其余事件全部接收（message/notice/request 均进入队列，由业务层按 post_type 分类处理）。

字段提取：`user_id`（默认0）、`sender.nickname/card`、`group_id`、`message_type`、`post_type`、`raw_message`、`time`、`payload_size_bytes = payload.size()`。

`message_id` 双形态（T3）：数字形态存 `message_id`（int64），字符串形态（NapCat 新版）存 `message_id_raw` 供出站 reply 段原样回填；两者皆缺时记一条 WARNING 留痕（引用降级为仅@不引用）。不能先 `value("message_id", 0LL)`——字符串形态会让 `value()` 抛类型异常丢掉整个事件。

解析前先经 `utils::toValidUtf8`：协议端发来的坏字节换成替换符，不丢整条事件；API 响应同样（#23）。

`message` 数组遍历（逐段，缺字段跳过该段而非整事件失败）。每个内容段先变成一个 `ContentBlock`，按原本的先后放进 `content`；表中“去向”里按种类分开的字段再由 `content` 统一得出，所以一种段认什么、标签怎么写只有一份：

- 中间没有别的内容块隔开的文字合成一块。@、引用、认不出的段不是内容块，不会把两边的文字隔开。
- 首尾空白按整条消息去，可能跨过图片去掉几块；夹在中间的空白保留，空的文字块不留。因此所有文字块接起来就是 `plain_text`。
- 每张图各占一块，没有下载地址的也占（`url` 为空），表情包标记与摘要跟着各自的图。

| 段类型 | 提取 | 去向 |
| --- | --- | --- |
| `text` | `data.text` | 拼成 `plain_text`，去掉首尾空白（at 段独立于 text 段，`"@bot #帮助"` 的文本段会残留空格，群聊命令匹配因此需要它） |
| `image` | `data.url`；`data.subType`（LLOneBot 键名，驼峰，无 summary；NapCat 为 `sub_type` + `summary`——两种都认；数字/字符串宽容提取）、`data.summary` | `message_data_url`（**多图时这几个字段只留最后一张**，每一张都在 `content` 里）；`image_summary` = summary 原样；`image_is_sticker` = subType 非零（QQ NT picSubType 原样透传：0 普通图、1 表情包、7 贴图/联想表情、13 热搜图、11 未见文档）或 summary 非空（R1.1：群观察路径据此给占位符加 ` sticker`、瞥视 hint 写"发送者以表情包形式发送"）。url 为空时置 `image_url_missing`，并 LOG_WARNING 列出 data 字段名（2026-10-30） |
| `video` / `record` / `file` / `json` / `forward` / `markdown` / `keyboard` | `file`（文件名）、`data`（json 卡片内层 JSON 的 `prompt`） | 追加 `attachment_labels`：`[视频]` / `[语音]` / `[文件 名]` / `[卡片 prompt]`（内层非 JSON 或无 prompt 为 `[卡片]`）/ `[合并转发]` / `[卡片]`。2026-10-30 起；此前这些段被忽略，整条消息退化成裸 `[图片]`（真机：38MB 的 png 以文件发送） |
| `mface` | `data.summary`（如 `[狗头]`） | 追加进 `face_summaries`，没有名字时写 `[商城表情]`（R1.1 零成本表情，不下载） |
| `face` | `data.id`（数字/字符串） | 追加 `"face:<id>"` 进 `face_summaries`（R1.1） |
| `at` | `data.qq`（数字/字符串双形态；`"all"` 是广播不记录；读不出号码或超出范围时只跳过这个 @） | `mentioned_ids`（T3 起为群聊触发门槛与指向性回复的结构化判据） |
| `reply` | `data.id`（双形态同 message_id） | `reply_to_message_id` / `reply_to_message_id_raw`（T7b：观察通道凭它还原回复链、同线程消息互相加权） |
| 其他 | — | 忽略 |

`notice` / `request` 事件在通用字段之上补齐事件专属字段后直接返回（T4）：notice 填 `notice_type` / `sub_type` / `target_id` / `operator_id`，request 填 `request_type` / `comment` / `flag`。

### 8.3 动作编码（OneBotMessageEncoder.cpp）

`encode(delivery)` → action + params：

- 目标 variant：`DirectMessageTarget` → `action="send_private_msg", params.user_id=parseNumericId(...)`；`GroupMessageTarget` → `send_group_msg/group_id`。`parseNumericId`：`stoll` 必须消费完整字符串且结果非负，否则抛出 `invalid_argument`（**编码器采取严格校验**——上游保证 ID 为数字）。
- 回应元数据（v2.4.1 T3）：`delivery.reply` 存在时在内容段之前输出 `{"type":"reply","data":{"id":...}}`（`message_id_raw` 非空时字符串原样回填，否则数值 `message_id`）与 `{"type":"at","data":{"qq":parseNumericId(at_user_id)}}`；段顺序固定 `reply → at → 内容`，空字段跳过对应段。
- 消息段 `toSegments`（variant 分派）：

| 语义消息 | OneBot 段 |
| --- | --- |
| `TextMessage` | `{"type":"text","data":{"text":content}}` |
| `ImageMessage{Base64}` | `file: "base64://" + data` |
| `ImageMessage{Url}` | `file: data`（原样 URL） |
| `ImageMessage{LocalPath}` | `file: localFileUrl(path)`：反斜杠归一 `/`；POSIX 绝对路径前缀 `file://`，Windows 盘符/相对路径前缀 `file:///` |
| `MusicMessage` | `{"type":"music","data":{"type":"163","id":song_id}}` |
| `VoiceMessage` | `{"type":"record","data":{"file": localFileUrl(path)}}` |

新增 `OutboundMessage` 变体或 `OutboundTarget` 变体时，两个 `static_assert(!sizeof(T*))` 会让编译期直接报错强制补分支。

### 8.4 第二段翻译（OneBotEventTranslator.cpp，ADR-046，未接入运行路径）

`namespace onebot` 下的一组纯函数，把 `InboundMessage` 变成平台无关的 `InboundEvent`（类型见[卷06](06-消息模型与队列.md)），目前只有测试在用；命令行那条路收的是同一种事件，由命令行插头自己填（[卷07](07-消息调度与路由.md)）：

- **编号**：会话 `onebot:group:<群号>` / `onebot:dm:<对方号>`，参与者 `onebot:user:<号>`，号码是不带前导零的正整数。`conversationId` / `parseConversationId`、`participantId` / `parseParticipantId` 成对，解析失败返回 nullopt。
- **`toInboundEvent(message, bot)`**：只翻译 `post_type == "message"`；缺群号或发送者号的也返回 nullopt。内容直接用解码器排好的 `content`；它为空而旧字段有东西时（手工构造的消息）按文字、图片、表情、附件的顺序从旧字段拼，不丢内容。
- **`toOutboundTarget` / `toConversationRef`**：会话引用 ↔ `OutboundTarget`。编号不是本平台的、写法不对、或与 `kind` 不符时返回 nullopt。
- **`toReplyContext` / `toMessageRef`**：消息引用 ↔ `ReplyContext` 的消息号部分，正整数写法还原成数字形态，其余走字符串形态；`at_user_id` 留给调用方填。
- **`oneBotCapabilities()`**：QQ 固有的能力与限制；单条上限与 `Message::dispatchText` 的两个数相同（[卷07 §5.4](07-消息调度与路由.md)）。

## 9. API 调用通道（OneBotApiChannel / WebSocketApiChannel / HttpApiChannel）

v2.4.1 T1 落地的"问了要拿答案"地基。`OneBotApiChannel` 是纯虚接口：`call(action, params, timeout=10s) → OneBotApiResult{echo, status, retcode, data, networkError}`。与 fire-and-forget 的业务投递相对，调用方在同步等答案（首个消费者是 v2.4.1 T2 的能力探测）。

**WebSocketApiChannel**（WS 服务器/客户端模式共用，main 持有、跨重连存活）：

- `call()`：加锁 → 未决表 ≥ `maxPending`（默认 64）立即按 `networkError` 拒绝 → 自增 echo（跨重连不复位）→ promise 入未决表、action 入内部队列 → 解锁后 `wait_for(timeout)`。超时则从未决表摘除并返回 `networkError`；迟到的响应帧在 `resolve` 因查无此 echo 被静默丢弃。
- `tryPopAction/resolve` 由 WS 会话线程调用（见 §2 写优先级与读分流）；会话异常断线与正常退出都会 `failAll`，把未决调用按 `networkError` 兑现。
- `close()`：程序退出时由组合根调用，未决调用立即按 `networkError` 兑现，之后的 `call()` 立即失败——等答复的线程不必等满时限才能退出。
- 已入队未写出的 action 在断线后仍会在下一条连接上补发（实现端未曾收到过，不算重复）；此时调用方可能已按失败处理——窗口极小，T1 接受该语义。

**HttpApiChannel**（HTTP 组合模式）：curl POST `${api_base_url}/${action}` 同步等响应体，无关联表（echo 仍随 body 发出便于对照）；总超时取调用方与 `requestTimeoutMs` 的较小者；curl 错误/非 2xx/响应解析失败/响应不是 JSON 对象均按 `networkError` 兑现；`status`、`echo` 为 null 或类型不符时按默认值（空、请求自己的 echo）。`retcode` 没写按 0，写了却不是数字算 `networkError`：默认值等于成功的字段，读不出时不能当成功。HTTP 投递的回执（`OneBotHttpTransport`）对 `status`、`retcode` 同理，读不出时回 `unknown`。v2.4.1 T1 已实现并测试，main 侧装配随 T2 消费者一起接线。

**OneBotJoinedGroups**（`Protocol/OneBot`）是通道的一个使用者：实现端口 `src/Port/JoinedGroupsPort.h`，告诉群列表服务她在哪些群里。

- `fetch()`：调一次 `get_group_list`。网络错误、`retcode` 非 0、`data` 不是数组都返回 nullopt；数组里认不出群号的跳过，群名、人数缺了或类型不符按空串、0。
- `avatarUrl(群号)`：按 qlogo 的规则拼地址，不联网。

多久拉一次、留多少个、怎么存，归 `Perception/GroupListService`（[卷22 §1](22-并发与线程模型.md#1-线程清单含数量上下界)、[卷23](23-观察通道与话题会话.md)）。

## 10. 行为边界

| 边界 | 说明 |
| --- | --- |
| 业务出站无重试无对账 | 投递离队后失败即丢（HTTP sender 记日志；WS 写失败断线重连但那条消息已消费）；API 通道（§9）有对账，但业务投递不走它 |
| 客户端模式单连接 | 同一时刻只服务一个连接：监听器常驻，会话期间第二个协议端连上来只会滞留内核 backlog，当前连接结束后按序被接受（不再因 acceptor 析构被重置）。对端断网而没有关连接时，满 `idleTimeout` 由心跳判活断开旧会话（§2），新连接随即被接受。读升级请求有时限：连上不发数据、或只发半截请求头的连接会在时限到时被断开，监听器随即服务下一个 |
| 入站多图简化 | 一条消息多张图时，运行路径只用最后一张（`message_data_url`）；`content` 里每张都有，还没有接进运行路径 |
| 事件服务明文 HTTP | 无 TLS；公网部署须由反向代理终止 TLS |
| 心跳/notice/request 进队列 | decode 只滤 meta_event；notice/request 进入队列后在 `InboundHandler` 交给 `EventRouter` 路由（v2.4.1 起，无订阅者静默丢弃） |

## 附：出站回执（R0.2，2026-10-28）

- `OutboundDelivery.correlation_id` 非空时，WS 会话写循环给编码后的 action 分配 echo（`DeliveryReceiptRegistry::track`，从 `kEchoBase`＝2^40 起，与 `WebSocketApiChannel` 的低段 echo 不重叠），读循环对响应帧先 `receipts.resolve`、未命中再 `apiChannel.resolve`；断连时两者都 `failAll`。循环每秒 `sweep()` 一次，60s 未兑现按 `unknown` 回报。
- HTTP 模式：`runApiSender` 持 `DeliveryReceiptSink*`，按响应体 `status/retcode/data.message_id` 直接回报 `sent`/`failed`；非 2xx、以及没连上（请求一个字节都没发出，按 `CURLINFO_REQUEST_SIZE` 判断）报 `failed`；其余 curl 失败与异常路径由 `ReceiptOnce` 兜底 `unknown`，一次投递只发一份回执。
- `message_id` 双形态（数字/字符串）统一由 `Protocol/OneBot/OneBotMessageId.h` 的 `oneBotMessageIdRaw` 读取。
- 无 `correlation_id` 的投递逐字保持历史行为（不带 echo）。

## 11. 本章文件清单

| 文件 | 内容 |
| --- | --- |
| `src/Network/TransportConfig.h/.cpp` | 模式枚举 + 三配置结构 + 名称函数 |
| `src/Network/WebSocketHead.h` | Boost.Beast/Asio 统一 include 与命名空间别名 |
| `src/Network/OneBotWebSocketSession.h/.cpp` | 共享 WS 会话循环 |
| `src/Network/IoPump.h` | 边推进 io_context 边看停止信号与时限的小工具 |
| `src/Network/TransportRetry.h/.cpp` | 三种传输共用：可打断的等待、重试日志限频 |
| `src/Network/HostResolver.h/.cpp` | 有时限、听停止信号的域名解析 |
| `src/Network/MyWebSocket.h/.cpp` | 服务器模式（Klein 作为客户端连出）+ 断线重连 |
| `src/Network/MyReverseWebSocket.h/.cpp` | 客户端模式（Klein 作为服务端监听）+ 401/404 + 读升级请求超时 + 常驻监听（仅监听失败时重建） |
| `src/Network/OneBotHttpTransport.h/.cpp` | API sender + 事件服务 |
| `src/Network/DeliveryReceiptRegistry.h/.cpp` | 业务投递回执：echo 高段分配、超时/断连按 unknown 兑现、sink 扇出 |
| `src/Network/BearerAuth.h/.cpp` | Bearer 构造/常数时间校验 |
| `src/Network/WebhookSignature.h/.cpp` | SHA-1/HMAC-SHA1 + X-Signature 校验 |
| `src/utils/CurlRequestControl.h/.cpp` | curl 超时/取消/错误映射 |
| `src/Network/VoiceAttachmentCleanup.h` | 语音附件 RAII 清理 |
| `src/Network/OneBotApiChannel.h` | API 调用通道接口（echo 关联语义） |
| `src/Network/WebSocketApiChannel.h/.cpp` | WS 模式 API 通道：echo 未决表 + action 队列 |
| `src/Network/HttpApiChannel.h/.cpp` | HTTP 模式 API 通道：curl 同步请求-响应 |
| `src/Protocol/OneBot/OneBotAction.h` | action 信封（含 echo 序列化） |
| `src/Protocol/OneBot/OneBotApiResult.h` | API 调用统一回报结构 |
| `src/Protocol/OneBot/OneBotEventDecoder.h/.cpp` | 事件 → InboundMessage；响应帧 → OneBotApiResult |
| `src/Protocol/OneBot/OneBotEventTranslator.h/.cpp` | InboundMessage → 平台无关的 InboundEvent；编号的写法与解析（ADR-046，未接入运行路径） |
| `src/Protocol/OneBot/OneBotMessageEncoder.h/.cpp` | OutboundDelivery → action |
| `src/Protocol/OneBot/OneBotJoinedGroups.h/.cpp` | 她在哪些群里、群头像地址（§9） |
| `src/Protocol/OneBot/CapabilityBroker.h/.cpp`、`TypingIndicator.h/.cpp` | 探测协议端支持什么、“正在输入”（[卷18 §7](18-支撑模块.md)） |
| `src/Protocol/OneBot/OneBotMessageId.h` | `data.message_id` 数字/字符串双形态读取（WS 与 HTTP 回执共用） |
