# KleinBot 技术设计文档

> 文档性质：正式技术设计与实现事实来源
>
> 适用版本：KleinBot `v2.4.2`（以当前源码为准）
>
> 更新原则：本文档记录已经被代码采用的设计。临时方案、实验结果和讨论过程放在本地工作笔记里，不随仓库公开；文中标“内部笔记”的设计稿即指它们。实验结论合入本文档后，临时文件不再作为实现依据。

## 1. 文档范围与事实边界

本文档覆盖：

- 进程启动、配置加载和资源初始化；
- 入站 WebSocket、消息队列、工作线程和消息分发；
- 命令系统、普通聊天、视觉识别、图片生成、语音和音乐消息；
- 模型注册、模型适配器、Function Calling 和工具执行；
- 用户会话、上下文窗口、SQLite 原始对话、长期记忆和召回；
- 定时任务、日志、并发模型、优雅退出和部署资源；
- 当前限制、已知风险和后续演进方向。

下列内容不属于 KleinBot 的职责：

- QQ 登录、QQ 协议实现和账号风控；
- OneBot/LLOneBot 的协议端实现；
- 外部模型服务、TTS 服务、图片生成服务和网易云接口的可用性保证；
- API 密钥的生成、托管和轮换。

KleinBot 是一个 C++ 应用层机器人。它通过 OneBot 兼容协议端提供的服务器模式或客户端模式 WebSocket 与 QQ 生态连接，接收事件并发送动作请求（配置值分别为 `forward_websocket` / `reverse_websocket`）。

## 2. 项目定位

KleinBot 的核心目标是把 QQ 消息转换为可编排的模型请求，并把模型或命令结果转换回 QQ 消息。它同时提供按用户隔离的会话状态、原始对话归档和可异步提取的长期记忆。

当前实现的主要技术栈：

| 层次 | 技术 |
| --- | --- |
| 语言 | C++，使用 C++11 及以上可用特性 |
| 构建 | CMake，源码使用 `GLOB_RECURSE` 收集 |
| 网络 | Boost.Asio / Boost.Beast WebSocket |
| HTTP | libcurl |
| JSON | 内嵌的 `Library/nlohmann/json.hpp` |
| 持久化 | SQLite3，WAL 模式 |
| 并发 | `std::thread`、`std::mutex`、条件变量、消息队列和按 key 调度的动态线程池 |
| 外部协议 | OneBot v11 风格事件与动作外壳 |
| 模型标准 | OpenAI 兼容接口、Anthropic 接口抽象 |
| 许可证 | MIT（仓库根目录 `LICENSE`） |

## 3. 总体架构

### 3.1 逻辑分层

```text
QQ / OneBot 协议端
        │
        ├── forward_websocket：单条 Universal WS
        ├── reverse_websocket：单条 Universal WS
        └── http：HTTP API + HTTP事件上报
        │  一次运行只选择一种模式
        ▼
OneBotEventDecoder
        │  OneBot JSON → InboundMessage
        ▼
InboundMessageQueue
        │
        ▼
main 线程轮询 + KeyedTaskScheduler
        │
        ▼
InboundHandler::handle
        │  长度检查、消息过滤
        ▼
Message
        ├── CommandRegistry → 命令执行 → OutboundMessage
        ├── ChatService → UserSessionService → Dock → LLMPort
        └── 图片消息 → ImageAssetStore → ChatService 工具编排
                         ├── inspect_image → Vision → Dock
                         ├── generate_image → ImageAssetStore → OutboundMessage
                         └── send_image → OutboundMessage
        │
        ▼
MessageSenderPort / QueuedMessageSender
        │  target + OutboundMessage
        ▼
OutboundMessageQueue
        │  OutboundDelivery
        ▼
OneBotMessageEncoder
        │  OneBotAction → JSON envelope
        │
        ▼
活动传输发送循环
        ▼
QQ / OneBot 协议端
```

旁路服务：

- `ConversationStore`：对话原始历史的 SQLite 写穿、读取和关键词检索；
- `ImageAssetStore`：用户图片和生图结果的本地文件、SQLite 元数据、资源引用和生命周期清理；
- `MemoryService`：长期记忆异步批处理、模型提取、更新、失效和召回；
- `PersonCards`：人物卡的读写、缓存与渲染，卡片存在长期记忆的结构化事实表里（ADR-032，§11.8）；
- `GroupCards`：群卡（关于一个群的几项事实）的读写、缓存与渲染，与人物卡同一套存储，属主记为 0、主体是 `group:<群号>`（ADR-036，§11.9）；
- `KnowledgeLedger` / `ReflectionService`：认识账本（ADR-028）与回想（ADR-030）——账本存她从经历里整理出的认识（新写的一律是不挂群、不挂人的“当…时，我…”，ADR-035；另有一类说话方式 kind=style，ADR-044），取用每轮把其中相关的几条带进群聊判定与表达（ADR-029），回想定时让她把最近的决策连同之后的现场想一遍，读法记成反馈、认识的增改写回账本、关于这个群的事实写进群卡；回想服务自有一条工作线程（§4.2、§10.8）；
- `LearningBacklog`：学习积压（ADR-037）——回想与长期记忆提取换过的模型都没成时，这次发给模型的请求原样存进会话库的 `learning_backlog`，10 分钟重发一次、至多 3 次，用完等模型恢复（任何一次学习调用成功）后全部补上，存满 7 天丢弃；两个服务共用这一张表；
- `ModelUsageStore`：模型用量的累计——`Dock` 每次调用结束后经 `Port/ModelUsageReporter.h` 报一次，按日期、模型、用途标签累加次数、输入、缓存命中与输出，另按次留 14 天带会话标识的明细（§10.9、§13.5）；
- `ReminderStore` / `ReminderService`：提醒的 SQLite 持久化与内存到期队列调度；
- `Log`：错误、警告和重要信息的异步文件日志；
- `ModelRegistry`：从 `ModelsName.json` 注册模型名称到供应商配置的映射；另提供全部已注册模型名（`modelNames()`），供配置引用检查（`Configuration/ModelReferenceCheck`）与面板保存时对照。

### 3.2 主要对象关系

`main.cpp` 负责组装对象和控制线程生命周期，不负责业务规则。对象装配顺序为：

1. `ConfigLoader` 读取并校验 `.config.json`（点前缀隐藏），返回不可变 `SchemaConfig`；
2. Bootstrap 将 Schema DTO 映射为各模块拥有的 Options 和 `TransportConfig`；
3. `ModelRegistry` 读取模型注册文件；
4. `ConversationStore`、`ImageAssetStore`、`ReminderStore` 和 `ModelUsageStore` 打开同一 SQLite 数据库；`ReminderService` 构造时重建内存到期队列（漏触发处理见第 15 章）；
5. `UserSessionService` 持有用户内存状态、对话存储和图片资源存储引用；
6. `Dock` 注册 `OpenAIStandard` 与 `AnthropicStandard`；
7. `MemoryService` 复用同一数据库路径，启动长期记忆线程；
8. `ToolRegistry` 注册时间、对话召回、图片工具、联网搜索与网页抓取（2026-11-15 L2.a 起始终注册，是否对模型开放看各自活值里的 `enabled`，ADR-023）和提醒工具（`set_reminder` / `list_reminders` / `cancel_reminder`，核心功能无条件注册），以及群聊离场 `leave_topic`（2026-11-16 起，只在群聊开放，跟进服务构造后接线，ADR-024）与用语音说 `send_voice`（2026-11-16 起取代 `set_voice_mode`，总开关开且语音服务可达时开放，ADR-025），以及只在管理员私聊里开放的认识账本三工具（`remember_guidance` / `review_guidance` / `forget_guidance`，ADR-028）与手动回想 `reflect_now`（ADR-030，回想服务构造后 `bind`）、手动整理 `tidy_guidance`（ADR-041，同样在回想服务构造后 `bind`）、写人物卡的 `update_person_card`（ADR-032，长期记忆开着时开放）、写群卡的 `update_group_card`（ADR-036，只在群聊开放，长期记忆开着时可用）；
9. `ChatService` 编排模型调用、工具循环和上下文落盘；
10. 组合根创建 `CommandRegistry`、`Voice`、消息队列、sender 和 OneBot codec，并集中注册命令；
11. `Message` 只持有已装配依赖并负责意图路由；
12. 组合根按 `TransportConfig` 只启动一个活动通信线程，同时启动定时任务和按 `user_id` 分片的消息执行器。

### 3.3 当前架构实况

日常阅读只使用下面四张小图。它们分别描述主流程、核心依赖、数据生命周期和线程生命周期；未来规划与低优先级债务不放入主流程图。

#### 3.3.1 用户消息主流程

```mermaid
flowchart LR
    QQ[QQ / OneBot]
    IN[活动传输 + OneBot适配器]
    IQ[入站队列]
    WORKER[消息工作线程]
    ROUTER[Message路由器]
    COMMAND[CommandRegistry]
    CHAT[ChatService]
    OUT[QueuedMessageSender]
    OQ[OutboundMessageQueue]
    ENCODER[OneBotMessageEncoder]

    QQ <--> IN --> IQ --> WORKER --> ROUTER
    ROUTER --> COMMAND
    ROUTER --> CHAT
    COMMAND -->|语义化结果| ROUTER
    ROUTER --> OUT
    CHAT --> OUT
    OUT --> OQ --> ENCODER --> IN
```

这张图只回答“QQ 消息如何进入和离开系统”，不展开模型、数据库和长期记忆。

#### 3.3.2 应用核心依赖

```mermaid
flowchart TD
    Message --> CommandRegistry
    Message --> ChatService
    Message --> MessageSenderPort
    Message --> ImageAssetStore
    CommandRegistry --> Command
    Command --> Action
    ToolRegistry --> Action
    Action --> SearchProvider
    SearchProvider -.实现.-> TavilySearchProvider
    Action --> UserSessionService
    ChatService --> UserSessionService
    ChatService --> ToolRegistry
    ChatService --> Dock
    ChatService --> MemoryService
    ToolRegistry --> ImageAssetStore
    ToolRegistry --> Dock
    UserSessionService --> ModelRegistry
    UserSessionService --> ConversationStore
    UserSessionService --> ImageAssetStore
    MemoryService --> ConversationStore
    MemoryService --> MemoryStore
    MemoryService --> Dock
    Dock --> LLMPort
    LLMPort -.实现.-> OpenAIStandard
    LLMPort -.实现.-> AnthropicStandard
    MessageSenderPort -.实现.-> QueuedMessageSender
```

这张图只描述核心对象的依赖方向。配置文件读取被限制在组合根和 `src/Configuration/`；`src/Bootstrap/` 是唯一同时认识 Schema DTO 与运行时模块 Options 的映射边界，业务模块只接收自己拥有的配置类型。该规则由 `ArchitectureDependencyPython` 自动检查。

#### 3.3.3 上下文、原始历史和长期记忆

```mermaid
flowchart TD
    USER[用户消息]
    CONTEXT[内存上下文窗口]
    RAW[conversations原始历史]
    BATCH[Memory pending batch]
    EXTRACT[MemoryExtractor]
    MEMORY[memories长期记忆]
    RECALL[recall工具]
    EVIDENCE[原始对话证据]
    SEARCH[联网搜索临时证据]

    USER --> CONTEXT
    USER --> RAW
    USER --> BATCH --> EXTRACT --> MEMORY
    RECALL --> MEMORY
    RECALL --> RAW
    MEMORY --> EVIDENCE
    RAW --> EVIDENCE
    SEARCH -->|仅当前工具轮次| CONTEXT
```

这张图强调这些概念不能合并：上下文是临时模型输入，原始历史是持久化事实，长期记忆是异步派生数据；联网搜索结果只作为当前工具轮次的临时证据，不写入原始历史或长期记忆，最终回答仍按普通 assistant 消息持久化。对明确包含实时、在线人数、天气、新闻或近期局势等信号的问题，应用层在首个 OpenAI 兼容请求中设置 `tool_choice=klein_web_search`；配置段仍名为 `web_search`。模型侧使用独立名称，避免部分网关抢占保留的 `web_search` 名称并将搜索结果折叠为普通文本。工具结果回灌后立即清空强制选择，后续总结仍由模型自动完成。如果模型在工具已注册时错误声称无法联网，`ChatService` 丢弃该回答并强制联网重试一次。

工具结果具有编排策略：搜索 Action 返回的结果被标记为“必须综合”，回灌后由请求级 System Prompt 切换到证据综合阶段。模型发起工具调用时产生的 “I'll search” 等前导文本不会写入临时 assistant 工具消息，避免它在第二次模型请求中诱导出搜索引擎式列表。若最终候选回答仍泄漏原始结果、内部字段或搜索过程，`ChatService` 最多执行一次无感综合纠偏；纠偏仍只使用本轮临时证据，不改变持久化边界。

#### 3.3.4 线程和退出关系

```mermaid
flowchart TD
    MAIN[main主线程]
    POOL[KeyedTaskScheduler]
    MEMORY[MemoryService线程]
    GLANCE[GlanceService线程]
    REFLECT[ReflectionService线程]
    TIMER[pollingThread]
    RENDER[渲染执行器]
    FORWARD[服务器模式WebSocket线程]
    REVERSE[客户端模式WebSocket线程]
    LOG[日志线程]

    MAIN --> POOL
    MAIN --> MEMORY
    MAIN --> GLANCE
    MAIN --> REFLECT
    MAIN --> TIMER
    MAIN --> RENDER
    MAIN --> FORWARD
    MAIN --> REVERSE
    MAIN --> LOG
    MAIN -.停止顺序.-> POOL
    POOL -.完成后.-> GLANCE
    GLANCE -.完成后.-> MEMORY
    MEMORY -.完成后.-> REFLECT
    REFLECT -.完成后.-> TIMER
    TIMER -.完成后.-> RENDER
    RENDER -.完成后.-> FORWARD
    FORWARD -.完成后.-> REVERSE
    REVERSE -.完成后.-> LOG
```

虚线表示当前 `resourceCleanup` 的等待顺序，不表示对象调用关系。

<details>
<summary>展开完整依赖诊断图（仅用于排查交叉依赖）</summary>

下面的完整关系图只用于排查依赖和定位债务，不作为日常理解入口：

```mermaid
flowchart TB
    subgraph External[外部系统]
        QQ[QQ / OneBot 协议端]
        LLM[OpenAI / Anthropic 兼容服务]
        VITS[GPT-SoVITS]
        MUSIC[网易云搜索接口]
        FS[本地文件系统]
        SQLITE[(SQLite)]
    end

    subgraph Inbound[入站适配层]
        FWS[MyWebSocket\n服务器模式（Klein 作客户端连出）]
        RWS[MyReverseWebSocket\n客户端模式（Klein 作服务端监听）]
        HTTP[OneBotHttpTransport]
        DECODER[OneBotEventDecoder]
        MQIN[InboundMessageQueue]
        WORKERS[KeyedTaskScheduler]
        MSG[Message\nQQ 意图路由与输出决策]
        TIMER[pollingThread / ReminderService\n时间驱动入口]
    end

    subgraph Core[应用核心]
        CR[CommandRegistry]
        CMD[Command 子类]
        CHAT[ChatService]
        SESSION[UserSessionService]
        TOOLS[ToolRegistry / Tool]
        MEMORY[MemoryService / MemoryExtractor]
        DOCK[Dock\nLLMPort 注册与路由]
        MODEL[ModelRegistry]
    end

    subgraph Outbound[出站适配层]
        OAI[OpenAIStandard]
        ANT[AnthropicStandard]
        QUEUED[QueuedMessageSender]
        ONEBOT[OneBotMessageEncoder]
        VOICE[Voice]
        CLOUD[CloudMusicID]
        MQOUT[OutboundMessageQueue]
    end

    subgraph Persistence[持久化适配层]
        CONV[ConversationStore]
        MEMSTORE[MemoryStore]
    end

    QQ <--> FWS
    QQ <--> RWS
    QQ <--> HTTP
    FWS --> DECODER
    RWS --> DECODER
    HTTP --> DECODER
    DECODER --> MQIN
    MQIN --> WORKERS
    WORKERS --> MSG
    MSG --> CR
    CR --> CMD
    CMD --> SESSION
    MSG --> CHAT
    TIMER --> CHAT
    CHAT --> SESSION
    CHAT --> TOOLS
    CHAT --> DOCK
    CHAT --> MEMORY
    SESSION --> CONV
    MEMORY --> MEMSTORE
    MEMORY --> CONV
    DOCK --> OAI
    DOCK --> ANT
    OAI --> LLM
    ANT --> LLM
    MSG --> VOICE
    MSG --> QUEUED
    CMD -->|CommandResult返回| MSG
    TIMER --> QUEUED
    QUEUED --> MQOUT
    MQOUT --> ONEBOT
    ONEBOT --> FWS
    ONEBOT --> RWS
    ONEBOT --> HTTP
    VOICE --> VITS
    CMD --> CLOUD
    CLOUD --> MUSIC
    CONV --> SQLITE
    MEMSTORE --> SQLITE
    VOICE --> FS
```

这个架构不是完全纯粹的六边形架构，而是渐进式重构后的折中结果：

- OneBot 原始报文由 `OneBotEventDecoder` 在边缘转换为 `InboundMessage`，业务队列不再保存协议 JSON；
- `ReminderService + pollingThread` 是第二个入站驱动源，它经渲染执行器直接调用 `ChatService`，不经过 `Message`；
- `Dock` 位于核心边界，负责依据 `api_standard` 选择 `LLMPort` 实现；它不是某个供应商适配器；
- `QueuedMessageSender` 通过 `MessageSenderPort` 接收语义消息，出站队列不包含 OneBot、Milky 或 Satori 报文；
- `OneBotMessageEncoder` 位于协议边缘，当前客户端模式 WebSocket 在出队后才构造 OneBot action；
- Voice 能力尚未全部通过专门端口隔离；
- `InboundMessageQueue` 和 `OutboundMessageQueue` 都由组合根持有并通过引用注入；配置也由组合根加载后按领域切片注入。

</details>

### 3.4 架构层次和允许的依赖方向

项目采用“适配器依赖核心，核心不依赖具体外部协议”的方向。允许关系如下：

| 调用方 | 允许依赖 | 禁止直接依赖 |
| --- | --- | --- |
| `MyWebSocket` / `MyReverseWebSocket` | 入站队列、出站投递队列、协议编码器和 `TransportConfig` | `Configuration`、`UserSessionService`、模型供应商 SDK、SQLite 表细节 |
| `Configuration` | JSON、Schema DTO、诊断 | `Network`、业务服务、模块 Options |
| `Bootstrap` | Schema DTO、模块 Options、适配器配置、`utils/Live.h`（活值，ADR-023） | 业务规则和运行期业务状态 |
| `Message` | `CommandRegistry`、`ChatService`、`MessageSenderPort` | SQL、OpenAI/Anthropic 请求 JSON、OneBot socket 写操作 |
| `Command` | 命令文本、`CommandContext`、注入的 `Action` | 直接实现已迁移 Action 的业务逻辑、拼 OneBot/CQ 协议字符串 |
| `Action` | 结构化参数、`ActionContext` | 对应业务操作的 `ActionResult` | QQ 命令语法、模型 tool_call 协议、OneBot 消息格式 |
| `ActionTool` | `ActionDescriptor`、Tool 参数 | `ToolResult` | 重复实现 Action 业务规则 |
| `WebSearchAction` | `SearchProvider`、`WebSearchOptions` | 当前轮次结构化搜索证据 | 直接依赖 Tavily HTTP 协议、持久化网页内容 |
| `TavilySearchProvider` | Tavily endpoint、API Key、代理和超时 | `SearchResult` 集合 | 模型调用、对话持久化、工具循环 |
| `ChatService` | `UserSessionService`、`Dock`、`ToolRegistry`、`MemoryService` | QQ 群/私聊概念、CQ 码、WebSocket、SQLite SQL、libcurl |
| `UserSessionService` | `ModelRegistry`、`ConversationStore`、`MemoryService` 协作接口 | WebSocket、OneBot、具体模型 HTTP 协议 |
| `Dock` | `LLMPort` 和适配器注册表 | 用户会话、QQ 消息、命令匹配 |
| `OpenAIStandard` / `AnthropicStandard` | HTTP、供应商 JSON、统一端口 DTO | 用户状态、命令、QQ 目标 ID、长期记忆策略 |
| `ConversationStore` / `MemoryStore` | SQLite 和存储 DTO | 模型调用、QQ 发送、命令业务 |
| `QueuedMessageSender` | `OutboundMessage`、协议无关 target、`OutboundMessageQueue` | OneBot/Milky/Satori JSON、socket、模型调用 |
| `OneBotMessageEncoder` | `OutboundDelivery`、OneBot action 名称 | WebSocket/HTTP 生命周期、业务路由、队列所有权 |
| `WebUI::ConfigPanelServer` | `ConfigLoader`/`ConfigWriter`（配置校验与写回）、`ConfigSnapshotStore`（只读当前快照，const 引用）、`ConfigReloader`（保存后的重载，与 `#刷新配置文件` 同一入口，ADR-023）、`DefaultPersona`（查看与保存默认人格）、`BearerAuth`、工作目录下的 `panel.html` | 消息队列、业务服务、通信传输、SQLite |

反方向的约束：`Bootstrap/`（运行时设置映射、规则表、活值集合、重载入口）只允许组合根 `src/main.cpp` 与面板 `WebUI/` 包含，任何业务模块都不得包含（ADR-023，2026-11-15 起由 `ArchitectureDependencyPython` 机检）。

平台的代码（`Network/`、`Protocol/`、`Console/`）只许边缘模块包含，其余模块默认禁止，同样机检；现有三处例外登记在 `KNOWN_PLATFORM_INCLUDES`（ADR-051）。

核心模块不得包含具体功能的头文件（[设计哲学](design-philosophy.md)），同样机检：核心与通用机制的名单在 `tests/architecture_dependency_test.py`，没列进去的模块一律当作功能；已有的包含逐条登记在 `KNOWN_CORE_FEATURE_INCLUDES`，只减不增（#52）。

更一般的约束是下层模块不得包含上层模块，同层可以互相包含，同样由 `ArchitectureDependencyPython` 机检（ADR-045）。模块属于哪一层，以 `tests/architecture_dependency_test.py` 里的 `LAYERS` 为准，新增模块必须登记；暂时没理顺的反向包含逐条登记在同一文件的 `KNOWN_UPWARD_INCLUDES`，现有一条：`Persistence/ConversationStore.cpp` 包含 `Memory/TextRecall.h`。

取本地时间统一走 `utils/LocalDate.h` 的 `localTimeOf`（线程安全）。`src/` 里直接调用 `localtime`、`gmtime`、`ctime`、`asctime` 会被同一项检查拒绝：它们返回进程内共享的静态缓冲，多线程同时调用是数据竞争（#44）。

每个 curl 请求发出前都要经过 `utils/CurlRequestControl.h` 的 `configure`（时限与停止信号）。同一项检查按次数比对 `src/` 里每个文件的 `curl_easy_perform` 与 `configure`，绕过的会被拒绝（#41）。`curl_global_init` 只在 `main` 里、第一条日志之前做一次：那时还只有一个线程。

依赖方向规则的目的不是追求图形上的“纯洁”，而是控制变化的爆炸半径：

- OneBot 协议变化只应影响入站 OneBot 解析和 `Protocol/OneBot`；Milky、Satori 等协议应新增边缘适配器，不修改语义队列；
- 模型供应商变化只应影响 `LLMPort` 适配器和必要的统一契约；
- SQLite 查询变化只应影响 Store；
- 上下文和记忆策略变化应集中在 `UserSessionService`、`ChatService` 和 `MemoryService`；
- 新能力优先实现 Action；需要显式命令时增加 Command 适配器，需要自然语言调用时通过 `ActionTool` 暴露。未迁移的旧命令继续按现有 Command 模式工作。

### 3.5 组合根、所有权和引用规则

`main()` 是组合根。所有长生命周期的可变服务应由组合根创建，其他对象通过引用或端口使用：

| 对象 | 当前所有者 | 使用方式 | 生命周期要求 |
| --- | --- | --- | --- |
| `LiveSettings`（活值集合，ADR-023） | `main` 栈对象，声明在所有服务之前 | 只有 `ConfigReloader` 经规则表的应用函数替换成员快照（唯一例外：语音总开关 `globalVoice` 还由 `AdminControlAction` 改，后写者生效）；使用方只拿单个成员的 `const Live<T> &`：L1.a–L1.f 起 `UserSessionService`、`ChatService`、三个专用端点来源、`Voice`、`SendVoiceTool`（只读语音总开关；原 `VoiceModeAction` 已于 2026-11-16 删除，ADR-025）、`MemoryService`、`Dock` 的两个适配器、`TavilySearchProvider`、`WebSearchAction`、`WebFetchAction`、`GlanceService`、`EngagementService`、`Message`，L2.a–L2.d 起另有 `GroupContextService`（机器人名字）、`DecisionRecorder`、策略外壳 `SwitchingPolicy`、judge 的调用目标解析与组合根里的网页摘录、长度粗检、瞥视视觉就绪判断 | 必须晚于所有使用者析构 |
| `ConfigReloader`（唯一的重载入口，ADR-023） | `main` 栈对象，紧随 `LiveSettings` | `AdminControlAction` 的刷新回调、面板线程持引用 | 面板线程与消息任务退出前不可析构 |
| `ModelRegistry` | `main` 栈对象 | 多处持引用 | 必须晚于所有引用者析构 |
| `ConversationStore` | `main` 栈对象 | USS 和记忆服务持引用 | 必须早于 USS 创建、晚于 USS 析构 |
| `UserSessionService` | `main` 栈对象 | ChatService、Message、Command 持引用 | 消息任务退出前不可析构 |
| `Dock` | `main` 栈对象 | ChatService、MemoryExtractor、图片工具与 `#生成图片` 持引用 | 模型调用和记忆线程退出前不可析构 |
| `ModelUsageStore`（模型用量） | `main` 栈对象，紧接在 `Dock` 之前 | `Dock` 经端口持指针，面板线程持指针（读），`pollingThread` 持引用（清理明细） | 晚于 `Dock`、面板线程与定时线程 |
| `MemoryService` | `main` 栈对象 | ChatService、USS、Recall tool 使用 | 消息线程完成后再 shutdown |
| `PersonCards`（人物卡，ADR-032） | `main` 栈对象，紧随 `MemoryService` | `Message`、`EngagementService` 持指针，`UpdatePersonCardAction` 持引用 | 先于工具注册表构造、后于它析构 |
| `GroupCards`（群卡，ADR-036） | `main` 栈对象，紧随 `PersonCards` | `Message`、`EngagementService`、`ReflectionService` 持指针；写群卡工具与 `ForgetGuidanceAction` 的删除回调是捕获它引用的 lambda | 先于工具注册表构造、后于它析构 |
| `KnowledgeLedger`（认识账本，ADR-028） | `main` 栈对象，先于工具注册表构造 | 账本三工具与 `ReflectionService` 持引用，`Message`、`EngagementService` 持指针（取用） | 晚于所有使用者析构 |
| `ReflectionService`（回想，ADR-030） | `main` 栈对象，构造在决策库、记录器、账本、群内容库之后 | `pollingThread` 调 `pump`，`ReflectAction` 与 `ConsolidateAction` 经 `bind` 持指针 | 先于它依赖的对象析构；线程在 `resourceCleanup` 里先于 `pollingThread` 收（§4.3） |
| `ToolRegistry` | `main` 栈对象 | ChatService 持只读引用 | ChatService 存活期间不可析构 |
| `Action` 实例 | `main` 栈对象 | Command 与 ActionTool 持引用 | Command、Tool 和 Message 析构前不可析构 |
| `CommandRegistry` | `main` 栈对象 | Message 持引用 | Message 析构前不可析构 |
| `Voice` | `main` 栈对象 | Message 持引用 | Message 析构前不可析构 |
| `ChatService` | `main` 栈对象 | Message 持引用；渲染执行器上的任务经组合根的函数调用 | 渲染执行器、消息线程退出前不可析构 |
| `OutboundMessageQueue` | `main` 栈对象 | QueuedMessageSender 写入，活动传输消费 | sender 和传输线程退出前不可析构 |
| `QueuedMessageSender` | `main` 栈对象 | Message、定时线程和渲染执行器经端口引用 | 所有发送调用结束前不可析构 |
| `OneBotMessageEncoder` | `main` 栈对象 | 当前客户端模式 WebSocket 持只读引用 | 使用它的传输线程退出前不可析构 |
| `Message` | `main` 栈对象 | 工作任务捕获引用 | 消息执行器活动任务退出前不可析构 |

项目采用“拥有者持值，使用者持引用”的默认策略：

- 不为没有共享所有权需求的服务使用 `shared_ptr`；
- 不允许 Command 或 Tool 在内部重新创建全局服务副本；
- 构造函数依赖必须在成员声明顺序和对象创建顺序上成立；
- 引用成员不表达所有权，组合根必须保证其生命周期；
- 调用期数据，例如 `user_id`，不能伪装成构造期依赖，应放入 `CommandContext` 或 `ToolContext`。

### 3.6 有意保留和有意延迟的设计

以下事项不能在后续迭代中被误判为“看到接口就立刻抽象”：

1. **暂不抽 `MessagePort`**：只有 QQ 一个真实消息入站协议时，无法知道正确的通用契约。出现 HTTP webhook、CLI 或其他第二入站源后，再从两个实现的交集抽取，避免把 `group_id`、CQ 码等 QQ 特有概念写入核心端口。
2. **命令分发留在适配层**：命令前缀和部分命令行为与聊天入口及 QQ 交互方式相关。`ChatService` 只负责模型对话，不负责决定一段文本是不是 `#命令`。
3. **暂不抽通用 HttpClient**：模型调用、搜索、抓网页、语音各有各的 libcurl 用法，没有共同的形态，不为它们造一个通用客户端。两个模型适配器之间不属于这种情况：原来各有一份 `http_post`，只有请求头不同，重试的缺陷（Issue #24）也要改两遍，所以收成 `ModelApiCaller/ModelHttp` 一份，只供模型适配器用。
4. **暂不抽 ConversationStorePort**：当前只有 SQLite 实现。USS 已经隔离“何时存”，Store 隔离“怎么存”；第二个真实存储后端出现前，额外接口收益有限。
5. **不为形式纯度一次性移除全部单例**：配置单例、`TimingTast` 单例和 `JsonParse` 单例均已移除。入站、出站消息队列、提醒队列和配置快照均由组合根持有；其他单例仍应在有具体收益和测试保护时逐步收敛。

这些是“决策延迟”，不是忘记实现。后续修改如果要推翻，应先记录新需求、替代方案、迁移范围和验证结果。

### 3.7 核心模块契约

| 模块 | 输入 | 输出 | 允许修改的状态 | 失败语义 |
| --- | --- | --- | --- | --- |
| `MyWebSocket` | Universal WebSocket frame、两类队列、OneBot codec | `InboundMessage` 入队或 OneBot action write | 连接状态和两类队列 | 解析、连接、握手各有 10 秒时限；对端 90 秒没有任何动静就断开；失败后记录并 5 秒后重连 |
| `MyReverseWebSocket` | Upgrade 请求、两类队列、OneBot codec | `InboundMessage` 入队或 OneBot action write | 连接状态和两类队列 | 401/404 拒绝握手；连接失败或断线后立即接受下一个连接（对端 90 秒没有任何动静也算断线），仅监听失败时 10 秒后重建监听 |
| `OneBotHttpTransport` | HTTP API/Webhook、两类队列、OneBot codec | HTTP action 或 `InboundMessage` | 连接状态和两类队列 | 协议/鉴权错误返回状态码，网络错误记录日志；监听失败 10 秒后重建 |
| `OneBotEventDecoder` | OneBot JSON | `InboundMessage` 或忽略结果 | 无 | 非法 JSON 抛异常，由传输边缘捕获；标量字段类型宽容（数字字段字符串化可解析、垃圾值回退默认值，JS 系实现端差异不丢事件） |
| `OneBotEventTranslator`（未接入运行路径，ADR-046） | `InboundMessage`、`BotIdentity` | 平台无关的 `InboundEvent`；会话引用、消息引用与现有出站结构的互换 | 无 | 非 message 事件、指不出会话或发送者的消息、解析不了的编号返回空，不抛异常 |
| `Platform`（插座，ADR-051） | 由各平台实现；现在只有命令行 `ConsolePlatform` | 能力、收到的 `InboundEvent`、往会话里送一条、多带来的工具、关于人与会话的事实 | 由实现决定 | 由实现决定 |
| `DirectConversation`（只有 `kleinbot_console` 在用，ADR-051） | `Platform`、`ChatService`、参与者 → 内部编号的函数 | 收到一条就回一条，送回同一个会话 | 无（历史由 `ChatService` 写） | 按 `ChatReply` 的状态给固定句；出异常时记日志并告诉对方，不影响下一条；多人会话只记日志 |
| `CapabilityBroker` | `poll(now)` 周期调用 | 能力位（`supports(BotFeature)`）与端点摘要 | 探测状态机（互斥锁） | 探测失败 60s 冷却重试；未就绪/不支持一律 false（保守关闭） |
| `Message` | `InboundMessage` | 调用 sender | 无用户持久状态；仅持全局开关和适配器资源 | 单消息异常不得终止进程 |
| `CommandRegistry` | 文本、`CommandContext` | `optional<CommandResult>` | 无 | 未匹配返回 nullopt；权限失败返回文本结果 |
| `Command` | 调用上下文和注入依赖 | 语义化消息 | 仅通过注入服务修改领域状态 | 业务失败应返回明确消息，不伪装未匹配 |
| `Action` | JSON 参数、`ActionContext` | `ActionResult` | 由具体 Action 修改对应业务状态 | 参数非法或业务失败返回明确结果 |
| `ActionTool` | 模型参数、`ToolContext` | `ToolResult` | 只委托 Action | 不接异常，由工具循环统一处理（§12“工具出错”） |
| `ChatService` | user ID、文本、是否使用上下文 | `ChatReply`（状态 + 她的话 + 图片等出站消息） | 通过 USS 写 history；通过 MemoryService 入队 | 出错时 `text` 为空，状态与种类单独带出，由 `Message` 换成固定句 |
| `UserSessionService` | 用户操作 | 快照、请求 bundle 或结果 | 用户 map、history、会话设置 | 模型未注册返回 nullopt；Store 失败由 Store 降级 |
| `ModelRegistry` | 模型 JSON | `ChatModel` 查找结果（按值） | 模型注册 vector（互斥锁保护） | 文件或 JSON 错误记录日志且保留旧表；某一项的文本字段为 null 或类型不符时按空处理并记 ERROR 指明哪一项的哪个字段（不写值）；reload 在锁外构建新 vector、锁内整体交换，不产生半解析对象 |
| `Dock` | 统一 request + `ChatModel` | 统一 response | 适配器注册表只在构造时建立 | 未知 standard 返回 code=-1 |
| `LLMPort` 适配器 | 统一 DTO | 统一 DTO | 无用户状态 | 网络/供应商错误保留 code 和 error_message；响应里单个字段缺失、为 null 或类型不符按默认值；整份不是 JSON 对象时 `error_message` 写明原因，HTTP 200 也换成本地的 502 |
| `ToolRegistry` | 工具名/schema | Tool 指针或 schema 集合 | 注册期工具集合；对外的工具名与 schema 只给当前可用的（`available()`，2026-11-15 L2.a） | 未知工具与注册了但当前不可用的工具，由工具循环转换为“未知工具”错误文本 |
| 联网搜索 | query、结果上限、Tavily 配置 | 带 source_id、URL、正文片段和可选时间/分数的 JSON | 无持久化副作用 | 参数不合要求返回错误 JSON；HTTP、鉴权、响应结构或大小异常抛 `ToolFailure`，服务返回的原文只进日志 |
| 图片工具 | JSON 参数、`ToolContext`、`ImageAssetStore` | `ToolResult`（模型文本、出站消息、上下文占位符） | 图片文件和图片元数据 | 找不到资源或视觉/生图失败时返回固定的错误文本，供应商原文只进日志 |
| `ConversationStore` | 用户、消息、关键词 | ID、消息列表 | conversations 表 | DB 不可用时不写；读返回空结果或“没读成” |
| `ImageAssetStore` | 用户、URL/Base64、来源、对话消息 ID | `ImageAsset` 或图片 Base64 | image_assets 表和本地图片文件 | 下载、解码或文件写入失败返回空结果 |
| `MemoryService` | 已完成对话轮次、召回请求 | pending job 或召回文本 | pending、正在提取的那一批、memory 表 | 提取失败不影响当前聊天；首选模型没成按顺序换下一个，都没成这次的请求原样存进学习积压、之后重发（ADR-037） |
| `QueuedMessageSender` | target + `OutboundMessage`（+ 可选 `correlation_id`） | `OutboundDelivery` 入队 | `OutboundMessageQueue` | 不负责协议编码、重试和 socket 生命周期；`correlation_id` 非空的投递由传输层索要回执（R0.2） |
| `DeliveryReceiptRegistry` | 带 `correlation_id` 的投递、OneBot 响应帧 | `DeliveryReceipt`（sent / failed / unknown + 真实 `message_id`）经 `DeliveryReceiptSink` 扇出 | echo→correlation 未决表（互斥锁；echo 从 2^40 起与 API 通道分段） | 60s 超时与断连按 unknown 兑现，绝不伪造 sent；HTTP 模式不经本表，发送线程按响应体直接回报 |
| `OneBotMessageEncoder` | `OutboundDelivery` | `OneBotAction` | 无 | 非数字 OneBot 目标 ID 抛出参数异常 |
| `ReminderService` | 用户、内容、触发时间、重复规则 | 编号、提醒列表或到期事件批次 | reminders 表 + 内存到期队列 | 非法/过去时间、超上限、跨用户取消全部拒绝 |

### 3.8 架构决策记录

解释当前结构的架构决策（ADR）一条一个文件，放在 [docs/adr/](adr/README.md)；每条写明决策、原因与代价。下表只是索引。未来推翻任一项时新增一条 ADR，并把被取代的那条标为“已被取代”，不改写它的正文。

| ID | 决策 |
| --- | --- |
| [ADR-001](adr/ADR-001.md) | 命令采用 Command Pattern |
| [ADR-002](adr/ADR-002.md) | 依赖由组合根构造注入 |
| [ADR-003](adr/ADR-003.md) | 出站使用 `MessageSenderPort` |
| [ADR-004](adr/ADR-004.md) | 模型通过 `LLMPort + Dock` |
| [ADR-005](adr/ADR-005.md) | 命令分发保留在 QQ 适配层 |
| [ADR-006](adr/ADR-006.md) | 会话内存为读主源，SQLite write-through |
| [ADR-007](adr/ADR-007.md) | 工具回合不持久化 |
| [ADR-008](adr/ADR-008.md) | 召回先使用 LIKE |
| [ADR-009](adr/ADR-009.md) | 长期记忆异步提取 |
| [ADR-010](adr/ADR-010.md) | reset/undo 使用 epoch 取消旧提取 |
| [ADR-011](adr/ADR-011.md) | 暂缓 MessagePort 和 StorePort |
| [ADR-012](adr/ADR-012.md) | `KeyedTaskScheduler` 替代每消息线程 |
| [ADR-013](adr/ADR-013.md) | 图片历史保存资源占位符，按需通过工具回取 |
| [ADR-014](adr/ADR-014.md) | Command 与 Tool 通过 Action 共享业务能力 |
| [ADR-015](adr/ADR-015.md) | Schema DTO、Bootstrap 映射和模块 Options 三段隔离 |
| [ADR-016](adr/ADR-016.md) | 每次迭代最小架构侵入 |
| [ADR-017](adr/ADR-017.md) | 决策层分层与影子生效纪律 |
| [ADR-019](adr/ADR-019.md) | 群聊上下文与资产边界 |
| [ADR-020](adr/ADR-020.md) | 群聊视觉感知分层（瞥视/细看） |
| [ADR-022](adr/ADR-022.md) | 机制复用（模板化） |
| [ADR-023](adr/ADR-023.md) | 配置实时生效：活值、规则表、稳定外壳 |
| [ADR-024](adr/ADR-024.md) | 群内在场账本：发言份额、两条路径共用的离场、内容与送达分离 |
| [ADR-025](adr/ADR-025.md) | 语音由她决定 |
| [ADR-026](adr/ADR-026.md) | 经历层 E0：事实卡与回复关系 |
| [ADR-027](adr/ADR-027.md) | 经历层 E1：先定、再说、后核 |
| [ADR-028](adr/ADR-028.md) | 经历层 E2：账本、当场察觉与教导 |
| [ADR-029](adr/ADR-029.md) | 经历层取用：认识进判定与表达 |
| [ADR-030](adr/ADR-030.md) | 经历层 E3：回想 |
| [ADR-031](adr/ADR-031.md) | 去闸：入场、出场由她定 |
| [ADR-032](adr/ADR-032.md) | 人物卡：确定性加载的对方卡片 |
| [ADR-033](adr/ADR-033.md) | 回想按积压调度 |
| [ADR-034](adr/ADR-034.md) | 认识永久保存：不随时间遗忘 |
| [ADR-035](adr/ADR-035.md) | 行为模板化：新认识一律是全局的“当…时，我…” |
| [ADR-036](adr/ADR-036.md) | 群卡：关于一个群的事实，事实分个人、群、公认三层 |
| [ADR-037](adr/ADR-037.md) | 学习的兜底：按顺序换模型，都没成时原样存进积压 |
| [ADR-038](adr/ADR-038.md) | 写入质量：写之前先查、别名只增不减、群卡项名跨群统一 |
| [ADR-039](adr/ADR-039.md) | 可追溯与召回测试题：每次回应记下拿到了哪些条目，召回有固定的测试题 |
| [ADR-040](adr/ADR-040.md) | 纠错闭环：回想检验当时用着的认识，不成立的由她收窄、改写或放下 |
| [ADR-041](adr/ADR-041.md) | 整理：把说同一件事的认识合成一条，旧的挂场景的做法改写成全局模板 |
| [ADR-042](adr/ADR-042.md) | 评测期：冻结回想对账本的写入，并留出只带教导的对照组 |
| [ADR-043](adr/ADR-043.md) | 主动消息出口与健康汇总器：所有“主动找管理员”的地基 |
| [ADR-044](adr/ADR-044.md) | 学说话：群卡记这个群的说话形态，说话方式（kind=style）记可以带走的具体写法；有多人证据才记、按现场信号带 |
| [ADR-045](adr/ADR-045.md) | 模块分层与包含方向由依赖检查机检 |
| [ADR-046](adr/ADR-046.md) | 核心入站契约（草案）：平台无关的事件类型，由边缘分两段翻译 |
| [ADR-047](adr/ADR-047.md) | 模型用量在统一出口上报：按天累加，另按次留 14 天带会话标识的明细 |
| [ADR-048](adr/ADR-048.md) | 一次回复的边界由调用方填好，历史、人格、说话人各取各的 |
| [ADR-049](adr/ADR-049.md) | 长期记忆记下来自哪个会话，召回够得着哪些由调用方定 |
| [ADR-050](adr/ADR-050.md) | 群里被 @ 用群自己的边界，私聊的内容只有她自己去翻才看得到 |
| [ADR-051](adr/ADR-051.md) | 平台像插头一样接到核心上，核心只认 `Platform` 接口；第一个插头是命令行 |
| [ADR-052](adr/ADR-052.md) | 别人在群里打听一个人，她只拿得到这个人愿意让别人知道的 |
| [ADR-053](adr/ADR-053.md) | 撤回只带走被撤回的轮次，同一批里的其余轮次重新提取 |
| [ADR-054](adr/ADR-054.md) | 一项事实只有一个身份；说得更晚的算现在的，忘掉的不会被旧话写回来 |
| [ADR-055](adr/ADR-055.md) | 定时线程不等模型，要等的交给有上限的执行器 |
| [ADR-056](adr/ADR-056.md) | 群聊的上下文只往后接，写过的不再成立时才重开 |
| [ADR-057](adr/ADR-057.md) | 表结构按模块记版本，打开时在事务里逐步升级 |

ADR-018、ADR-021 两个编号预留给尚未实施的规划，没有正文。

### 3.9 主动消息与自检（ADR-043）

所有“主动找管理员”的消息走同一个出口，由出口决定发不发、何时发、怎么合并、记下发了什么；各自检来源只把“这次成功还是失败”报给汇总器，由汇总器按来源自己的敏感度档案判断何时报警、何时报恢复。两者都是通用机制，具体来源只出现在组合根的注册处：出口注册 `OutreachSource`（`health`、`friend_request`、`daily_greeting`），汇总器注册 `HealthProfile`（`model`、`config`、`outbound`）。

- **出口**（`src/Outreach/`）：`post(OutreachNotice)` 可从任意线程入队（队列 64，满了丢最旧，每条带入队序号）；`flush(now)` 由轮询线程每轮调用，依次做按 (来源, 主题) 的冷却去重（表每次清理过期条目、条目上限 256）、全局每小时上限（6 条，只约束声明为计入上限的来源）、把同一轮可合并的 System 消息合成一条（落在它最早那条消息的位置上），System 消息当场经 `MessageSenderPort` 私聊发出；Persona 消息的渲染（注入的 `std::function<std::string(const OutreachRenderRequest &)>`，出口不认识 `ChatService`）与随后的发送交给注入的 `RenderExecutor`，`flush` 不等它，报警不会排在模型后面（ADR-055）。超出每小时上限的消息**不丢弃**：按入队序号排序后留在队列最前面，下一个名额出现时按原投递顺序再发；Persona 先占名额与冷却再交出去渲染，渲染失败且无兜底时、或执行器收不下时都退还，后一种消息留在队列里下一轮再试。每条带唯一 `correlation_id`（`outreach-<启动时刻秒>-<序号>`，跨进程不撞号），并在 50 条的环形缓冲里留一条 `OutreachRecord`（口吻、实际发出的文字、时刻、送达状态、消息 ID 原样、全部出处 `origins`；不设单值 sourceId/topic，避免只看第一条）；出口实现 `DeliveryReceiptSink`，按 `correlation_id` 回填状态与消息 ID，陌生的键忽略。
- **汇总器**（`src/Health/`）：`report(HealthSignal)` 线程安全、摊还 O(1)，按 `(来源, 对象)` 维护滑动窗口（每对象样本上限 256）；`collect(now)` 返回本轮新的报警/恢复事件，`format(event)` 写成带【自检】前缀的中文消息。失败分两档：`NeedsAttention`（要人处理）与 `Transient`（可能自己恢复），阈值（窗口、次数、比例、持续时间、恢复所需连续成功数与安静期、短中断阈值、同类冷却及其翻倍上限）全部来自注册的档案，核心不写死任何来源的数值。**两档各有独立状态**：连续成功、最近一次失败、本轮故障的首次失败（持续故障期间保持这次故障真正的开始时刻、跨窗口累计，只在窗口内已无本类失败或恢复之后清空；持续时长与“首次失败”都按它算，不依赖可能被挤出的样本，缺失时兜底成“现在”）、是否在报警、冷却与翻倍计数都分开；另一类失败不打断这一类的恢复，两类都在报警时各自报恢复（消息写明是哪一类）。恢复要求这一类连续成功 **且** 距这一类最近一次失败已过安静期；恢复不重置这一类的冷却，只有报出这一类的恢复消息才把翻倍计数归零。跟踪对象上限 64，超出时优先淘汰未在报警中的对象。detail 截断到 200 字并抹掉 `sk-` 开头、`Bearer` 后与 ≥32 位字母数字的疑似密钥。
- **端口**：`Port/HealthReporter.h` 定义 `HealthReporter`、`HealthSignal`、`HealthSeverity` 与空对象 `NullHealthReporter`；`Dock`、回执适配器与配置自检只包含这个端口，`HealthAggregator` 实现它。
- **接线**：`Dock` 每次模型调用结束上报（-1、401/402/403/404 为 `NeedsAttention`，其余失败为 `Transient`，用户取消与调用方自设短超时的到点掐断不上报）；`ReceiptHealthSink` 把回执的 sent/failed 上报（unknown 不算失败）；`ConfigReferenceHealth` 每 5 分钟（启动后立刻一次）对照注册表，只报失败键与“上一轮失败、这一轮好了”的键。轮询线程每轮调 `health_alert_pump::pumpHealthAlerts`（内部 `collect` → `post`）再 `outbox.flush`，不新开线程。好友申请与每日早安也走这个出口（去重与渲染都由出口负责）。各边缘导出自己的 sourceId 常量，组合根只引用常量。
- **与平台无关**：出口与汇总器只认端口里的平台无关类型——收件人是 `RecipientFn` 返回的 `std::optional<OutboundTarget>`（地址一律字符串，`nullopt` = 没有收件人），记录里的平台消息 ID 只存字符串原样。哪个平台的什么 ID 算“管理员”、怎么翻译成地址，由组合根决定（`bot.manager_id` 为 0 → `nullopt`，否则 `DirectMessageTarget{...}`）；换平台只改这一处翻译。
- **定位**（2026-12-12）：模型端点带 `source`（注册表那一项 / `models.*` 配置路径），上报对象是“模型名，来源”，`HealthSignal.hint` 带上报方给的处理建议；模型的档案打开 `suppressTransientWhileAttention`，同一端点已有“需要处理”报警时不另报“临时故障”；对象闲置 24 小时（`staleSubjectSeconds`）清掉，仍在报警的发一条“不再跟踪”；出口交出每条消息记一行 WARNING，正文只在来源声明 `logText` 时按行写入（目前只有自检提醒）。见 ADR-043 第五节。
- **开关**：`alerts.enabled`（默认 true，热重载即生效）关掉时 `pumpHealthAlerts` 不调用 `collect`——汇总器只累积样本、不推进报警/恢复状态与冷却，重新打开后照常判定（坏掉的问题会补报）。管理员为 0 时出口丢弃整批，只记一次 INFO。自检只能发现模型调用失败、配置引用失效与部分出站失败；与协议端整体断开时自检消息本身也发不出去，回执为 unknown 不上报。

## 4. 启动和生命周期

### 4.1 启动流程

程序注册 `SIGINT` 和 `SIGTERM` 处理器。信号处理器只写入 `volatile std::sig_atomic_t receivedSignal`，主循环发现该标志后设置共享的 `std::atomic<bool> running=false`。

`ConfigLoader` 在组合根最前面加载配置；只有 `ConfigLoadResult::canStart()` 为 true 才继续启动。`init()` 输出程序版本和配置 `schema_version`，二者是独立概念。

启动时会创建或打开：

- `.config.json`：必须存在且必须是合法 JSON，否则进程退出；
- `ModelsName.json`：模型注册失败时记录错误，后续模型请求可能无法执行；
- SQLite 各模块的表：不存在时自动建，结构旧了自动升级（§10.5）；
- `logs/` 和当日日志文件：由日志单例初始化；
- 帮助文本等运行时资源：路径由配置提供；默认人格固定读取工作目录 `source/soul.md`，不提供配置项，每次请求现读，也可在面板“默认人格”页编辑；同目录的部署者事实 `source/facts.md` 是可选文件，启动时不读，`affect.enabled` 为真时群聊每次用到才现读（ADR-026）。

### 4.2 线程构成

| 线程 | 责任 | 停止方式 |
| --- | --- | --- |
| 主线程 | 轮询 `InboundMessageQueue`、提交消息任务、监测退出信号 | 设置 `running=false` |
| 消息执行器 Worker | 按 `user_id` 串行执行长度检查、过滤、命令和模型处理 | `running=false` 先取消活动模型/语音 HTTP 请求；`KeyedTaskScheduler::shutdown()` 拒绝新任务、丢弃尚未开始的任务并等待活动任务退出 |
| 定时任务线程 | `utils/TimerLoop` 每 3 秒按登记的顺序跑一遍各步，只判断到点没有，不等模型（ADR-055）：把到期提醒交给渲染执行器、把每日早安投进主动消息出口，驱动能力协商探测（`CapabilityBroker`，成功后缓存不再探测）与观察通道小时汇总日志（`PerceptionChannel::logHourlySummary`）；每 5 分钟（启动后立刻一次）做一次配置引用自检；每轮末尾 `HealthAggregator::collect` → 投进出口 → `OutreachOutbox::flush`，不经模型的主动消息在这条线程上发出（ADR-043）。会等网络的只有能力探测与群列表刷新，各至多 5 秒，失败后冷却 60 秒 | `running=false` 后退出；正在等协议端答复的由 `WebSocketApiChannel::close()`（HTTP 模式由 curl 取消）立即放开 |
| 渲染执行器 | 第二个 `KeyedTaskScheduler`，平时 1 条线程、至多 4 条，至多 64 件：用她的口吻写到期提醒（按收件人分 lane）与早安并投递，每次模型请求至多 60 秒 | 定时线程退出后 `shutdown()`；进行中的请求随 `running=false` 取消，没送出去的提醒留在“发送中”，下次启动补发 |
| 活动通信线程 | 按 `communication.active_transport` 运行服务器模式 WS、客户端模式 WS 或 HTTP 组合模式；WS 模式下每秒清扫未兑现的业务投递回执（R0.2，60s 未兑现记 unknown）；服务器模式每次连接前短暂开一个域名解析线程，停止时不等它（系统的解析函数没法中断，#40） | `running=false`，取消 socket/curl 并 join；HTTP 模式内部含 API sender 子线程 |
| 配置面板线程 | `webui.enabled` 时运行嵌入式 HTTP 服务器（cpp-httplib），提供配置读写接口 | 看门狗观察到 `running=false` 后调用 `Server::stop()` 使 `listen()` 返回，主清理流程 join |
| 群聊瞥视线程（R1.1） | 观察通道启动时开着（群内容库已建）且组合根设置了视觉 seam 时由 `GlanceService::start()` 启动（2026-11-15 L2.b 起与 `glance.enabled` 无关，视觉 seam 无条件设置；`glance.enabled` 与视觉就绪在每张图入队时判断）：消费观察路径入队的群图片，按每群每分钟预算与字节去重调用视觉模型，把一行描述写回群缓冲占位符 | `GlanceService::shutdown()`：丢弃 pending（不写标记），进行中的视觉 HTTP 随 `running=false` 取消，返回后不写回 |
| 长期记忆线程 | 记忆库可用即启动（2026-11-15 L2.b 起与 `memory.enabled` 无关，开关在入队与召回处读，关掉后已入队的批次照常提取完）；选择已达到批量或空闲阈值的用户批次并提取记忆 | `MemoryService::shutdown()` |
| 回想线程（经历层 E3，ADR-030） | 组合根在启动 `pollingThread` 之前调 `ReflectionService::start()`，始终存在（`affect.enabled` 在每次到期判断与回想开头读）：从按群去重的队列里一次取一个群，装配材料、调用模型、写反馈与账本；`pollingThread` 只做节流后的到期判断与入队 | `ReflectionService::shutdown()`：丢弃队列、置停止标志并 join；进行中的模型调用随 `running=false` 取消，这次回想不写反馈与认识 |
| 日志线程 | 消费日志队列、写文件 | `Log::shutdown()` |

### 4.3 退出顺序

当前实现的顺序是：

1. 设置 `running=false`，阻止新任务继续进入主循环；关闭 `WebSocketApiChannel`，正在等协议端答复的线程立即返回；
2. 关闭消息执行器并等待已提交任务完成；
3. 关闭群聊瞥视服务（R1.1），丢弃尚未处理的瞥视任务（不写"未看"标记）并等待 worker；
4. 关闭长期记忆服务，丢弃尚未处理的 pending batch 并等待 worker；
5. 关闭回想服务（ADR-030），丢弃排队的群并等待回想线程；
6. 等待定时任务线程；
7. 关闭渲染执行器，丢弃没轮到的任务并等待进行中的（对应的提醒留在“发送中”，下次启动补发）；
8. 等待唯一活动通信线程；
9. 等待配置面板线程（仅 `webui.enabled` 时存在）；
10. 调用日志单例的 `shutdown()`，刷新并关闭日志线程。

消息执行器必须先于长期记忆服务与群聊瞥视服务退出，因为活动聊天任务可能在完成回复后调用 `MemoryService::enqueueTurn()`，观察路径会调用 `GlanceService::enqueue()`。`Dock` 内的 OpenAI、Anthropic 适配器和 `Voice` 都观察同一个进程 `running` 状态；外部请求使用 300 秒连接超时、300 秒单次请求超时和 libcurl progress callback，收到停止信号后主动返回 `CURLE_ABORTED_BY_CALLBACK`。取消状态会继续传递到模型响应、图像工具和 ChatService，停止路径不会解析空响应或继续工具调用。SQLite 对象由栈对象析构顺序最终释放，日志在所有主要线程完成后再关闭。

回想服务在定时任务线程之前收：它的 `pump` 由 `pollingThread` 调用，`shutdown` 之后的 `pump` 是空操作。进行中的回想模型调用同样随 `running=false` 取消，返回空后按“模型没返回”处理：不写反馈与认识，游标不动，只在进度里记下退避截止。

第一次收到 `SIGINT` 或 `SIGTERM` 时执行上述正常清理。若清理完成前再次收到退出信号，signal handler 直接调用 `std::_Exit(128 + signal)` 强制终止进程，不再等待 Worker、外部请求、SQLite 析构或日志刷新。该路径只用于用户明确连续中断的场景，允许牺牲未完成写入以保证进程立即结束。

## 5. 入站消息处理

展示层术语（2026-10-19）：`forward_websocket` 在面板与日志中显示为“服务器模式”（协议端作服务器、Klein 主动连出），`reverse_websocket` 显示为“客户端模式”（协议端作客户端、主动连入 Klein）；配置值、`/api/botinfo` 的 `transport` 字段与代码类型名保持不变。

### 5.1 服务器模式 WebSocket（forward_websocket）

`MyWebSocket::connectWebSocket` 使用 `ForwardWebSocketConfig` 连接协议端的 Universal 路径。Token 非空时升级请求携带 `Authorization: Bearer <token>`。连接建立后由 `OneBotWebSocketSession` 同时维持一个异步 read 和最多一个异步 write：事件经 `OneBotEventDecoder` 入队，API 响应被识别并忽略，出站投递经 `OneBotMessageEncoder` 写回同一连接。

解析域名、连接、握手都有时限（各 10 秒，连接按每个地址算），并随时响应停止信号。连接异常时记录带目标地址（`host:port/path`）的错误并等待 5 秒重连；停止时直接关闭 socket、不再推进 io_context，不会阻塞退出。两种 WebSocket 模式都用 Beast 自带的 `stream_base::timeout` 判活：对端安静 45 秒时发 ping，90 秒没有任何数据就当断开。三种传输共用 `TransportRetry` 的等待与日志限频：同一原因每 10 分钟记一次，恢复时记一条。时限都在 `TransportTiming` 里，是代码默认值，不是配置键（#40）。地址必须进日志：`Connection refused` 等系统错误原文不含本程序配置的端点，只看原文无法定位是哪套配置。

### 5.2 客户端模式 WebSocket（reverse_websocket）

`MyReverseWebSocket` 绑定配置中的地址、端口和路径，监听一个 Universal 连接。TCP 建立后先读取 Upgrade 请求（代码默认 10 秒内读不完就断开这个连接、继续接下一个；不是配置键）；路径不匹配返回 `404`，Bearer Token 不匹配返回 `401`。升级成功后复用与服务器模式相同的 `OneBotWebSocketSession`，在同一连接收事件和发动作。监听器在传输线程存活期间常驻：拒绝握手、握手前出错或会话断开都只结束这一个连接，随即接受下一个；只有监听本身（bind/listen/accept）失败才在 10 秒后重建。

监听失败时日志必须包含 `bind:port`；`Address already in use` 单独识别并提示“协议端的服务器模式是否也使用了同一地址”，随后仍按 10 秒节奏重试。`ConfigLoader` 在加载期还会扫描全部 transport 档案：服务器模式目标与客户端模式监听地址重合（回环别名、通配地址按重叠处理）时发 Warning，但只告警不阻断启动——非活动档案不参与监听，用户可能保留多套档案按需切换。

客户端模式当前按单个 socket 处理，未设计多客户端广播或连接池。

### 5.3 HTTP 通信

`OneBotHttpTransport` 是一套完整模式：API sender 消费 `OutboundMessageQueue`，把 `OneBotAction::action` 拼入 URL、以 `params` 作为 JSON POST 请求体，并通过 `api.access_token` 发送 Bearer Header。事件服务只接受配置路径上的 `POST application/json`，使用 `events.secret` 校验 `X-Signature: sha1=HMAC-SHA1(secret, raw_body)`，随后执行请求体上限、读取超时和事件解码，成功返回 `204`。签名使用恒定时间比较，日志不输出 Secret 或签名原文。旧 `events.access_token` 继续兼容 Bearer，同时作为缺省签名 Secret，便于旧配置迁移。HTTPS API 使用 libcurl 默认的证书和主机名校验；事件服务初版为 HTTP，公网 TLS 由反向代理终止。事件服务异常日志同样携带监听的 `bind:port`，端口被占用时单独给出明确提示；监听失败或 accept 出错后等 10 秒重建，直到成功或停止。多条连接同时读、按连上的先后处理（后到的最多为先到的等 1 秒），一个不发数据的连接不会挡住别的事件；单个请求出错只影响它自己（#40）。

### 5.4 队列模型

入站和出站使用不同所有权模型：

- `InboundMessageQueue` 由 `main` 持有，保存协议适配器产生的 `InboundMessage`；
- `OutboundMessageQueue` 由 `main` 持有，保存协议无关的 `OutboundDelivery{target, OutboundMessage}`；
- `communication.active_transport` 保证只有一个活动传输消费出站队列；OneBot 编码发生在传输边缘，因此队列不绑定 OneBot、WebSocket 或 HTTP。

两类传输队列都使用 mutex 保护，`tryPop` 在同一把锁中完成“判断为空、移动队首、弹出”。`InboundMessageQueue` 和 `OutboundMessageQueue` 本身仍不持久化、无确认语义；入站消息取出后会进入有界 `KeyedTaskScheduler`，但出站发送失败仍会丢失当前投递。

**入站连发合并（R2.2，2026-11-08，私聊范围）**：主线程 `tryPop` 之后、提交执行器之前经 `Application/InboundCoalescer`。私聊纯文本（非 `#` 命令、无图片/附件/表情段）进该用户的连发桶，自最后一条起静默 1.5s、满 5 条或自首条起 10s 时整桶放行；命令、图片、群聊、notice/request 直通，直通前先放行同一用户已攒的桶，以保证顺序。一个 Burst 是该用户 lane 上的一个任务，任务内逐条处理、逐条回复（N 进 N 出）；每条请求尾部带 `burstFollowUpNote` 的事实性注记（后面还有哪几条、原文、会各自单独回复）。**项目规则（2026-11-08，铁律）**：合并只改时机，不改回复条数。N 条入站 → N 次回复，顺序与对应关系由代码保证；绝不拼接成一条让模型一次回完；给模型的只是事实性注记（后面还有哪几条、原文、会各自单独回复），不写"必须怎么答"的规则。常量为内部常量，不做配置项；不新增线程；退出时桶内剩余消息只记日志、不提交。

### 5.5 工作线程和长度检查

主线程每 100ms 轮询入站队列，取出 `InboundMessage` 后按 `user_id` 提交给 `KeyedTaskScheduler`。同一用户的任务保持顺序，不同用户可并行。Worker 执行：

1. 用协议适配器记录的 `payload_size_bytes` 与 `MODEL_SIGLE_TOKEN_MAX * 3` 做粗略字节长度检查；
3. 超长群消息若未 @ 机器人直接丢弃，其他超长消息发送错误提示；
4. 调用 `Message::messageFilter`；过滤失败（非 @ 群消息等）先交给观察通道 `PerceptionChannel::observe` 再返回，过滤通过则在处理前交给它（白名单外/功能关闭时内部 no-op，见 §10.8）；
5. 通过 `Message::handleMessage` 处理。

这个长度检查不是 tokenizer 算法。`3` 只是针对 UTF-8 中文字节数的保守放宽，不能等价于模型 token 数。超长消息分支不经观察通道（超长内容多为刷屏，计入热度反而失真）。

### 5.6 普通聊天精确时序

```mermaid
sequenceDiagram
    participant WS as WebSocket线程
    participant Q as InboundMessageQueue
    participant Main as main线程
    participant Pool as KeyedTaskScheduler
    participant Msg as Message
    participant Session as UserSessionService
    participant Store as ConversationStore
    participant Chat as ChatService
    participant Dock as Dock/LLMPort
    participant Mem as MemoryService
    participant Sender as QueuedMessageSender
    participant OutQ as OutboundMessageQueue

    WS->>Q: push(raw JSON)
    Main->>Q: original_try_pop()
    Main->>Pool: submit(user_id, task)
    Pool->>Msg: handleMessage(InboundMessage)
    Msg->>Chat: reply(scope, text, …)
    alt 使用上下文
        Chat->>Session: appendMessage(user)
        Session->>Store: INSERT user
    end
    Chat->>Session: buildChatRequest()
    Session-->>Chat: ChatCallBundle快照
    Note over Session,Chat: USS锁在返回前释放
    Chat->>Dock: RequestChat(bundle)
    Dock-->>Chat: ChatResponse
    alt 工具调用
        Chat->>Chat: 临时history追加tool rounds
        Chat->>Dock: 再次RequestChat
        Dock-->>Chat: 最终ChatResponse
    end
    alt 使用上下文且最终成功
        Chat->>Session: appendMessage(assistant)
        Session->>Store: INSERT assistant
        Chat->>Mem: enqueueTurn(source IDs)
    end
    Chat-->>Msg: final text
    Msg->>Sender: send_private/send_group
    Sender->>OutQ: push(OutboundDelivery)
```

关键时序约束：

- 用户消息在模型调用前落盘，因此模型失败时可能留下没有 assistant 的 user 消息；这是当前实现事实；
- `buildChatRequest` 返回值包含模型配置和 history 的值拷贝，外部 HTTP 期间不持有 USS mutex；
- 工具回合只修改局部 `bundle.request.history`；
- 只有最终成功且非空的 assistant 文本会 append；
- 长期记忆必须拿到 user/assistant 两个 SQLite ID 后才入队；数据库降级时 ID 可能为 0，证据回溯能力随之下降；
- sender 入队成功不代表协议端已经发送成功；业务投递当前无对账，API 调用（`OneBotApiChannel`，v2.4.1 起）有 echo 关联，见 `docs/tech-max/05-网络与OneBot传输层.md` §9。

### 5.7 命令路径精确时序

```text
InboundMessage
  → Message.classify() == Chat
  → CommandRegistry.execute(plain_text, context)
      → 顺序遍历 canHandle
      → 如 requiresAdmin 则集中校验
      → Command.execute
      → CommandResult{OutboundMessage}
  → Message.dispatch
  → QueuedMessageSender
  → OutboundMessageQueue
```

命令匹配与参数提取统一使用 `plain_text`（text 段拼接后由解码器去首尾空白，无 CQ 码）。历史上用 `raw_message` 匹配时，群聊 @ 机器人会使 raw 带 `[CQ:at,…]` 前缀，全等命令在群聊永远无法命中；统一到去空白 `plain_text` 后群聊与私聊行为一致。`raw_message` 保留为诊断/日志用途，不再参与匹配。

### 5.8 异常边界

- 工作任务外层捕获 `std::exception`，避免单条消息使工作线程退出；
- `Message::handleMessage` 自身也捕获业务路径异常，但目前只写 `stderr`，不一定给用户错误回复；
- Tool 执行异常在 ChatService 内被转为 tool 结果；
- HTTP adapter 不应抛出跨越 Dock 的异常，应尽量返回统一错误 DTO；
- 任何 catch 都不能在状态只更新一半后伪装成功，尤其是 reset、append 和 schema migration。

## 6. JSON 解析与消息过滤

`OneBotEventDecoder` 在网络边缘把 OneBot 事件投影为 `InboundMessage`，字段包括用户 ID、群 ID、昵称、群名片、消息类型、post 类型、原始文本、纯文本、图片 URL、@ 名单、消息 ID、时间戳和原始 payload 字节数。

第二段翻译 `OneBotEventTranslator` 把 `InboundMessage` 变成平台无关的 `InboundEvent`（ADR-046，契约草案）。它目前只被测试使用，没有接进运行路径，下文描述的处理都仍基于 `InboundMessage`。

解析 `message` 数组时：

- `type=text` 追加到 `plain_text`；
- `type=image` 记录 `message_data_url`；协议端没给地址时记 `image_url_missing`；
- `type=at` 记入 `mentioned_ids`（数字与字符串两种 ID 形态都接受；`"all"` 是广播不记录）；
- 其他消息段不参与纯文本拼接；业务队列不保留完整协议 JSON，只保留规范化字段和 payload 大小。

**外部文字进入程序时就转成合法 UTF-8，内部只流通合法文本（#23）**。JSON 库遇到不合法的 UTF-8 会抛异常：解析时整条消息作废，序列化时整次请求作废。所以 OneBot 事件与响应、模型与搜索服务的返回、工具结果、命令行输入、人格文件与部署者事实在入口经 `utils::toValidUtf8`，网页按声明的编码经 `utils::charsetToUtf8` 转码（都在 `utils/Encoding`）；坏字节换成 U+FFFD，不丢整条。配置文件例外：不合法就报错，不替人改。截断文字统一用 `utils/TextSplit` 里的函数，切口落在字符边界上。

过滤分为两层：

1. 网络层噪声过滤：阻止明显无关事件进入业务队列；
2. 业务层消息过滤：非 message 事件拒绝；关闭群聊时过滤群消息；群聊开启时要求消息的 at 段中明确出现机器人 QQ 号（v2.4.1 起基于 `mentioned_ids` 结构化判断，替代旧版对 raw_message 的 `CQ:at` 字符串匹配——后者存在"正文包含机器人 QQ 号数字即误触发"的缺陷）；私聊直接允许。

notice/request 事件不再进入 `Message::classify`：`InboundHandler` 按 `post_type` 分流，交给 `EventRouter`（`src/Application/`）按路由键分发给已注册的 handler，无订阅者的事件静默丢弃（v2.4.1 起）。当前注册的唯一被动事件 handler 是 `FriendRequestNotifier`（`src/Event/`，worker 内执行）：好友申请 → 附 `get_stranger_info` 昵称（失败省略）后交给主动消息出口（topic = flag，1 小时冷却在出口的来源声明里，见 §3.9），绝不代为处理。进群欢迎与戳一戳回应 handler 曾随 T6 落地，因部署模型对事件场景持续输出退化应答（"我在/收到"类，四轮 prompt 迭代无效）于 2026-09-10 撤下，相关事件现无订阅者、静默丢弃；重做需先解决模型侧问题。已沉淀的教训：对事件场景的模型生成 prompt 应使用纯自然叙事（元词汇和方括号标记会被模型当成需要应答的对话），人格装配宜用管理员会话。以前没有聊过的人在私聊里说第一句话时，Message 经 `reply` 的情境注记参数在 system prompt 注入一句事实（“你和对方以前没有聊过，这是第一次”），怎么开口由她自己定；部署者不算。图片消息不会再绕过聊天上下文进入独立终点，而是先保存为图片资源，再以 `[image asset_id=...]` 占位符交给聊天模型；模型需要实际查看时调用 `inspect_image`。

## 7. 意图路由和消息输出

### 7.1 意图分类

分类规则按顺序执行：

1. `post_type != message`：系统事件；
2. 其余消息：普通聊天；如果包含图片 URL，先由 `ImageAssetStore` 下载并登记资源，再将占位符追加到本轮文本。没取到时写明“[图片，没取到内容]”，不当成对方什么都没发。

一条消息怎么写给模型只有一份规则：`Application/InboundDescription`（#29）。对话路径（`describeForReply`）与群缓冲（`describeForGroupBuffer`）共用；没有文字时，群里写“对方@了你”，私聊写“对方没有发文字，发来的是……”。

文本消息会先经过命令注册表。命令匹配成功后不再进入模型聊天。

### 7.2 命令系统

命令实现 `Command` 接口：

- `canHandle(message)` 判断命令是否匹配；
- `execute(CommandContext)` 执行行为；
- `requiresAdmin()` 声明是否需要管理员；
- `help()` 返回帮助描述。

`CommandRegistry` 按注册顺序线性查找第一个匹配项，并在执行前校验管理员 QQ。当前注册命令包括：

当前模型查询、语音开关和管理员控制已经迁移到 Action：Command 只把明确命令转换为 JSON 参数，再调用对应 Action。其他旧命令尚未迁移，继续保留原实现。该迁移是渐进式的，不要求一次性重写全部 Command。

| 命令 | 行为 |
| --- | --- |
| `#帮助` / `help` | 读取帮助资源并返回 |
| `#模型列表` | 列出模型注册文件中的模型名称 |
| `#查询当前模型` | 查询用户当前模型 |
| `#切换模型:<name>` | 校验模型存在后切换用户模型 |
| `#设置人格:<text>` | 设置用户 system prompt，落库 `user_persona` |
| `#人格还原` | 清除持久化人格，跟随 `source/soul.md` 默认；同时按轻重置语义清空上下文窗口 |
| `#重置对话` | 轻重置：清空内存上下文窗口并持久化起点，SQLite 历史、长期记忆和图片保留 |
| `#重置上下文` | 彻底重置：清空内存、SQLite 对话、长期记忆和图片资源 |
| `#删除上条对话` / `#rewind` / `#undo` | 删除最后一轮上下文和关联记忆 |
| `#生成图片` / `#图片生成` | 调用图像模型 |
| `#搜歌:<name>` | 调用网易云搜索并返回音乐消息 |
| 管理员命令 | 配置刷新、全局语音、服务器网络信息 |

命令系统使用 `std::variant<OutboundMessage>` 返回语义消息，业务层不拼 CQ 码，也不依赖协议字符串。

### 7.3 出站消息

当前语义消息类型：

- `TextMessage`：普通文本；
- `ImageMessage`：Base64、URL 或本地路径；
- `MusicMessage`：当前固定网易云平台和歌曲 ID；
- `VoiceMessage`：本地音频路径。

`QueuedMessageSender` 只把协议无关的投递写入 `OutboundMessageQueue`：target（私聊/群聊）+ `OutboundMessage`（内容）+ 可选 `ReplyContext`（回应元数据：引用消息 ID 与 @ 对象——群聊中被 @ 的消息，本轮第一条出站引用+@ 发起人；同一轮后续分条/多消息不再重复引用，固定行为无配置）。当前活动 OneBot 传输出队后调用 `OneBotMessageEncoder` 构造消息段数组（`reply`/`at` 段在最前，随后内容段）和：

```json
{"action":"send_private_msg|send_group_msg","params":{...}}
```

语义投递不直接包含 socket payload。协议编码和 JSON 序列化发生在传输边缘，因此后续 Milky、Satori 或 HTTP 传输无需反向解析队列字符串。`dispatchText` 把一次回复整段作为一条消息发出，私聊与群聊相同：换行和空行原样保留，仅超上限（群聊 5000、私聊 4096）时按 UTF-8 字符边界硬切兜底。群聊只有第一段携带引用+@，后续段作为普通群消息发送；分段之间等待 500ms。

## 8. 普通聊天服务

### 8.1 有状态聊天

`ChatService::reply` 收一个由 `Message` 填好的 `ConversationScope`（ADR-048），里面分开写明谁在说话（`speaker`）、历史读写谁的（`historyOf`）、人格与模型取谁的（`personaOf`）。现在私聊与群里被 @ 都填说话人自己。它还带两份召回范围（`automaticReach`、`toolReach`，§11.6），现在都不限；以及卡片的两样（`readableCards`、`cardNotes`，§11.8），现在都不填。会话拆分打开后群里被 @ 的填法不同，见本节末尾。它的有状态路径：

1. 将用户原文追加到 `historyOf` 的会话；
2. `UserSessionService::buildChatRequest` 按 `personaOf` 取人格与模型、按 `historyOf` 取裁切后的 history；
   随后把仅请求可见的 `requestContext`（如群聊背景）附到请求副本的最后一条 user 消息尾部；
3. 注入已注册工具 schema；
4. 通过 `Dock::RequestChat` 调用模型；
5. 若模型返回工具调用，执行工具并将 assistant tool call 与 tool result 追加到临时 history；
6. 重新调用模型，最多 5 轮工具循环；
7. 校验 HTTP 状态码和内容；
8. 将 assistant 回复写入 `historyOf` 的内存会话和 SQLite；
9. 将本轮用户原文/助手文本加入 `speaker` 的长期记忆异步队列，带上会话标识作来源（ADR-049）；
10. 回答被截断或被内容过滤拦下时，她的话保持原样，提示的种类放进 `ChatReply::notice`。

群聊背景等临时材料走 `requestContext`：只附在请求副本的最后一条 user 消息尾部，不参与第 1 步落库、第 9 步记忆提取，也不进入自动召回查询（M0 边界，2026-10-25）。模型看到的请求内容与修复前一致，差异只在持久化与召回侧。

群聊 @ 回复在当条消息的 `affect.enabled` 快照为真时带事实卡（ADR-026，经历层 E0）：部署者事实段随 `situationNote` 接在群聊收敛契约之后进 system，现场事实（日期、星期、时刻）并入 `tailNote`，经 `appendContextNote` 以“[系统注]”尾插到本轮最后一条 user 消息（已有连发注记时用换行接在后面）。`affect.enabled` 为假、或组合根没有接部署者事实时，请求与此前逐字相同；私聊不加。

群聊 @ 回复另带三段，都并入同一个 `tailNote`、接在现场事实之后（本轮 user 侧，不进 system）：先是本群的群卡（`memory.enabled` 为真且记忆库可用、卡上有内容时；与 `affect.enabled` 无关，ADR-036，§11.9），再是人物卡的“在场的人”（同一开关；@ 她的人当场建卡，ADR-032，§11.8），最后是“她的认识”（取用，当条消息的 `affect.enabled` 快照为真且接了账本时；现场的人 = 群背景入选的群友 + 触发句发送者，ADR-029，§10.8）；判定器经 `SituationCard` 拿到同样三段。生效期（`affect.enforce=true` 且策略非基线）判定器对 @ 可以选 `no_reply`（ADR-031）：不请求表达模型、不发任何东西，执行记录 `skipped`，这条 @ 不写进她与对方的私聊会话。私聊不取用认识，但对方的卡片作为稳定文本接在 `situationNote` 里进 system（ADR-032）。

**会话拆分打开后群里被 @（ADR-050，临时开关 `kConversationSplitEnabled`，默认关）**：`Message::scopeFor` 填群自己的边界；私聊只有改卡片的工具不同，改别人的卡按同一份规则（ADR-052，§11.8）。

- `historyOf` 为空：第 1、8、9 步都不做，也没有滚动摘要；请求里只有当前这一句，群背景与各段尾注照常附在它上面；
- 人格与模型取管理员的，没配管理员时用默认的；
- 自动召回只带来自群的，召回工具查得到说话人的全部，两处都标明“私聊”“本群”“别的群”“以前的对话”；
- “在场的人”那几行只带别人能知道的称呼与备注，有没带的加一句“（你私下还记过关于 TA 的事）”；`read_person_card` 看得到这一轮在场的人的卡片，说话人自己的给整张，别人的按同一份规则给（ADR-052，§11.8）；
- “在场的人”之后多一行事实：说话人和她私聊过时，最近一次是哪天；
- 群背景经 `GroupContextService::assembleAround` 选：没有检索词时也带必选的那几组，触发那句的正文不重复；没开观察的群没有背景；
- 她真的说出口之后，`Message` 才调 `ChatService::rememberTurn` 送去提取长期记忆，来源是这个群、行号是借来的；
- `#重置对话`、`#重置上下文`、`#删除上条对话`（含别名）在群里不执行，回一句固定的话。
- 只在群里 @ 过她的人第一次来私聊，不算“以前没有聊过”：群里的来往不写进 TA 的会话，改看 TA 有没有人物卡（被 @ 时建的）。长期记忆关着时没有卡片，仍算第一次。

连续上下文（ADR-056）也打开、群有观察、计划没有生效时，群背景、群卡、在场的人与认识不再每次重拼，而是接在这个群的连续上下文后面（`Message/ContinuousAtReply`）；只给这一轮用的（自动召回、附上的图、更早的相关消息、连发注记）另起一条 user 消息，没有就不带。`ChatService::reply` 经 `ReplyExtras::readyHistory` 收下现成的历史，不知道它从哪来。

**她的话与程序的报错分开传（#25）**：`ChatReply::status` 说明这次回复是哪一种，`text` 只放她的话。

- `Spoke`：她说了话。
- `Silent`：没有文字要发，也没有出错（程序正在停止、工具发出的图片等就是答复、结构核对不让发）。
- `Failed`：程序出错，种类在 `failure`（模型没注册、工具轮数用完、模型服务报错）。
- `NoContent`：模型调用成功但没给内容。

后两种不写助手历史、不进长期记忆队列。`Message` 按种类发一句固定的“系统提示”，计划生效与否都一样；这句话走 `sendError`，不记进群缓冲，也不算她应答过。执行记录写 `skipped`、`actual_text` 为空，`deviation_reason` 记 `program_error`（影子期记 `shadow;program_error`），与她的话被说话检查拦下的 `reply_check:system_text` 分开；回想跳过只有这种执行记录的决策。这个标记之前的旧记录分不出来，照旧当经历读。供应商返回的原因只进日志，写之前经 `HealthAggregator::sanitizeDetail` 抹掉疑似密钥并截短。

回答被截断（`length`）或拦下（`content_filter`）时 `status` 仍是 `Spoke`，`notice` 说明是哪一种。`Message` 在她的话发完之后另发一条“系统提示”，同样走 `sendError`，不引用原消息、不记进群缓冲与执行记录。结构核对重说过的，以重说那次的结束原因为准。她没说出话（内容为空、只有空白、`[不回应]`）时不发这条提示。

### 8.2 无状态聊天

`replyInCharacter`（v2.4.1 T6，替代旧硬编码"你是人工助手"的 `replyOneShot`）与普通聊天共用 `UserSessionService::buildChatRequest` 的人格装配（用户人格 / soul 兜底 + 服务契约），但历史只保留本次 prompt 这一条 user 消息、不带工具、不写会话不入长期记忆；system_prompt 追加"自然回应场景"输出约束。每次请求至多等 60 秒（`kInCharacterTimeoutMs`），到点中断。失败返回空串，由调用方决定降级（静默跳过或兜底文案），绝不把错误文案当回复发出。被动事件回应（`src/Event/` 的 handler）与定时任务（早安、提醒转达）使用该路径，避免定时/事件消息污染用户会话。

上下文模式对所有用户开放（2026-09-19 缺陷修正）：每条用户消息都增量写入用户会话（内存镜像 + SQLite 同步落盘），助手回复落库后进入长期记忆提取队列，`ChatService::reply` 不再有单轮分支。此前行为以管理员身份为唯一门槛（v2.4.0 起无开关，`features.accessibility_chat` 已随 `features` 配置段移除、残留键按顶层未知字段仅告警忽略），非管理员始终单轮、不写会话不入长期记忆，定性为缺陷予以移除。“以前没有聊过”的情境注记由 `UserSessionService::hasTalkedBefore` 判定：当前上下文不为空、或 `conversations` 里有这个人的任何一行就算聊过，不看上下文起点，所以重启和 `#重置对话` 都不会把老朋友当成新朋友；库没打开或查询出错时也按聊过算。被动场景（戳一戳、提醒转达等）仍走 `replyInCharacter` 单轮路径，不写会话不入记忆。

## 9. 用户会话和上下文窗口

### 9.1 内存会话

`UserSessionService` 按 QQ 用户保存 `Person`：完整的内存历史、这个人自己设的人格、手动选的模型。人格与模型为空都表示“跟随默认”，在装配请求时才取默认值，所以改了默认人格或默认模型，已经聊过的人下一次请求就跟上。

用户第一次出现时，从 SQLite 加载**上下文起点之后**的历史。逐方法与字段见[卷12](tech-max/12-用户会话与上下文.md)。

### 9.2 当前上下文裁切算法

`buildChatRequest` 只裁发给模型的那一份，内存与 SQLite 里的历史保持完整。先丢掉过了存活时间的消息，再按 token 高低水位裁：超过高水位时，窗口起点一次性前移到低水位，移出的原文由杂务模型合并进滚动摘要（只在内存里，重启即空）。水位与步骤见[卷12 §4](tech-max/12-用户会话与上下文.md#4-buildchatrequesttoken-水位裁切与滚动摘要)。

**裁切必须是跳变式**：两次截断之间历史头部逐字节不变，供应商的前缀缓存才能跨请求命中。改成逐轮滑动的滑窗，长对话的每一轮都会整段未命中。窗口起点也必须记在 `Person` 里，不能每次按“是否超限”重算：历史只增不减，重算会让首次截断之后的每一轮都再截一次。成本估算见[卷12](tech-max/12-用户会话与上下文.md#为什么必须跳变而不是滑窗前缀缓存经济学)。

边界：token 是启发式估算，不是供应商计价；窗口以 user 消息开头，会话镜像里只有 user / assistant 文本，没有工具调用结构。

### 9.3 人格、模型和重置

- `#设置人格` 存库，重启后还在；`#切换模型` 只记在内存里，重启后跟随默认模型；
- `#重置对话`（轻重置）清空当前窗口，把上下文起点前移；历史、长期记忆与图片都留着，旧话题仍可召回；
- `#人格还原` 回到默认人格，并按轻重置清空窗口，免得旧人格口吻的上下文压着新人格；
- `#重置上下文`（彻底重置）是唯一真正删除数据的入口：对话、长期记忆、图片全部删掉，人格与模型保留；
- `#删除上条对话` 撤回最后一轮，连同出自它的记忆与图片。内存镜像始终等于 SQLite 在上下文起点之后的部分，所以它不会越过起点删到旧话题。

三种重置的精确对照见[卷12 §5](tech-max/12-用户会话与上下文.md#5-三种重置删除语义精确对照表)。

## 10. 对话持久化

### 10.1 数据库位置

一个 SQLite 文件，位置由 `storage.conversation_database` 决定，默认在 `source/` 下、点前缀隐藏。各模块各开一条连接、各有自己的锁。它是运行时数据，不提交到 Git，也没有自动备份。全部表的结构、索引与升级见[卷13](tech-max/13-持久化层.md)。

### 10.2 conversations 表

原始对话，一句一行，是审计、删除与召回证据的来源。每行带自己的来源会话 `origin`（ADR-050，空 = 不知道），只给召回判断可不可见、怎么称呼，不影响上下文。写入返回行号并回填到内存镜像，轻重置据此算上下文起点。

### 10.3 context_state 表（上下文起点）

每人至多一行，是轻重置留下的边界：冷启动只加载起点之后的消息，之前的行留着供召回。起点读不出来与没有记录是两回事：当成没有记录会把重置掉的对话读回来，所以这次从空开始，行和起点都不动。

### 10.4 user_persona 表（用户人格）

`#设置人格` 写它，`#人格还原` 删它，`#重置上下文` 不碰它。没设过的人跟随默认人格：`DefaultPersona` 每次请求现读 `source/soul.md`，原文直接作为 system prompt，缺失时用内置的一句兜底；判定器与回想读的是同一个文件。

**服务契约（D13：助手优先、人格其次）**：代码在人格之后固定追加一段契约——专业诉求严谨用工具，闲聊按人格自由表达，由模型按每条消息自己把握，没有模式状态。契约归代码、人格归 soul.md；契约不声称高于人格，也不压人格的声线，嵌入的提示不得盖过 soul.md。

**不做人格编译（D14，2026-09-18 移除）**：曾让模型把 soul.md 压成标签式的提示词，真机证伪后拆掉。标签只有有和无，写不出“偶尔”“有条件”；训练语料里冷门的角色没有现成的行为可激活，会退成通用模板；产物只在内存里，出了问题分不清是文案还是编译的毛病。代价是提示词的质量完全由部署者负责。

### 10.5 并发和一致性

- 追加一句话时，内存与 SQLite 在同一把会话锁里先后写入；数据库不可用时降级为只在内存里。
- 打开库、建表、升级只有一份代码（ADR-057）：每个模块一个版本号，逐步升，每一步是一个事务；一步没成就撤销，那个模块按打不开降级，别的模块照常；库比程序新时不动表、照常用。
- **“没有”和“没读成”分得开**：把没读成当成没有会做错事的读法返回空值，调用方选后果最轻的做法。只有 `KnowledgeLedger` 与 `DecisionStore` 还直接用 SQLite 的接口。
- `#重置上下文` 跨几个库，不在同一个事务里；哪一步没删成，命令会照实说没清干净。

逐项的处理见[卷13 §1](tech-max/13-持久化层.md#1-总览一个数据库文件多个独立连接)与[§6](tech-max/13-持久化层.md#6-并发与一致性模型)。

### 10.6 图片资源存储

图片文件放在 `storage` 配置的图片目录，元数据在 SQLite，按用户隔离。历史里只留 `[image asset_id=…]` 占位符，不写 Base64；模型要看图时用 `inspect_image` 按编号读，要重发时用 `send_image`。资源编号是随机值，不含用户 ID 或时间。格式以文件头为准，响应头只作参考（#42）。三种重置各清哪些图见[卷16 §4](tech-max/16-图片资产系统.md#4-生命周期与三种重置联动卷12-5)。

限制：没有清理孤儿文件的后台任务。

### 10.7 原始历史检索

召回用多个短语的 `LIKE` 取候选，再在 C++ 里去重、按统一的文本相关性排序，不是 FTS 也不是向量检索。长期记忆的来源行号可以取回当时的原话作证据。每一行按自己的来源判断可不可见（§11.6）。算法见[卷13 §4](tech-max/13-持久化层.md#4-searchmany原始历史的检索算法)。

### 10.8 观察通道与内容级群上下文（v2.4.1 T7/T7b）

这一节写边界与原因；流程、表、提示词要点与全部常量见[卷23](tech-max/23-观察通道与话题会话.md)。

**观察什么、听谁的开关。** 观察通道（`src/Perception/`）只看“总开关开着、这个群在监控名单里”的群聊消息，私聊与其他群一律不看。总开关与监控名单是运行时状态，唯一真值在数据库里（`perception_meta`、`monitored_groups`），配置文件没有对应的节；面板改动直接落库、即时生效。监控名单与协议端的群列表缓存分开存，刷新只重写缓存，不会把名单冲掉（#37）。总开关关着启动时不建内容缓冲，只按时间清掉以前存下的群消息（#48）；`GroupListService` 始终构造，因为关着时面板也要能选群。

**隐私边界（不变量）：**

- 群聊原文只进短时缓冲（条数与时长双上限），永不进长期记忆，也不进日志；长期记忆的提取只看她参与的对话。
- 唯一的例外是学习积压：回想换过的模型都没成时，那次请求连同群聊原文存一份等着重发，存久了丢弃（ADR-037）。
- 发言人存原始 QQ 号：伪名化的哈希没有实际收益，还挡住直接查库。
- 群背景等临时材料只写进请求副本的最后一条 user 消息；会话落库、自动召回、长期记忆提取只看用户原文（M0 边界）。

**材料怎么来。** 被 @ 时，`GroupContextService` 按触发句的相关性从缓冲里挑消息，另带最近的、提到她的、她自己说的与回复链上的几条，不预先切分话题；短的直接给原文，长的压成摘要。所有材料每行都经 `GroupLineFormat` 一处格式化，回复关系画得出是谁的哪句。材料一律标为不可信数据，只放在 user 侧：system 要逐字稳定，前缀缓存才用得上。

**话题会话（意志层 v2，`EngagementService`）。** 每群至多一个存活会话，从激活、逐轮判断到收场，之后保留一阵再清掉；会话状态只在内存里，重启即失。三个入口：被 @（回答走普通回复路径，会话只跟着记活动）、没有 @ 但提到她的名字、群聊突然变热。

- 是不是在叫她、要不要接，由她本人（人格主模型）读现场决定，不交给独立的分类器加字符串判断。旧的判定器曾把“介入输出 YES”误读成 NO，点名没人应。
- 每轮她用工具说话、沉默或离场。发进群里的只有 `group_say` 的文字和离场的最后一句；直接写出来的文字一律当作沉默，因为她常把“为什么不说话”写成一句旁白（ADR-017 的 L3 护栏，`Application/EngagementTurn`）。
- 会话轮用 `ChatService::requestInCharacter`：历史与工具由调用方给定，不读任何人的私聊会话，不落库，不进长期记忆。
- 它也能看图、画图、搜索、发语音、写卡片，名单由组合根给，管理员工具永不开放。工具以群的身份执行，只看得到本群的图。
- 提示词先讲看懂再开口：不懂就问一句或查一下，装懂是最尴尬的行为；不写长规则清单，那会让她表演。
- 轮次节流、会话的消息量与不活跃上限、每小时上限都是资源预算，不靠模型自觉。

**入场、出场由她定（ADR-031）。** 程序只留底层护栏与资源预算，不替她决定说不说。在场账本（`affect::GroupPresence`，ADR-024）记下她主动说了几句、别人说了几句，只交给判定器参考，不当门；唯一的例外是她自己请求的退场，那段时间不主动接话，被 @ 仍回答。被 @ 时她也可以不答。

**决策点（ADR-017）。** 两条群回应路径在请求表达模型之前都经过同一个 `DecisionPolicy`：基线策略复现原有行为，judge 让杂务模型出一份行为计划。`affect.enforce` 关着时计划只进记录（影子），打开才约束表达与工具。judge 出任何错都回退到基线，绝不回退成沉默。计划生效时，她的话发出前再做一次只看结构的核对（ADR-027）。决策、执行与反馈分别记录；每条执行记录带上这次拿到了哪些条目的编号（ADR-039），回应不如预期时能分清是没记、记错还是没召回到。

**她自己的认识。** 以下都由 `affect.enabled` 管（群卡、人物卡除外，它们跟着长期记忆的开关走）；关着或内容为空时请求逐字不变：

- **事实卡**（ADR-026）：部署者写的事实是稳定文本，进 system；日期、时刻每分钟都变，放在 user 侧末尾。
- **取用**（ADR-029）：每轮从账本挑几条认识，教导优先，按强度截断、按编号输出，强度变化不会改动留下的文字。说话方式（ADR-044）另看现场有没有人在用，不按固定比例带。
- **群卡、在场的人、她的认识**三段顺序固定，都在 user 侧，绝不进 system；判定器拿到同样三段（ADR-032、ADR-036）。
- **回想**（ADR-030、ADR-033、ADR-040）：她隔一阵把最近的开口、沉默、离场想一遍，写下读法，检验当时用着的认识，增改认识与群卡。怎么写由她定，代码只核对编号、长度、照抄、长数字、昵称与多人证据；部署者的教导改不了。它有自己的工作线程，不占定时线程与群聊的执行。
- **整理**（ADR-041）：只由部署者在私聊里触发，先出方案、看过再执行，最近一次可以撤回。
- **评测期**（ADR-042）：检验与认识的增改暂时冻结，一部分日子只带教导作对照。

**连续上下文（ADR-056，默认关）。** 打开后会话轮不再每轮重拼材料，而是在上一轮的请求后面接一段，前缀缓存才接得上；写过的资料每轮核对，有一条不成立就重开。`affect.enforce` 生效的轮次仍走原来的拼法。

**瞥视（ADR-020）。** 观察群里的图片由视觉模型看一眼，写成一行描述存进那条消息的缓冲文字，她因此“看得见”群里的图。它只丰富材料，不触发任何回复；有每群预算与去重，描述与消息同生命周期。

**已知限制。** 群消息不做连发合并（只做了私聊）：群里每条 @ 有自己的决策记录与回执，等 `affect.enforce` 之后再议。常量调整靠真机观察，流程见卷23 §9。

### 10.9 模型用量 model_usage 与 model_calls 表（ADR-047）

每次模型调用记两份：按天、模型、用途累加的总数一直保留；一次调用一行的明细只留一段时间。只存数字与几个名字，不存任何请求或回复内容。统计失败不影响模型调用，也不值得为它久等写锁。

- 按会话的查询一次只能问一个会话，谁能问由调用方用代码限定；现在没有代码调用它，是为以后的工具备的。
- 重置与按群清除都不涉及它们：明细里的会话标识能对应到群或人，目前靠保留期过期，没有接进 `#重置上下文`。

表结构、保留期与读写见[卷13 附](tech-max/13-持久化层.md#附模型用量-model_usage--model_callsadr-047)。

## 11. 长期记忆系统

这一节写目标、不变量与取舍；队列、提取协议、状态机、打分与常量见[卷14](tech-max/14-长期记忆系统.md)，表结构见[卷13 §2](tech-max/13-持久化层.md#2-全库的表ddl-汇总)。

### 11.1 目标和边界

长期记忆不是当前上下文的替代品。几种数据的职责不同：

| 数据 | 用途 | 生命周期 |
| --- | --- | --- |
| 当前上下文窗口 | 支撑下一次模型连续对话 | 受存活时间和 token 水位限制（被移出部分压成内存滚动摘要）；`#重置对话` 立即清空 |
| `conversations` 原始历史 | 完整审计、删除和证据来源 | 直到 `#重置上下文` 或手工清理；`#重置对话` 只前移上下文起点，行保留且仍可召回 |
| `memories` 开放长期记忆 | 保存事件、经历和可检索文本事实 | 可更新、删除、按来源失效 |
| 结构化当前事实与历史 | 保存实体属性的当前值和版本时间线 | 可更新、撤回、按删除边界恢复旧值 |

### 11.2 异步批处理算法

每轮聊天成功后，用户原文、她的回答与它们的来源行号进 `MemoryService` 的队列；攒够轮数或空闲够久，后台线程取一批交给模型提取，结果在一个事务里写完。群背景等临时材料不进队列。提取不阻塞回复，代价是最终一致：刚说的内容不保证马上能召回，进程退出时还在排队的会丢。

**换模型与学习积压（ADR-037）**：提取与回想按同一个顺序换模型（`memory.model` → `chat.default_model` → `models.worker`）。都没成时，这次发给模型的请求原样存进库里，之后重发；任何一次学习调用成功，就说明模型恢复了，积压全部补上，存得太久的丢弃。

- 存的是拷贝，群聊缓冲过期不影响它；撤回、重置、忘掉一个群都会删掉对应的积压。
- 模型回了但没写进库的，连同回答一起存，之后只补写、不再问模型；写进去之后才删原件。
- 回答整份读不出的不进积压，也不算模型恢复：否则模型不正常时，积压会被一条条耗光。

### 11.3 记忆提取模型协议

提取模型只输出 JSON，只提取原文能确认、以后有用的信息，类型是一个封闭集合；能写成“实体的某个属性”的另给主体、属性与值，属性名与值开放、不枚举。解析容忍前后夹杂的文字，整份读不出时这一批不写。

**写之前先查（ADR-038）**：把这个人名下已有的主体、相关的事实与记忆列给模型看，让它沿用已有的名字。代码不判断两个说法是不是同一件事，只保证模型看得到。

### 11.4 memories 表

开放记忆一行一条，`memory_key` 是用户范围内的逻辑主键。删除是停用，行保留以便审计；它没有历史版本，被改写的旧文字回不来。

**来源（ADR-049）**：每条记着来自哪个会话，以及来源行号是不是这个人自己的对话行。行号是借来的时候只用来排先后：不拿它取原话作证据，也不按它撤回。一批对话来自不止一个会话就记空。

### 11.5 结构化事实表

实体、当前值、版本历史三样分开存。版本的先后用消息行号，不用墙钟时间，这样与删除边界可以直接比。

- **一项事实的身份是“主体 · 属性”**，不是模型起的名字（ADR-054）；模型给的各种叫法在一处认到同一项。
- **说得早的不盖掉说得晚的**：积压重发会让旧话后到，它只插进历史里该在的位置，现在的值不动。
- **忘掉会留墓碑**：比那句话说得早的不再写进来，之后再说起的照常。撤回“忘掉”那一轮时，墓碑也作废。
- **撤回对话**时，出自被删对话的版本撤掉，自动退回剩下的里最近的有效版本。
- 人物卡与群卡也存在这几张表里，但当场写、不比先后，经一组按主体的读写（ADR-036）。属主是“这些事实属于谁”：人物卡是那个人；群卡不属于任何一个人，记为 0。以后加按属主操作的地方，不要把 0 当成一个人。

### 11.6 召回算法

两个入口：模型调 `recall_conversation` 工具，或者 `ChatService` 在请求前按规则自动规划一次（不增加模型调用）。自动入口只在用户明说“以前”，或问的正好对得上已有事实时触发，闲聊不查。

- 结构化事实、开放记忆与原始对话三路合并排序，用同一个文本相关性函数，不用 Embedding；重要度与置信度只是加分，盖不过相关性。
- 几个实体分数接近时都留着，由主模型问清楚，规划层不替它选。
- 当前这句问题不会被当成历史证据回灌；没找到时自动入口什么都不加。
- 结果只附在请求副本里，标明是不可信的历史数据，不写进持久化历史，也不改 system prompt。
- 召回报出它返回了哪些条目（ADR-039）；召回规则由 `tests/data/recall_cases.json` 的测试题守着，加题只改这个文件。

**召回范围（ADR-049）**：两个入口都收一份 `RecallReach`，由调用方决定某个来源可不可见、怎么称呼。够不着的当它不存在：在取够条数之前就排除，不占名额，也不从证据、别名或追踪里漏出来。范围由程序给，不是工具参数。现在两个入口都不限；会话拆分打开后，群里被 @ 时由 `Message/ConversationReach` 给出（§8.1，ADR-050）。

### 11.7 清理与删除

- `#重置上下文`：这个人的排队轮次、积压、记忆与原始对话全部删掉。哪一步没删成，命令说没清干净，其余照做。
- `#重置对话`：不碰记忆与原始对话，后台提取不受影响。
- `#删除上条对话`（ADR-053）：先删库里的行，没删成就都不动；再撤出自它的记忆。同一批里没被撤回的轮次重新提取，不跟着一起丢。

**撤回做完之后，不会再有被撤回的内容写进请求、记忆库或积压**：后台线程写请求前、写结果前都要确认这一批还作数，这两步与撤回互斥。已经发出去的那次请求收不回来，只是结果不要。撤不回来的几种情况见 §23。步骤见[卷14 §1.4](tech-max/14-长期记忆系统.md#14-processbatch撤回与重置)与 [§5.3](tech-max/14-长期记忆系统.md#53-忘掉撤回清除)。

### 11.8 人物卡（ADR-032）

关于一个人的几项事实（怎么称呼、几句备注），她和这个人说话、或这个人在群里在场时一定带上，不靠召回。起因：离线回放里寒暄与不带疑问词的话召回不到，批量提取又有延迟，“以后叫我小白”不会当场生效。

- 程序给出的几样（QQ 号、昵称、是不是部署者、建卡日期）谁也改不了，部署者只由 `bot.manager_id` 认；其余由她用工具当场改，立即生效。
- 不建表，存在 §11.5 的事实表里，用保留前缀与批量提取分开；按人清除与撤回对话时一起清掉或回退。程序给出的建卡日期、她给别人记的，不随说话人撤回。
- 私聊里是稳定文本，进 system；群里放在本轮 user 侧（§10.8）。
- **给谁看多少（ADR-050、ADR-052）**：会话拆分打开时，她记一条要说明别人能不能知道。标了的按标注；没标的，称呼照常给，备注只给在群里记的。只有说话人自己能看整张。她看不见的备注也换不掉。
- 长期记忆关着时没有卡片，请求逐字不变。

细节见[卷14 附：人物卡](tech-max/14-长期记忆系统.md#附人物卡确定性加载的对方卡片adr-032)。

### 11.9 群卡（ADR-036）

事实分三层：个人（人物卡与长期记忆）、群（群卡）、公认（部署者写的 `source/facts.md` 与联网现查，她自己不写）。三层不合并、不互相覆盖，代码也不裁决哪一层对：各自带着标签进提示，冲突由她判断。认识账本不在这三层里，它只记她的做法。

- 群卡是关于一个群的几项“属性：值”，在这个群说话时一定带上；同一项写新的取代旧的，满了要先清一项。护栏只查形状（一行、长度、长数字），不判断对不对。
- **说话形态**（ADR-044）是群卡里的一类：这个群的人在某种场合通常怎么说话。另算项数；材料太少或只有一个人在说时不写；回想时只给她看名字、不给旧值，免得照着旧的写。
- 只在群聊里带，放在 user 侧，绝不进 system，私聊不带。她在群里当场改，或在回想里改；工具只能改当前这个群，群号由程序给。
- 不随任何一个人删除自己的对话而回滚；部署者让她忘掉一个群时整张删掉。
- 长期记忆关着时都不加；与 `affect.enabled` 无关。

细节见[卷14 附：群卡](tech-max/14-长期记忆系统.md#附群卡关于一个群的事实adr-036)。

## 12. 工具调用体系

`Tool` 通过名称、schema 和 `execute(arguments, ToolContext)` 提供模型工具。Action 能力通过通用 `ActionTool` 转换为 Tool：名称、描述、JSON Schema 和管理员要求来自 `ActionDescriptor`，实际执行委托给 Action。`expose_as_tool` 当前作为组合根注册决策的元数据保留，`main` 仍显式决定注册哪些 ActionTool。

当前 Action Tool：

- `get_current_model`：查询当前用户模型；
- `send_voice`：把这句话用语音说出来（2026-11-16 起取代 `set_voice_mode`）。只在管理员语音总开关开着且语音服务可用时开放；schema 写明只在对方明确要求语音时调用，平时以文字为主；合成失败改发文字原话；
- `admin_control`：管理员运行时控制和服务器网络查询；
- `remember_guidance` / `review_guidance` / `forget_guidance`：认识账本的记、翻看、忘掉（ADR-028）；只在管理员私聊里开放（`Action::managerPrivateOnly`，场合 `ToolVenue::ManagerPrivate`），`affect.enabled` 为假时不出现。`remember_guidance` 记下的一律是全局的 habit（“当…时，我…”），不再收挂群、挂人的范围（给了就回一句说明，不悄悄当成全局记），可选参数 `search_text` 是检索词，不给时用正文“例：”之前的部分（ADR-035）；翻看、按编号改写与撤回照旧处理说话方式（kind=style），翻看时范围一栏写“说话方式”（ADR-044）；`forget_guidance` 按 `group:<群号>` 清除时，那个群的群卡（ADR-036）、等着重发的回想（ADR-037）与正在进行的回想一起作废；按范围清除的回复分删了几条、本来就没有、没删成三种，没删成时写明是哪一部分；
- `reflect_now`：让她现在就回想（ADR-030），只把群排进回想服务的队列、在后台跑，回复如实区分排上了、正在回想、已排着队与没有待回想的经历；开放规则同账本工具；
- `tidy_guidance`：让她把记下的认识整理一遍（ADR-041），参数 `step`：`propose` 出方案（后台跑，账本不动）、`show` 把方案原样发给部署者、`apply` 执行（方案没给部署者看过或与 `show` 同一轮时由代码挡下；评测期冻结时不执行，ADR-042）、`discard` 作废、`undo` 撤回上一次执行的整理；开放规则同账本工具；
- `update_person_card`：改人物卡上她自己记的槽位（ADR-032），私聊与群聊都开放、不要求管理员，长期记忆开着时才出现；话题会话轮也开放它。会话拆分打开时多一个必填的 `others_may_know`（ADR-052）。

其他直接 Tool：

- `ReadPersonCardTool`（`read_person_card`）：看一个人卡片上记下的称呼与备注，每条标明在哪记的：说话人自己的给全部，其他在场的人只给别人能知道的（ADR-050、ADR-052，§11.8）。只在群聊开放，看得到谁由 `ToolContext::readable_cards` 定；会话拆分打开时才注册，话题会话轮不开放；
- `GetTimeTool`：提供当前时间；
- `RecallConversationTool`：按查询词召回长期记忆或原始历史；
- `UpdateGroupCardTool`（`update_group_card`）：改这个群的群卡的一项（ADR-036，§11.9），参数 `attribute`、`value`（留空 = 清掉）；只在群聊开放、不要求管理员，长期记忆开着时才出现；话题会话轮也开放它。存取与护栏在 `GroupCards`，工具经 `bind` 接到组合根（同 `leave_topic` 的接法）；非终止，结果回灌后她照常回复。

`ChatService` 把全部 schema 放入请求。OpenAI 适配器将 schema 解析为 `tools` 数组；模型返回 `tool_calls` 后，服务按名称查找工具，执行结果以 `role=tool`、`tool_call_id` 与原请求关联，再发起下一轮请求。未知工具和执行异常会被转换为工具结果文本，不直接中断整个请求。

`ActionTool` 在进入 Action 前统一解析模型参数。标准 JSON 对象直接解析；针对部分兼容网关产生的连续对象（例如 `{}{\"query\":\"...\"}`），解析器会依次读取并合并对象，后出现的同名字段覆盖前值。无法完整消费的尾随文本、括号不匹配和普通非法 JSON 仍作为参数错误返回，不能静默截断。空串或只有空白当作没有参数（`{}`）。

**工具出错（#26、#61）**：出错不等于结束这一轮。`Tool` 与 `Action` 不自己接异常，由 `Application/ToolLoop` 一处接住，把一句固定的话作为工具结果交给模型，`terminal=false`，模型可以改了参数再试，次数只受已有的工具轮数上限约束。给模型的话分三种：

| 抛出的异常 | 给模型的话 |
| --- | --- |
| `ToolFailure`（`src/Port/ToolFailure.h`，原因由程序自己写） | “错误：<原因>。”参数不是合法 JSON 也走这一条 |
| JSON 库的“类型不符”“缺了键” | “错误：参数缺失或类型不对，工具没有完成。” |
| 其他异常 | “错误：工具执行时出错。” |

异常的原文与外面服务返回的原文只进日志，写之前经 `HealthAggregator::sanitizeDetail`。外面服务报错时该对人怎么说，由 `Health/ServiceFailure` 的 `reasonFor(状态码)` 给出，看图、生图、联网搜索共用。`leave_topic` 是例外：参数坏了也照常离场。

联网时间语义由 Harness 根据原始用户消息生成，而不是交给模型猜测。新闻类“今天/今日”映射为 Tavily `topic=news, days=1`，“近期/最近/最新”映射为 `topic=news, days=7`；非新闻动态查询使用 `time_range=day/week`。搜索证据附带运行时本地日期、实际时间窗口和结果发布日期，综合阶段不得把窗口外历史材料表述为当前新闻。

新闻结果还会在 `WebSearchAction` 内进行 fail-closed 二次过滤：只保留带可识别 ISO 日期且落在本地窗口内的结果；过期或无日期结果不进入 `results`，仅以 `discarded_stale_or_undated` 计数保留诊断信息。若过滤后为空，证据状态为 `no_fresh_results`，模型必须说明没有获取到窗口内可靠动态，不能用旧背景填充“今天发生了什么”。

工具循环按 `ModelTurn → ToolExecution → EvidenceSynthesis → Completed` 组织。`ToolResult` 可以声明 `requires_synthesis`，表示结果只能作为内部证据，不能直接作为用户答复；搜索工具使用该策略。进入 `EvidenceSynthesis` 后，请求会清空工具 Schema 和强制工具选择，模型只能根据已有证据生成答案。若模型仍返回工具调用，编排层拒绝执行并最多纠偏一次；若综合回答泄漏搜索引擎式前导语、原始 JSON 或通用搜索免责声明，也会追加一次纠偏指令，避免重复搜索或把 Tavily 原始响应直接发送给用户。

工具循环上限为 5 轮，防止模型反复调用工具造成死循环或费用失控。工具调用历史只存在当前请求的临时 history，不写入用户原始对话表。

Anthropic 适配器虽然已注册，但当前 `request_chat` 不读取 `ChatRequest.tools`，也不会编码或解析 Anthropic 原生工具块，因此 Anthropic 当前不支持本项目的 Function Calling 路径。

**按计划收窄工具（R1，2026-11-01）**：`Application/ToolPolicyFilter.h::filterToolNames` 是唯一按名字过滤的纯函数（inherit 原样、allow_list 取交集且保持开放顺序、none 为空）；会话动词 `group_say`/`leave_topic`/`recall_context` 不经过滤。`Application/ReplyConstraints.h` 把计划转成表达约束（`fromPlan`）并唯一格式化分寸注记（`planNote`：`\n\n[系统注] 这一轮的分寸：speech_act=…；tone=…；最多 N 个字符。`，judge 给的片段含换行或超过 16 个字符即丢弃）。`ChatService::reply` 新增可选末参 `const ReplyConstraints*`（空 = 与此前逐字相同），非空时工具表、工具使用规则与工具循环的开放名单用同一份收窄结果；会话轮生效期同样重建 schema、`hooks.offered` 与契约里的工具规则。长度只提示、不截断。

## 13. 模型调用体系

### 13.1 ModelRegistry

`ModelRegistry` 读取 `CHATMODELS_PATH` 指向的 JSON，要求顶层存在 `Models` 数组。每个数组元素可以通过 `ModelName` 或 `name` 数组声明多个模型名称，并绑定：

- `api_key`；
- `api_endpoint`；
- `APIStandard`；
- 可选 `Capabilities.vision`，缺省为 `false`。

查找模型时遍历注册项，模型名称命中后返回其供应商配置的**拷贝**（`std::optional<ChatModel>`），`all()` 同样按值返回——注册表支持运行期热重载，按值返回消除了重载悬空内部指针的可能。内部 vector 由互斥锁保护：`reload()` 在锁外完成读文件、解析和构建新 vector，锁内整体交换；任何失败路径（文件打不开、JSON 损坏、缺 Models 数组）都不碰旧表，返回 `false` 并保留旧数据继续服务。

热重载入口是 WebUI 面板：`POST /api/models` 原子写盘成功后立即调用 `models.reload()`，聊天、命令、记忆提取等线程的下一次 `find()` 即可见新模型，无需重启。`#模型列表` 展示所有名称，`#切换模型` 只允许切换到已注册名称。

### 13.2 Dock 和端口抽象

`Dock` 维护 `api_standard -> LLMPort` 映射，当前注册：

- `OpenAI` → `OpenAIStandard`；
- `Anthropic` → `AnthropicStandard`。

Dock 统一暴露 `RequestChat`、`RequestVision` 和 `RequestDraw`。不支持的 API standard 返回错误结构，不让调用方直接操作适配器。

每种情况下适配器返回什么（成功、供应商报错、本地的 502 / 503 / 504、取消）、重试规则，以及 `finish_reason`、思考内容、图片格式、用量（输入总量与其中命中提示词缓存的部分）的处理，约定写在 `Port/LLMPort.h` 开头；对照表见[卷 11 §3.1](tech-max/11-模型调用层.md#31-适配器的约定)。

### 13.3 OpenAI 兼容聊天

聊天请求包含：模型名、system prompt、history、温度、频率惩罚、存在惩罚和可选 tools。history 中：

- 普通消息编码为 `role/content`；
- assistant 工具调用编码为 `tool_calls`；
- tool 结果编码为 `tool_call_id/content`。

请求使用 libcurl POST。连接阶段和单次请求均最多等待 300 秒，并观察组合根传入的停止状态；程序退出时活动请求会被 progress callback 取消并作为明确的 cancelled 状态向上返回。请求由 `ModelApiCaller/ModelHttp` 统一发出，两个适配器只各自给出鉴权头。只有请求还没送到对方的失败（解析不了域名、连不上、TLS 或 SOCKS 握手没完成）才重试，最多 5 次、间隔 1 秒；发送或接收途中断开、只收到半截、对方什么都没回时，对方可能已经处理并计费，不重试，直接算失败交给上层。请求超时视为本次调用终止，不重试；libcurl 超时映射为 `504` 和“模型请求超时，请稍后重试”，其他传输失败映射为 `503` 和可读连接错误。适配器会构造统一 JSON error envelope，不把空响应交给协议解析器。请求体由 `ModelApiCaller/RequestBody` 序列化：遇到不合法的 UTF-8 换成替换符照常发出，并记一条 WARNING（哪类内容、几处，不写原文）。HTTP 200 但整份不是 JSON 对象、或合法的 JSON 里没有回复（没有 `choices` / `content`）时，返回码换成本地的 `502` 和固定的一句说明，不往正文里填占位文字。模型写在回复开头的 `<think>…</think>` 由两个适配器共用的 `ThinkingText` 去掉，前面多了空白也认得。若首次返回 HTTP 400，适配器会删除三个超参数后重试一次，以兼容不支持这些字段的服务。响应解析为 `ChatResponse`，保留 HTTP code、文本、finish reason、token 统计、工具调用和错误信息。

`ChatRequest` 的单条消息可以携带仅存在于当前调用中的结构化图片内容。OpenAI 适配器编码为 `image_url` data URL，Anthropic 适配器编码为 base64 image source；日志只记录消息数和图片数，不输出 Base64。独立的看图请求（`request_vision`）按图片数据的文件头标明格式（PNG、GIF、WebP，其余按 JPEG）。图片内容不写入聊天历史或 SQLite，持久化层只保存资源占位符。

当前图片由能力路由决定：模型声明 `Capabilities.vision=true` 时，图片临时附加到本次请求中最后一条 user 消息，由主模型一次完成视觉理解和最终回答；未声明、图片读取失败或请求中没有可附加的 user 消息时，保持纯文本占位符并继续使用 `inspect_image` 降级路径。路由结果对应的当轮指令（图片已附上可直接查看 / 图片未提供需调 `inspect_image`）通过 `appendContextNote` 追加到该 user 消息尾部而非写入 system——每轮互斥的内容放进 system 会让图片与文本交替的对话反复作废整个前缀缓存。若已声明视觉能力的接口以明确 4xx 错误表示 content type 只允许文本或不支持图片，Adapter 标记 `multimodal_unsupported`，ChatService 清除本次请求中的图片并以尾部"更正"注记重新发起纯文本 Tool 规划；超时、鉴权失败和普通服务异常不得触发该降级。历史图片始终通过 Tool 按需读取，避免每轮重复发送图片。

图片生成请求固定 `n=1`、`quality=high`、`size=1024x1024`。`Action/ImageGeneration` 检查端点是否就绪、发请求，再把响应的 Base64（只有链接时先下载）存进 `IMAGE_ASSET_PATH` 并登记 `asset_id`：群里要的存群资产库，私聊的存个人库。`generate_image` 工具与 `#生成图片` 命令共用它，两边都通过 `ImageMessage::LocalPath` 发送，只在结果怎么说上不同。

### 13.4 Anthropic 和其他外部适配器

Anthropic 适配器属于同一 `LLMPort` 抽象，负责把统一 `ChatRequest` 的普通 user/assistant 消息转为 Anthropic 请求并解析统一文本响应。工具调用走 Anthropic 原生协议：请求时把 OpenAI 格式的工具 Schema 转换为 `tools:[{name, description, input_schema}]`；history 中带工具调用的 assistant 消息编码为 `tool_use` 块，连续的 tool 结果聚合并编码为下一条 user 消息里的 `tool_result` 块（网关拼接损坏的参数文本在回灌时退回空对象，保证请求可序列化）；响应解析识别 `tool_use` 块，并把 `stop_reason` 里调用方会判断的几种换成统一写法：`tool_use` 为 `tool_calls`，`max_tokens` 与 `model_context_window_exceeded` 为 `length`，`refusal` 为 `content_filter`。图像生成则明确返回不支持。新增供应商应实现 `LLMPort`，在 `Dock` 注册，不应把供应商字段泄漏到 `ChatService`。

提示缓存在 Anthropic 协议下必须显式打 `cache_control` 断点（协议上限 4 个），不能依赖网关代为注入。`ChatPayloadBuilder::anthropic` 固定把断点打在：最后一个工具定义、system（编码为带断点的文本块数组）、倒数第 3 条消息和最后一条消息的最后一个内容块（纯文本消息转为单文本块数组后携带断点，两种编码对模型输入等价）。断点位置按"每请求恰好追加 2 条消息"的增量模式对齐——工具循环每轮追加 assistant `tool_use` + user `tool_result` 共 2 条，跨轮次追加 assistant 回复 + 新 user 共 2 条——因此上一请求末条断点写入的缓存恰好由本请求的倒数第 3 条断点命中，末条断点负责写入新增后缀。tools 末项的独立断点保证 system 意外变化时工具表仍可命中。OpenAI 兼容路径依赖供应商自动前缀缓存，不需要显式标记。

前缀稳定性的总原则：system 只承载会话级稳定内容（人格、静态规则、当日日期、部署者事实 `source/facts.md`），每轮变化的内容（图片路由指令、召回证据、工具轮次上限的收尾指令、事实卡里的现场事实（日期时刻，ADR-026））一律注入消息流尾部（`attachRecallContext` 前插、`appendContextNote` 尾插、收尾指令独立 user 消息），注记只存在于当次请求、不落库。工具轮次超过上限的收尾不再清空 tools 或修改 system——两者都位于前缀最前端，改动即全量作废；改为保留 tools 并在尾部追加收尾 user 消息，Anthropic 转换器会把紧跟 tool_result user 消息的普通 user 消息并入同一条消息以维持角色交替。

GPT-SoVITS 是独立能力路径，不等同于通用聊天模型：

- GPT-SoVITS：文本转 WAV，写入系统临时目录 `temp_directory_path()/kleinbot/` 后发送 `record` 消息，由 transport 层在投递落定（成功或终态失败）后删除文件。

### 13.5 用量与用途标签（ADR-047）

`Dock` 是全部模型调用的唯一出口，每次调用结束后经 `Port/ModelUsageReporter.h` 报一次用量，取消的不报。用途标签与会话标识由调用方给（`ChatRequest` 的 `usage_label`、`conversation_id`，或 `RequestVision` / `RequestDraw` 的可选参数），对 `Dock`、端口和存储来说都只是一段不透明的文字：不解释、不列枚举、不交给适配器，所以请求体里没有它们。哪些标签算私聊、哪些算群聊只写在 `Port/UsageLabels.h`，起这几个标签的调用方与面板接口都引用它。会话标识的写法只在平台边缘（`onebot::conversationId`），组合根把写好的标识或 `ConversationIdOf`（`Port/Conversation.h`）交给需要的模块。哪个调用点给什么见[卷 11 §3.3](tech-max/11-模型调用层.md)。统计是旁路，出任何错都不影响调用。

## 14. 视觉、图片、语音和音乐

### 14.1 图片识别

图片消息的 URL 来自 OneBot message segment。处理步骤：

1. `Message` 把 URL 交给 `ImageAssetStore::importFromUrl`；
2. 资源库使用 libcurl 下载图片，限制重定向、30 秒超时和 20 MB 大小；
3. 文件保存到 `IMAGE_ASSET_PATH`，元数据写入 `image_assets`；
4. 用户消息追加 `[image asset_id=... source=inbound]` 并进入普通聊天历史；
5. `Message` 为当前调用临时读取图片 Base64，但不把 Base64 写入会话历史；
6. 当前主模型声明视觉能力时（能力按模型名标注，`CurrentImageRouting` 以本次请求的模型名查询），把图片附加到最新 user 消息，供应商适配器构造原生多模态请求并一次生成最终回答；
7. 当前主模型不支持视觉或图片不可读时，请求保持纯文本占位符，由模型调用 `inspect_image`；
8. Tool 读取图片并调用独立 vision 模型，视觉结果作为 tool 消息回灌主聊天模型；
9. 用户之后询问历史图片时始终使用第 7 至 8 步，不重新把历史图片自动附加到每轮请求。

这种实现让支持视觉的主模型以一次调用处理当前图片，同时保留专用视觉模型兼容纯文本主模型，并避免每轮重新发送全部历史图片。Tool 降级路径仍依赖模型正确调用工具，因此 system prompt 明确区分“当前已直接附带图片”和“只有 asset_id 引用”的场景。当前仍未实现 URL 白名单、内网地址阻断和图片内容安全扫描，因此 SSRF 与恶意文件边界需要后续加强。

### 14.2 图片生成与重新发送

`generate_image` 调用配置中的图片模型，解码返回 Base64，保存为 `source=generated` 的图片资源，并同时产生本地路径 `ImageMessage` 和上下文占位符。占位符只写入持久聊天历史，最终展示文本不包含资源 ID。图片生成成功后作为终止型工具结果结束本轮工具循环，不再进行第二次模型推理，避免模型重复调用图片工具或把历史占位符误报为新结果。工具结果中的固定说明仅用于内部上下文，QQ 发送层只发送生成图片，不追加“图片已生成”等独立文本消息。

`send_image` 可以按明确 `asset_id` 取图；未提供 ID 时可由模型传 `source=inbound|generated` 选择该来源最近图片。最近资源按秒级创建时间和 SQLite 插入顺序共同排序，保证同一秒连续生成多张图片时稳定选择最后一张。发送成功同样结束本轮工具循环，只发送图片消息，并且不向用户展示内部资源 ID或固定确认文本。所有查询按当前 `user_id` 隔离，不能读取其他用户资源。用户要求修改、换一版或重新生成时必须走 `generate_image`，不能用 `send_image` 复用旧图冒充新结果。

工具编排层把“产生直接出站消息”视为终止条件；即使未来某个 Tool 遗漏 `terminal=true`，也会在发送后停止本轮剩余工具和后续模型推理，防止重复发送副作用。

### 14.3 语音

2026-11-16 起没有每人语音模式（`#开启语音` / `#关闭语音`、`set_voice_mode`、`Person::isOpenVoiceMode` 都已删除），用不用语音由她决定：对方明确要求语音时她调用 `send_voice`（`src/Tool/SendVoiceTool.h`）——对话路径是终止工具（不再另发文字），话题会话轮是与 `group_say` 并列的定案动词，两边都由同一个工具合成送达。开放条件：管理员语音总开关（`voice.enabled`、`#激活语音`/`#冻结语音`，后写者生效）开着，且 `Voice::reachable()` 为真（60 秒缓存的一次 TCP 探测；合成失败立即记为不可用）。`Voice::toAudio` 失败一律返回空串（建不了文件、连不上、服务回非 200、程序停止），成功返回 WAV 路径；成功时出站 `VoiceMessage{audio_path, transcript}`，sender 转成 OneBot `record` segment（不能引用或 @ 人）；失败时出站是原话文字。写进对话历史的是原话；群缓冲里她的语音存 `transcript`（原话），不存音频——三张表都没有消息类型字段可打标签。

WAV 写入系统临时目录 `temp_directory_path()/kleinbot/`（输出目录自动创建，文件名含毫秒时间戳与进程内序号避免并发覆盖，合成失败会删除半成品）。两个 transport（HTTP API 与 WebSocket 会话）在投递落定后通过 `VoiceAttachmentCleanup` 删除语音文件——队列无重试，消息一旦离队，无论发送成功还是终态失败，附件都不再有用。进程崩溃的极端残留交给操作系统临时目录清理。

### 14.4 音乐

`#搜歌` 通过 `CloudMusicID` 查询歌曲，提取第一个结果的 ID，发送网易云音乐消息段。只编码歌名这一个参数；连接限 5 秒、整个请求限 15 秒、响应限 1MB，程序停止时立即取消（#41）。当前没有多候选交互、平台抽象或结果缓存。

## 15. 定时提醒

提醒系统由三个部分组成：`ReminderStore`（`src/Persistence/`）负责 SQLite 持久化，`ReminderService`（`src/Reminder/`）持有内存到期队列并对外提供 `add/list/cancel/popDue`，三个 Action（`SetReminderAction` / `ListRemindersAction` / `CancelReminderAction`）把它们暴露为模型工具。

### 15.1 注册路径

用户在聊天中用自然语言表达提醒需求，主模型解析为结构化参数后调用 `set_reminder`（`time` 为本地时区 `YYYY-MM-DDTHH:MM`，`repeat` 为 none/daily/weekly）。时间解析完全由模型完成，工具侧只做严格校验：格式往返比对（防止 `mktime` 静默归一化 2 月 30 日一类非法日期）、必须晚于当前时间、内容不超过 500 字、每用户待触发上限 20 条。校验通过后 `ReminderService::add` 先落库再入队，返回自增编号给模型复述确认。

### 15.2 存储与调度

`reminders` 表（与 conversations 同库，WAL）：`id INTEGER PRIMARY KEY AUTOINCREMENT, user_id, content, trigger_at（本地时区 unix 秒）, repeat_rule（none/daily/weekly）, created_at`，加上送达状态三列 `state`（waiting/sending/failed）、`occurrence_at`（还没送到的那一次原定的时间，0 = 没有）、`attempts`（那一次送过几回），再加 `origin`（在哪个会话里设的，ADR-052），带 `trigger_at` 和 `(user_id, trigger_at)` 两个索引。这四列都带默认值，旧库打开时补列，旧程序照常能用。

`origin` 是不透明的会话标识，由 `set_reminder` 记下，空 = 不知道。会话拆分打开、在群里列提醒时用它说明每条在哪设的；其余时候输出不变。按 §22.6 逐条回答：

- 版本与升级：不进升级步骤（ADR-057），每次打开时查有没有这一列，没有才补；旧行为空，算“以前设的”；
- 回滚：旧程序的读写都写明列名，能直接用新库，写进去的行来源为空；
- 索引：不加，不按它查；
- 补列失败：记日志，读写都不碰这一列，提醒照常设、照常响，只是不知道在哪设的；
- 取消与送达：整行删，来源随行走；
- 多连接：补列在构造时做，沿用已有的 busy timeout 与 WAL。

内存队列为 `std::map<int64_t, std::vector<DueEvent>>`，同秒多事件由 vector 承载（旧 `TimingTast` 的单值 map 会互相覆盖，已随模块删除修复）。单一 mutex 同时保护队列和排队/取消/触发的一致性；`cancel` 校验归属，防止模型伪造编号跨用户删除。

`popDue(now)` 在锁内批量取出全部到期事件，标成“发送中”（不删）；daily/weekly 用整除一步算出严格晚于 `now` 的下一次触发时间，随同一次写入落库后重新入队。

### 15.3 触发与送达

定时线程每约 3 秒：

1. 管理员早安：到了 08:00、今天还没做过就投进主动消息出口（`utils/OncePerDay`）；启动时已过 08:00 算今天做过；
2. `ReminderCourier::dispatchDue`：渲染执行器有几个空位就 `popDue(now, limit)` 取几条到期提醒，按收件人分 lane 提交，取不下的留在队列里、不算送过一次；

渲染执行器上（ADR-055）：

3. 每条构造含当前时间与原委托内容的 prompt，经 `ChatService::replyInCharacter` 以人格口吻渲染，至多等 60 秒；
4. 通过私聊发送给目标用户；模型返回为空时兜底直发「提醒（原定 时间）：内容」，避免提醒无声丢失。投递带 `correlation_id`，`ReminderService` 挂在回执扇出上等送达结果（#27）。

送达结果这样处理：

- `sent`：一次性提醒删行，重复提醒等下一次；
- `failed`，以及渲染或投递途中抛异常（没有回执，由 `ReminderCourier` 调 `reportFailure`）：60 秒后重试，一共送 3 次；用完记 ERROR，一次性提醒标成 `failed` 留在库里、不再自动发，重复提醒只放弃这一次；
- 程序退出时还没送出去的（正在写的、排着队的）：不发、不算失败，留在“发送中”，下次启动补发；
- `unknown`（超时、断连）：可能已经送到，按送达处理，不重发。HTTP 传输下连不上协议端时请求没有发出，报的是 `failed`，照样重试。

一次性提醒“发送中”时 `list_reminders` 不列出、`cancel_reminder` 取消不了（已经响了）；等着重试的和标成失败的都列得出、取消得掉，失败的带“没能送达”字样、不占 20 条上限。重复提醒发送中列出的是下一次，取消后这一次没送到也不再重试。

### 15.4 重启恢复

`ReminderService` 构造时从 `loadPending` 重建队列：

- 未到期事件正常入队；
- 没读成：记 ERROR，这次运行不响，库里的不动，下次启动再补；
- 停在“发送中”的（`loadSending`）没等到送达结果，和漏触发的一样，按下面的规则补发；
- 一次性提醒错过不超过 24 小时的立即补发（`late` 标记，prompt 中注明迟到并致歉），超过 24 小时的删行并记警告；
- 重复提醒错过不超过 24 小时的只入队补发迟到事件，触发时自然滚动到下一次（避免"构造滚动 + 触发滚动"双重入队）；超过 24 小时的不补发，直接滚动到下一次。

## 16. 配置和部署

### 16.1 配置加载管线

配置系统位于 `src/Configuration/`。`ConfigLoader` 从文件读取原始 JSON，并完成语法解析、Schema 版本检查、强类型反序列化、默认值填充、未知字段诊断和跨字段语义校验。底层不调用 `exit()`；所有问题统一返回为 `ConfigDiagnostic`，由组合根决定是否启动。

当前正式 Schema 版本为 `1`，这是无旧格式兼容负担的新基线。配置管线分为三段：`ConfigLoader` 将 JSON 反序列化为只属于 `Configuration` 的不可变 `SchemaConfig`；`Bootstrap::buildRuntimeSettings` 将 Schema DTO 映射为运行时设置；组合根再把模块自有的 `ChatOptions`、`MemoryOptions`、`VoiceOptions`、`DockOptions`、`MessageOptions`、`ModelEndpointOptions` 和 `TransportConfig` 注入消费者。业务模块不读取 JSON、不包含 `Configuration/`、不使用字符串键，也不自行执行 `stoi/stod`。

`RuntimeSettings` 只存在于组合根和 Bootstrap，不允许继续向内传递。长生命周期模块拥有一个内聚 Options；更小的核心对象优先接收具体值、策略或端口。`ArchitectureDependencyPython` 会拒绝核心模块包含 `Configuration/`，也会拒绝 `Configuration` 反向包含网络或业务模块。

诊断分为 `Info`、`Warning`、`FeatureDisabled`、`Error` 和 `Fatal`：可选字段类型或范围错误使用集中默认值；不完整的可选语音/模型能力被关闭；Bot ID、默认模型、模型注册文件、活动协议和活动传输无效时拒绝启动。未知普通字段（含已废弃的 `resources` 段与 `voice.output_directory`）仅警告，未知协议或传输类型属于致命错误。跨档案端点检查：服务器模式 WebSocket 目标与任一客户端模式 WebSocket 档案的监听地址重合时，在被比对的客户端模式档案 `port` 路径上发 `Warning/Dependency`，提示客户端模式会因协议端占用同一地址而 bind 失败；检查只读端点字段，不对非活动档案引入字段校验，也不阻断启动。

`ConfigSnapshotStore` 持有当前不可变 `ConfigSnapshot{SchemaConfig, RuntimeSettings}`。重载时 Store 从启动时指定的同一路径重新加载候选配置，在锁外完成读取和校验，随后生成 `ConfigDiff` 并在临界区整体替换快照；多个 reload 通过独立互斥量串行化。候选不能启动（文件打不开、JSON 解析失败，或诊断里有任何 Error/Fatal）时不发布，返回 success=false 与加载器的全部诊断，调用方继续获得旧快照。2026-11-15 之前 `reload()` 先把诊断移进结果再判 `canStart()`，“能解析但带 Error/Fatal 诊断”的候选也会被发布；L0.d 已修复（§21）。

2026-11-15 起（ADR-023）`#刷新配置文件` 与 Web 配置面板（16.3 节）保存都经唯一的入口 `ConfigReloader::reload()`：它串行化整个“重载并应用”，取旧快照、调 Store 的 `reload()`，发布成功后按规则表（`Bootstrap/ConfigRules.cpp`）逐行比较新旧配置，把变化的键归为已应用（`applies` 行，应用函数把新值换进组合根的 `LiveSettings`）与需重启（`restart()` 行）两类，`#刷新配置文件` 的反馈按这两类如实生成（“配置已刷新：N 项变化，已生效 X 项。需重启才能生效 Y 项：路径…”），面板返回的 JSON 字段不变。`ConfigDiff` 只记录字段路径和影响等级，不记录 API key 或 Token 值；档位只来自规则表，实际只产生 `Dynamic` 与 `Restart`（`Rebuild` 枚举值保留、不再产生）。**现状（L2.e）**：下列键重载即生效（规则表行数与各档位键数见[卷04 §5 规则表与影响等级](tech-max/04-配置系统.md#规则表与影响等级configrulescpp-全表)）——chat 组 6 个（没手动 `#切换模型` 的用户跟随新的默认模型）、三个专用模型端点 12 个、voice 5 个（`voice.enabled` 与 `#激活语音`/`#冻结语音` 后写者生效）、memory 5 个、`web_search` 除 `provider` 外 9 个、`web_fetch` 7 个、`network.proxy`、`bot.name`/`bot.aliases`/`bot.group_chat_enabled`、affect 4 个、glance 2 个、`alerts.enabled`（自检提醒总开关，ADR-043）；持活值的模块从下一次操作起用新值。其余键只能重启：`schema_version`、`bot.id`、`bot.manager_id`、`chat.worker_threads`、`web_search.provider`、`storage` 2 个、communication 17 个、`webui` 4 个。`chat.top_p` 已删除（L2.e，从未送进模型请求）：旧配置里还写着它时按未知字段告警后忽略，启动、重载、面板保存照常。配置里的模型名引用由 `Configuration/ModelReferenceCheck` 统一对照注册表：`chat.default_model` 与注册表形态的 `models.vision/drawing.model` 是硬引用（Error），`memory.model`、`affect.judge_model`、`models.worker.model` 有设计好的回退（Warning）。启动与 `#刷新配置文件` 只记日志（硬 ERROR、软 WARNING），不阻止启动/重载；注册表一个模型都没有时按首次部署口径不重复报。`memory.model` 只在 `memory.enabled` 时检查，`affect.judge_model` 只在 `affect.enabled` 且 `policy=judge` 时检查（用不到就不刷噪音）。两条面板保存路径对称地只拦“本次弄坏的”硬引用：保存配置对比当前快照里同一键的旧值（值变了且未注册才 422，值没变、原本就失效的降为 Warning，不挡住改温度这类无关保存）；保存注册表对比进程内当前副本的名字（保存前在表里、保存后不在才 422），保存前就已失效的降为 Warning 并说明本次未修复它。注册表为空时保存配置全部只告警。这样部署者可以先加新模型、再回配置页改默认模型，不会被旧故障两头堵死。两条保存路径共用一把锁，检查→写盘→重载串行，避免两个页面同时保存时互相漏检。运行时仍缺模型时，跟随默认的用户请求按原有路径报“当前模型未注册”；手动 `#切换模型` 选过、后来被删掉的模型会回落当前默认模型并清空该用户的手动选择。

### 16.2 配置领域

| 领域 | 模块自有配置 |
| --- | --- |
| Bot 身份和权限 | `BotIdentity` |
| 聊天参数和 OneBot action | `ChatOptions` |
| 视觉和绘图端点 | `ModelEndpointOptions` |
| TTS | `VoiceOptions` |
| 长期记忆 | `MemoryOptions` |
| 消息入口策略 | `MessageOptions` |
| 消息并发、容量和 Worker 生命周期 | `MessageExecutionOptions` |
| 模型供应商公共网络选项 | `DockOptions` |
| SQLite 和资源路径 | 组合根专用 `StorageRuntimeSettings`、`ResourceRuntimeSettings` |
| 协议和传输 Profile | `TransportConfig` |
| Web 配置面板 | `WebUiSettings`（Bootstrap 映射） |
| 决策层（affect） | `AffectOptions`（`src/Affect` 模块自有，Bootstrap 映射；2026-11-15 L1.f 由 `Bootstrap/RuntimeSettings.h` 的 `AffectSettings` 迁来） |
| 群聊瞥视 | `GlanceOptions`（`src/Perception` 模块自有，Bootstrap 映射；Perception 不 include Configuration，由依赖测试机检） |
| 自检提醒（ADR-043） | `alerts.enabled`：组合根的 `Live<bool>`，只有开关一个字段；出口每轮 `flush` 前读一次 |

通信配置通过 `communication.active_transport` 选择 `communication.transports` 中一个命名 Profile。Profile `type` 当前支持 `forward_websocket`、`reverse_websocket` 和 `http`；协议 `type` 当前只支持 `onebot`，后续 Milky/Satori 通过独立协议配置和 codec 扩展，不改变业务消息队列。

Token 和 API key 接受 `{"literal": "..."}` 或 `{"from_env": "ENV_NAME"}`。环境变量不存在时产生错误，诊断不得包含 Secret 原文。无密钥模板为仓库根目录的 `config.example.json`，实际 `build/config.json` 仅属于本地运行环境。

### 16.3 Web 配置面板、配置写回与首次引导

面板由 `src/WebUI/` 实现，HTTP 层是仓库内 vendored 的 cpp-httplib v0.53.1 单头库（`Library/httplib/httplib.h`，与 nlohmann/json 同款入库方式）。`ConfigPanelServer::run` 以独立线程运行，先 `bind_to_port` 成功后才打印“已启动”，绑定失败时日志带 `bind:port` 并每 10 秒重试，启动或监听中抛异常按同样的节奏重开；退出由看门狗观察 `running` 后调用 `Server::stop()` 完成；`buildServer` 是纯构建函数，测试用它配合 `bind_to_any_port` 起临时实例。

前端页面是仓库内 `src/WebUI/panel.html`（原始 HTML/JS 格式），CMake 在每次构建后用 `copy_if_different` 同步到可执行文件旁；`GET /` 按请求用 ifstream 现读工作目录下的 `panel.html`（与 HelpCommand 读 help.txt 同一约定），响应带 `Cache-Control: no-store`，因此改页面刷新浏览器即生效、无需重编。页面缺失分两个阶段暴露：面板线程启动时先检查文件，缺失则记录 error 日志并放弃启动（不起一个只会回 500 的空服务）；运行中文件被删则由 `GET /` 返回 500 兜底。不做内嵌兜底副本——页面是部署的一部分，缺失应显式暴露而不是静默降级。布局为侧边栏控制台：左侧按顶层配置键生成模块导航（"基础信息"固定置顶无编号，自动编号 M01…，"群聊设置"独立页固定插在第 4 个配置模块之后编为 M05，"默认人格"与"模型供应商"各为单独一组的专用入口，选中状态在配置重载后保持），右侧内容面板渲染对应分区，顶层标量（如 `schema_version`）直接渲染为行并在收集时解包。展示与分组允许解耦：`bot` 的群聊开关挪进"功能开关"模块经 mergeInto 写回；`models` 渲染为"模型设置"模块，把 `chat` 分组的模型相关参数（`default_model` 与采样四项）同画图/视觉端点合并展示，轻量模型不再单独成卡——其注册表选择框（`models.worker.model`）并入"对话模型"区，保存时归位写回 `models.worker = {model}`（端点与密钥由注册表条目提供）；`data-path` 保留原分组路径，保存时按分组分别写回；`chat` 分组展示层面只剩消息处理字段，模块名"消息处理"。"模型供应商"页是专用视图：顶部"添加供应商"主按钮；卡片头部为注册表 `describe` 标题（随输入实时更新，空值显示"未命名供应商"）加模型数统计，字段行依次为供应商名称、API 端点、API Key、API 标准（自绘下拉，原生 select 展开列表无法适配暗色主题）、模型；已选模型以 chips 呈现，"获取模型列表"经面板代理拉取端点的标准列表接口后在带搜索过滤的勾选浮层中增删（见 `src/WebUI/ModelCatalog`），端点不支持列表接口时行内报错并展开手动输入兜底。视觉能力按模型标注：chip 前的 ◉/○ 可手动切换，"检测视觉"按钮经面板代理对已选模型逐个发送极小图片请求自动标注（2xx=支持、4xx 且报错指向图片/多模态=不支持、其余=无法判定不算失败）；`Capabilities.vision` 双形态兼容——文件里的旧版布尔按整组继承读取，面板保存统一物化为按模型的字符串数组。`communication` 分区是类型驱动的专用视图（顶层渲染特例之一）——"连接方式"下拉直接选传输类型（服务器模式 / 客户端模式 / HTTP），下方仅渲染当前活动 Profile 属于该类型的字段（HTTP 再分"API 调用""事件上报"两组），`protocol`（固定 onebot）不再平铺显示、`defaults` 收进折叠的"高级参数"；切换类型时启用同类型既有档案（不存在则按默认值新建 canonical 档案），编辑叠加在原对象的深拷贝草稿上，未显示的档案与未知字段逐字保留，自动新建又未被选中的原型档案不落盘；字段写回用相对 communication 根的键数组定位（`data-target`）而非路径字符串拆分，`data-path` 仍与后端诊断路径一致以支持 422 标红；活动档案悬空或类型未知时退回通用 JSON 渲染兜底。其余分区走通用递归渲染，输入取值统一经 `valueFromInput` 转换，`collectConfig` 的回传结果与 `/api/config` 下发的结构逐字段一致；字段级有一处枚举特例：`models.drawing/vision` 的 `api_standard` 合法值只有 OpenAI/Anthropic（与 `Dock` 注册的适配器一一对应），值为二者之一时渲染为与模型供应商页相同的自绘下拉，留空或非法值仍走文本框保留原样，`collectFrom` 因此同时识别 input/textarea/select 与 `.combo` 根节点。视觉层为暗色"梅比乌斯实验室终端"主题（取自同名角色克莱茵的设定：墨色基底、薄荷绿仅作激活/聚焦点缀、实验室网格背景，网格另有指针聚光层：指针附近以薄荷绿微亮显示网格线）；版式自 2026-11-22 起导航与内容列作为一个整体在视口里居中（骨架宽度 = 导航 232 + 间隔 24 + 内容列至多 880 + 两侧留白，顶栏内容与它同宽同心），不再贴左缘；背景是动态的三层——坐标网格、指针聚光层、两团几十秒一趟缓慢漂移的光晕（只移 transform，不用模糊滤镜），顶栏、导航、保存栏是压在背景上的半透明面板（backdrop-filter），卡片保持不透明；`prefers-reduced-motion` 时光晕静止、聚光层不显示，聚光只在有精确指针的设备上启用；窄屏（< 900px）导航与保存栏恢复通栏，品牌头像为克莱茵官方立绘的面部裁切（96×96 透明 PNG，以 data URI 嵌入 CSS 变量、单份复用），容器用 ELF 核心六边形 clip-path；全部为单文件内联 CSS/SVG，无外部字体或 CDN 依赖。

首次引导由 `src/Configuration/ConfigTemplate` 实现：`main()` 加载配置前检查目标文件，不存在时生成内嵌的占位骨架（必填字段全部为可通过校验的占位值），Web 面板随之启用——绑定 `127.0.0.1:55346`（KLEIN 的九宫格键盘映射，即 `kDefaultWebUiPort`），访问令牌为随机 32 位十六进制串，只在生成的那一次完整打印（紧跟着生成，所以带 `--check-config` 首次运行也打印得到）；平时启动只打印面板地址与令牌在哪（`webui.access_token`，或它的 `from_env` 指定的环境变量）。骨架配置足以让程序以“未接线”状态运行（客户端模式 WS 空监听、空模型注册表），用户在面板补全配置后重启进入正常形态。文件已存在时一律不覆盖，包括损坏的文件。

写回核心是 `src/Configuration/ConfigWriter`，主配置流程为：读取当前磁盘 JSON（读句柄在替换前关闭——Windows 上打开中的文件会挡住 rename 替换）→ 把候选文档中仍为掩码哨兵 `__KLEIN_MASKED__` 的位置恢复为磁盘原值 → `ConfigLoader::loadDocument` 全量校验（写回比读取严格：存在 Error/Fatal，或存在任何 Type 类诊断——即加载器会丢弃或替换成默认值的值——都拒绝写盘；启动与 `#刷新配置文件` 读手改文件时 Type 诊断仍只记录为 Warning）→ 校验通过才经 `writeJsonAtomically` 原子落盘（写文件的部分是 `utils::writeFileAtomically`，默认人格也用它；自动创建父目录、0600；`rename` 失败时回退为先删旧文件再重命名——MinGW libstdc++ 的 `copy_file(overwrite_existing)` 对已存在目标同样失败，不可用；回退也失败则 Fatal 诊断并保留临时文件供人工恢复）。全程不做 SchemaConfig 反序列化写回，因此 `from_env` 引用、`literal` 形态和未知字段在往返后逐字保留。数组内元素的密钥按身份匹配恢复：有数组字段（如模型注册表的 `ModelName`）时只认数组字段相等，避免删除或重排后按位置恢复把 A 的密钥写进 B；身份匹配失败的哨兵由调用方置空并提示重新填写。模型注册表是已知例外：面板编辑模型名必然破坏数组身份，因此 `POST /api/models` 在身份匹配前先按前端带回的 `originIndexes`（每张卡片加载时的注册表原始下标）按位恢复密钥，身份匹配仅为不带该字段的旧页面兜底；`originIndexes` 用完即删、不落盘。

密钥边界：`maskSecrets` 按键名（`api_key` / `access_token` / `secret`）递归掩码，浏览器端永远拿不到明文和 secret 的原始结构；面板对密钥字段提供“留空保持原值”语义。鉴权复用 `BearerAuth`（常数时间比较），`/api/*` 统一要求 `webui.access_token`，面板页本身不含数据可匿名下发。`webui.enabled` 且令牌缺失时加载器发 FeatureDisabled 诊断并关闭面板；绑定非回环地址发 Warning/Security 诊断。

“概况”组的“缓存命中率”页只读，数据来自 `GET /api/usage?days=N`（默认 7，1–365，含今天；写得不对返回 400，用量库没打开返回 503）：时段的首尾日期，和每一天私聊、群聊各自的输入与命中（没有记录的日子补 0），取自按天累加的 `model_usage`，不带会话标识。哪些标签算私聊、哪些算群聊只写在 `Port/UsageLabels.h`：私聊回复算私聊，群聊回复与话题会话算群聊，“后续”跟着各自的标签；接口把名单交给 `ModelUsageStore` 合计，其余标签都是后台工作，照常入库但不返回，页面不认识标签，只做加法和除法。页面是私聊、群聊两张卡片，时段可选今天、7 天、30 天：上面是命中与未命中两段的环，中间写命中率，没有对话时写“—”；下面是每天一根堆叠柱，只看今天时不画，整段都没有对话时换成一句话。图是页面脚本手写的 SVG，没有外部库，宽度变了就重画。鉴权与其他 `/api/*` 相同。

“默认人格”页（#13）单独保存：`GET /api/persona` 返回 `{text, source, path, max_bytes}`，`source` 为 `file` 或 `builtin`（文件缺失或为空，`text` 是内置的那一句）；`POST /api/persona` 提交 `{text}`，去掉首尾空白后写入。为空或超过上限返回 422，不是字符串、不是合法 UTF-8 返回 400，写盘失败返回 500，都带一句 `error`。日志只记字节数。现有文件超过上限时照常显示，缩短后才能保存。

接口契约：`GET /api/config` 返回掩码后的完整配置 JSON；`POST /api/config` 提交完整候选文档，写盘前先用 `Configuration/ModelReferenceCheck` 对照当前注册表的模型名：只有本次改动了的硬引用（对比当前快照同一键的旧值）返回 422，值没变、原本就失效的降为 Warning，注册表一个模型都没有时全部降为 Warning、不拒绝，软引用进 `warnings[]`；随后校验失败（含上述 Type 诊断）返回 422 与诊断数组（severity/path/message，path 可映射到表单字段；`category` 与 `modelReference` 标记一并下发，面板据此挑出模型引用提示），成功时这批提示另记一条日志（有 Error 记 ERROR，否则 WARNING）；成功返回 reload 的 diff 列表、影响等级计数和诊断。两条保存路径（`POST /api/config` 与 `POST /api/models`）共用一把 `saveMutex`，检查、写盘、重载整段串行；保存成功时若 `warnings[]` 里有 `modelReference=true` 的提示，面板另弹一条通知（含配置键与说明，不自动消失、手动关闭），不再静默丢失。前端另有两道：数组文本框 JSON 解析失败时标红并回传渲染时的原值（不产出 null），`saveConfig` 见到标红字段即在横幅列出并中止、不发请求。`bot.aliases` 是单个名字字符串（2026-11-08 起，旧数组形态读取时取第一项并告警），走普通文本框。模型注册表走独立接口：`GET /api/models` 返回注册表路径、文件是否存在与掩码后的注册表（文件缺失时返回空骨架）；`POST /api/models` 提交候选注册表，经结构校验（Models 数组、模型名非空且全局唯一、端点非空、APIStandard ∈ {OpenAI, Anthropic}）后，再用新表里的全部模型名对照当前生效配置的引用：只有本次保存弄坏的硬引用（保存前在进程内注册表、保存后不在）返回 422、不写盘也不重载；保存前就已失效的硬引用降为 Warning 照常保存（消息说明本次保存没有修复它），软引用也并入响应的 `warnings`；新表模型名由 `registryModelNames` 取（与 `ModelRegistry::reload` 共用同一规则：有条目 `ModelName` 数组就只读它、否则读 `name`）；通过后原子写回，随后调用 `ModelRegistry::reload()` 热重载进程内副本并响应 `hotReloaded`（写盘成功但重载失败时为 `false`，旧表继续服务，需重启恢复）。另有面板代理的 `POST /api/models/available`：入参 `{api_endpoint, APIStandard, index?, api_key?}`，密钥明文优先、掩码/缺省时按 `index` 从已存注册表回退；`ModelCatalog::deriveModelsUrl` 从对话端点推导列表地址（去结尾 `/chat/completions` 或 `/messages` 拼 `/models`），curl 短超时外呼（仅 http/https、限响应大小），上游失败 502 带原因，成功返回去重排序的 `{models[]}`——该接口只读端点、不写任何文件。`POST /api/models/check-vision` 同理代理视觉探测：向指定模型发 1x1 图片多模态请求，响应分类为 `vision`/`no-vision`/`unknown` 三态（失败不算"不支持"，`detail` 带原因），恒 200 返回。`webui` 节自身四个字段在规则表中均为 `restart()`。保存成功后的重载经注入的 `ConfigReloader`（与 `#刷新配置文件` 同一入口，面板只持 `ConfigSnapshotStore` 的 const 引用）。`GET /api/config/effects`（2026-11-15 L2.e）按产品规则表逐键返回生效方式 `{"effects": {路径: "applies" | "restart"}}`，面板先取它再渲染：字段说明末尾写“保存后立即生效”或“需重启生效”，分区里的键一致时分区说明补一句；页面里的说明表不再手写生效方式（`ConfigPanelServerTests` 机检“重启”“生效”不出现在说明表里、`FIELD_HINTS` 的路径都对得上规则表）。保存后的通知按 `counts` 写“N 项已生效，M 项需重启后生效”，与规则表同源；重载失败时写“尚未生效”。旧配置里残留的 `chat.top_p` 面板不显示（`HIDDEN_KEYS`），保存后随收集从文件里消失。

### 16.4 推送门（已移除）

推送门（外部脚本经 HTTP 投递消息的入口）曾作为契约草案引入，自 2026-10-25 起运行时搁置；2026-12-09 起从主干移除（Issue #14）：`src/Push/` 模块与测试、`push` 配置节、规则表条目、首跑骨架/示例与面板字段一并删除。老配置里残留的 `push` 段按顶层未知字段发一条 Warning/Unknown（路径 `$.push`）后忽略，启动与重载照常。以后若需外部投递入口，另立契约，不原样恢复。

### 16.5 运行目录

从 `build/` 运行程序，以便相对路径正确解析。典型目录：

```text
build/
├── KleinBot_debug
├── .config.json
├── panel.html
├── source/
│   ├── Model/ModelsName.json
│   ├── soul.md
│   ├── facts.md（可选）
│   ├── image_assets/
│   └── .conversations.db
├── logs/
└── 运行日志
```

`source/facts.md` 是部署者写的“关于她自己的真实情况”（是不是机器人、声音从哪来、哪些事没有记录等），可选、不进仓库示例；`affect.enabled` 为真时群聊两条路径与判定器每次用到都现读，缺失或为空就不加，超过 4096 字节只取前面（ADR-026）。

`#帮助` 的文本硬编码于 `src/Command/HelpText.h`（独立文件，不混入命令逻辑），随源码编译进可执行文件；TTS 音频写入系统临时目录（`temp_directory_path()/kleinbot/`，Linux 为 `/tmp/kleinbot/`、Windows 为 `%TEMP%\kleinbot\`），由 transport 层在投递落定后删除，不再进入 `source/`。

可执行文件名固定为 `KleinBot`（Debug 构建的输出名为 `KleinBot_debug`），版本号、架构与短哈希不进文件名，统一通过 `--version` 查询。版本号唯一来源是 `CMakeLists.txt` 的 `project(KleinBot VERSION ...)`；`cmake/RefreshVersion.cmake` 在 configure 时和每次构建时重新生成 `generated/KleinVersion.h`，内容不变不落盘，因此哈希未变不会触发重编，commit 后也无需手动重新 configure。头文件提供 `KLEINBOT_VERSION`、`KLEINBOT_VERSION_STRING`（渠道后缀由 `KLEINBOT_VERSION_SUFFIX` 缓存变量控制，正式版置空）、`KLEINBOT_GIT_HASH`、`KLEINBOT_ARCH`、`KLEINBOT_BUILD_TYPE`、`KLEINBOT_COMPILER` 六个宏；只有 `src/Version/VersionInfo.cpp` 直接包含这个生成头（`tests/VersionInfoTests.cpp` 为校验宏本身保留包含），启动日志、帮助文本与面板改经 `VersionInfo::versionString()` / `gitHash()` / `buildType()` 取用，短哈希变化只重编这一个编译单元；构建时间使用 `__DATE__`/`__TIME__` 编译期宏（由 `VersionInfo::formatBuildTime` 重排为 `YYYY-MM-DD HH:MM:SS`），不进头文件，避免每次构建触发重编。

短哈希取 `git rev-parse --short HEAD`；存在已跟踪文件的未提交修改时（`git diff-index --quiet HEAD --` 检测，未跟踪文件不算）追加 `-dirty`；无 git 环境回退为 `unknown`。架构由 `CMAKE_SYSTEM_PROCESSOR` 归一化得出（`x86_64`/`i686`/`arm64`/`arm`），该变量为空的手动交叉配置回退到编译器 `-dumpmachine` 三元组前缀。

`--version` / `-V` 命令行参数打印版本号、git 提交、构建时间、构建类型、编译器、运行时 libc 版本与架构后直接退出，不初始化配置与网络；libc 版本在 glibc 环境下经 `gnu_get_libc_version()` 运行时查询（反映实际运行环境而非构建机），其他平台显示 `N/A`。实现位于 `src/Version/VersionInfo`，启动日志、帮助文本与面板的版本行统一经 `VersionInfo` 的访问函数消费同一组宏，源码不手写版本字符串。源码使用带 `CONFIGURE_DEPENDS` 的 glob 收集，CMake 会在构建阶段检查新增或删除的 `.cpp`。

Windows 当前正式支持带 POSIX 线程模型的 MinGW-w64，并通过 `windows-mingw-debug`、`windows-mingw-release` 公共 Preset 构建。Windows 默认启用 `KLEINBOT_USE_BUNDLED_DEPS`：使用仓库内经 `bcp asio beast` 生成的 Boost 1.91.0 最小头文件归档，配置阶段下载并校验 SQLite 3.53.3 amalgamation 和 curl 8.21.0 源码，curl 只启用 HTTP/HTTPS 并使用 Schannel。Release 默认静态链接 MinGW 的 GCC、C++ 和 pthread 运行时，最终 EXE 只保留 Windows 系统 DLL 依赖。

Linux Preset 默认关闭 bundled dependencies，继续通过 `find_package` 使用系统 Boost、curl 和 SQLite。`CMakeUserPresets.json` 仅用于开发者本机覆盖，并已被 Git 忽略；正常构建不要求用户创建该文件。

### 16.6 便携发布包（规划）

Linux 发布优先采用“可执行文件 + 私有动态库目录”的便携发布方式，而不是直接追求 glibc 全静态单文件。该方案的目标是让用户解压后直接运行，同时降低不同发行版缺少 curl、SQLite、OpenSSL 等运行库造成的启动失败。此能力当前尚未接入 CMake 和 CI，不能表述为已经支持。

规划中的发布目录：

```text
KleinBot/
├── KleinBot
├── panel.html
├── lib/
│   ├── libcurl.so.*
│   ├── libsqlite3.so.*
│   └── 其他经审计的间接依赖
├── licenses/
│   └── 各第三方组件的许可证文本
├── THIRD_PARTY_NOTICES.txt
├── THIRD_PARTY_SOURCES.txt
├── config.example.json
└── source/
    ├── Model/
    └── soul.md
```

发布版应设置运行时搜索路径为 `$ORIGIN/lib`，使程序优先加载发布目录中随包提供的动态库。项目自身的 `kleinbot_core` 继续静态链接；可评估静态链接 `libstdc++` 和 `libgcc`，但 curl、OpenSSL、SQLite 及其间接依赖优先以独立动态库分发，便于替换、升级和满足 LGPL 类许可证的动态库替换要求。

打包流程必须从受控构建环境收集依赖，不能直接复制开发机上的 `.so` 后发布。发布前至少执行：

1. 使用 `ldd` 或等价工具生成最终运行依赖清单；
2. 记录每个库的准确名称、版本、来源和许可证；
3. 仅复制允许再分发且确实需要的运行库；
4. 为 MIT、BSD、Apache、LGPL 等依赖附带对应许可证和版权声明；
5. 对要求提供源码或源码获取方式的依赖，保留对应版本源码包或有效说明；
6. 验证动态库保持为可替换文件，不把 LGPL 依赖无审计地静态合并；
7. 在最小化、无开发依赖的 Linux 环境中验证启动、DNS、TLS、SQLite 和 WebSocket。

配置文件、API key、QQ 标识、SQLite 数据库、用户图片和生成媒体不进入通用发布包。发布包只提供配置模板和空资源目录，实际机密由部署者写入。若后续需要完全一致的运行环境，可额外提供 Docker 镜像；完全静态单文件仅作为独立实验方案，不作为当前默认发布策略。

## 17. 日志和可观测性

`Log` 采用单例 + 队列 + 专用线程（pimpl：`Log.h` 只暴露接口，文件、队列、锁与后台线程藏在 `Log.cpp` 的 `Log::Impl` 里）。`warning`、`error`、`fatal` 进入文件队列，`info` 和 DEBUG 主要输出终端；DEBUG 日志只在 `DEBUG` 宏下编译。

日志文件位于当前工作目录的 `logs/`，按日期命名。消息超过最大长度时在字符边界上截断。

**聊天原文、模型输出、令牌不进标准输出与日志（#46）**：INFO 及以上只写能定位问题的派生信息——会话种类与号码、消息编号、字数（UTF-8 码点）、原因。INFO 虽然不进日志文件，但标准输出常被重定向到文件，所以同样受限。

- 两个公用的写法在 `Log/LogText.h`：`charCount(正文)` 写“N 字”；`reasonOf(异常)` 写异常原因，去掉 JSON 解析异常附带的那段输入，行列号与错误种类保留。
- 原因文字本身会引用原文的两处，写日志时另有说法：说话方式没收的原因（`KnowledgeGuard::reasonForLog`）、行为计划不合格的原因（`BehaviorPlan::errorForLog`）；给她、给部署者看的和存进库的不变。
- 有意保留的例外：主动消息里声明了 `logText` 的来源（目前只有自检提醒，正文是程序写的故障说明，ADR-043）；供应商返回的报错说明（经 `HealthAggregator::sanitizeDetail` 抹掉疑似密钥、截到 200 字，排查模型故障要靠它）；`LOG_DEBUG` 里的模型往返原文（只在 `DEBUG` 宏下编译，生产环境不要用 DEBUG 构建）。
- `tests/log_privacy_test.py` 机检（ctest `LogPrivacyPython`）：`src/` 里不直接写标准输出，日志里不直接拼已知装原文或令牌的字段与异常的 `what()`，放行的地方逐条写理由。它只看语句的写法，先存进别的变量再拼进日志的查不出来，要靠评审。

当前没有结构化 trace ID、请求耗时指标、队列长度指标、模型费用指标或健康检查接口。模型用量有按天的累计与 14 天的按次明细（§10.9），面板的“缓存命中率”页只看私聊与群聊的输入和命中；不折算费用。

## 18. 安全和数据边界

当前必须遵守：

- 不把 API key、QQ ID、SQLite、图片和音频提交到仓库；
- 通过 `user_id` 对 conversations 和 memories 做 SQL 隔离；
- 工具只能通过注册表暴露，模型不能直接执行任意 C++ 函数；
- SQL 使用 prepared statement，LIKE 通配符被转义；
- 群消息默认需要 @ 机器人，降低误触发；
- 管理命令在注册层层校验管理员 QQ；
- Web 配置面板默认仅绑定回环地址，`/api/*` 使用常数时间 Bearer 校验，密钥值以掩码哨兵下发且写回统一经过完整校验与原子替换；
- 传输层断线或监听失败后等待并重试，避免忙循环；
- WebSocket Token 不写入连接成功或认证失败日志；
- 退出时等待工作线程，避免数据库和服务对象被提前析构。

已知安全缺口：

- 配置文件读取侧没有权限检查，密钥仍以明文或环境变量引用形式存放（Web 面板写回时会把文件权限收紧为 0600，但手工编辑的既有文件不受影响）；
- 网络连接的超时、证书和 URL 白名单策略不完整；
- 图片 URL 下载存在 SSRF、超大文件和恶意内容风险；
- 日志在 DEBUG 下可能输出完整请求和响应；
- 工具参数 schema 依赖模型返回，缺少更严格的大小和字段限制；
- SQLite 数据没有备份、加密或按用户导出/删除审计。

### 18.1 群资产边界（ADR-019，2026-10-28）

- 群里的图片（任何人发的、她生成的）只存 `group_image_assets` 与 `image_assets/group/<group_id>/`，24h 或每群 300 张淘汰，文件随之删除；不进 `image_assets`（个人永久库）、不进 `conversations`（除占位符文本）、不进长期记忆。
- 图片工具在群聊按 `ToolContext.shared_scope_id` 先查群库，再查**触发者本人**的个人库；他人的个人资产在群里不可见。会话拆分打开后，触发者本人的个人库只能按 `asset_id` 取（ADR-050）。
- 瞥视描述（R1.1，ADR-020）是派生文本：只落 `group_messages.text` 的图片占位符内，随群缓冲 24h/每群 300 条淘汰，不另建表、不进长期记忆、不进个人库、不写日志（仅 Debug 构建的 LOG_DEBUG 会打印）；视觉模型输出按不可信数据清洗后作为数据写入。
- 功能对等但存储不对等，是设计而非缺陷（见 v2.4.2 重规划（内部笔记） 硬规则 7 与 R1.0）。


## 19. 架构不变量与强制约束

本节是后续迭代的强制约束。除非经过明确设计评审并同步修改本文档，否则不得破坏。这些不变量背后的总原则见[设计哲学](design-philosophy.md)；出现本节没有覆盖的情况时，按它裁决。

### 19.1 命令匹配和执行结果必须分离

**不变量**：`std::optional<CommandResult>` 只表达“是否有命令匹配”，`CommandResult` 的内容表达“命令执行后要回复什么”。

禁止恢复 `handled` 一类同时承载两种语义的字段。历史上命令执行失败时返回 `handled=false`，导致已经匹配的命令错误地继续进入 LLM 兜底，出现一次消息被两套逻辑处理的问题。

正确语义：

```text
nullopt                         = 没有命令匹配，可以进入普通聊天
CommandResult{错误提示}        = 命令已匹配，但执行失败，到此结束
CommandResult{正常语义消息}    = 命令已匹配且执行成功，到此结束
```

### 19.2 权限校验必须集中

管理员权限由 `Command::requiresAdmin()` 声明，由 `CommandRegistry` 统一执行。禁止每个管理员命令自行读取 `MANAGER_QQ`，否则容易出现：

- 新命令忘记校验；
- 不同命令的拒绝文案和逻辑不一致；
- 权限规则修改需要全局搜索；
- 命令在单独调用时绕过校验。

如果未来出现多角色权限，应扩展注册表或独立授权服务，而不是把判断重新散落到命令类。

### 19.3 业务层必须返回语义消息

Command 和聊天编排不得直接拼 CQ 码、OneBot envelope 或 WebSocket payload。它们只能产生 `TextMessage`、`ImageMessage`、`MusicMessage`、`VoiceMessage` 等语义对象。

协议细节只能存在于 `Protocol/*` 下的协议适配器：

- `base64://`、`file:///` 前缀由 `OneBotMessageEncoder` 添加；
- `send_group_msg` / `send_private_msg` action 由 `OneBotMessageEncoder` 添加；
- OneBot message segment 数组由 `OneBotMessageEncoder` 构造；
- JSON 转义由 `nlohmann::json` 处理。

这条约束防止命令重新绑定 QQ 协议，也避免手工字符串拼接引入转义和注入问题。

### 19.4 `Message` 只做入口适配和输出决策

`Message` 允许负责：

- OneBot 事件分类；
- 命令优先、聊天兜底的路由；
- 群聊/私聊发送目标选择；
- 是否需要 TTS 的最终输出决策；
- QQ 图片 URL 等入口特有信息的转换。

`Message` 不应重新承担：

- 用户 map 和上下文更新；
- 模型注册文件解析；
- Function Calling 循环；
- SQLite SQL；
- 长期记忆提取策略；
- 供应商请求 JSON；
- 命令具体业务。

新增功能若不断向 `Message.cpp` 添加状态和业务分支，应优先判断是否应该新增 Command、应用服务或端口适配器。

### 19.5 `ChatService` 是模型对话唯一编排点

普通对话、工具循环、回复写回和长期记忆入队应由 `ChatService` 协调。命令、定时任务或新入口不得复制一套“构造 history → 调 Dock → 解析错误 → 写回会话”的流程。

例外是明确的无状态能力，例如看图工具与群聊瞥视直接调 `Dock` 的视觉接口，但它们不应偷偷修改聊天 history。未来若视觉进入多轮上下文，应先设计应用层多模态消息模型，而不是在 `Message` 中直接 append 文本占位。

### 19.6 用户会话只能由 `UserSessionService` 修改

`Person`、用户 map 和 `user_chatHistory` 的写操作必须通过 USS。其他模块不得长期持有 `Person&`、map iterator 或 history 引用。

原因：

- USS 的 mutex 是会话一致性的唯一入口；
- 用户懒加载、默认值和 SQLite 同步都发生在 USS；
- 绕过 USS 会造成内存与数据库分叉；
- 返回内部引用会在 map rehash、reset 或并发写时失效。

USS 的所有 public 方法默认必须加锁。需要方法组合时，新增 private `...Unlock` helper，由已经持锁的 public 方法调用；禁止 public 方法互相调用导致重复加非递归 mutex 后死锁。

### 19.7 原始历史、上下文窗口和工具回合不得混为一体

三类历史必须保持不同语义：

1. `user_chatHistory` / `conversations`：只保存用户和最终助手回复；
2. `buildChatRequest` 生成的 context window：从原始历史裁切出的临时模型输入；
3. tool rounds：当前请求内部的 assistant tool call 和 tool result。

**铁律：工具回合不得写入 `user_chatHistory` 或 `conversations`。**

原因是 OpenAI 协议要求 assistant 的 `tool_calls` 后必须紧跟对应 `tool_call_id` 的 tool 消息。当前 slicing 可以按时间和数量从任意边界切断。如果工具回合被持久化，后续裁切可能留下孤立的 assistant/tool 消息并触发 API 400，同时瞬时工具结果会污染长期对话。

如果未来确实要持久化工具证据，必须同时设计“不可拆分的逻辑轮次”、事务写入、裁切原子性和供应商间格式归一化，不能只把 tool message append 进现有表。

### 19.8 会话写回必须增量写穿

聊天成功后的用户消息和最终助手回复通过 `appendMessage` 增量追加。禁止恢复以下模式：

```text
getChatHistory() → 复制整个 vector → push_back → updateChatHistory() 覆盖
```

旧模式的问题：

- 并发消息会发生丢失更新；
- 每轮复制全部历史，复杂度随历史增长；
- 很难精确映射 SQLite 自增 ID；
- 写回点分散，不利于维持内存/数据库一致性。

`getChatHistory` 和 `updateChatHistory` 两个接口已删除（#57），不要为了整段覆盖把它们加回来。

### 19.9 持久化失败不得拖垮主聊天

SQLite 是增强能力而不是机器人启动和回复的唯一命脉：

- 开库或升级表结构失败：记录错误，出问题的那个模块降级，对话退化为纯内存；
- append 失败：内存回复继续，只损失该条持久化；
- load 失败：这次从空历史开始，库里的行和起点不动；
- recall 失败：别处也没找到时告诉模型这次没能读全，不说没找到；
- memory 提取失败：原始对话仍保留，不影响当前回复。

这条约束不表示可以静默忽略数据错误。所有降级必须记录可定位日志，未来还应增加健康状态和告警。

### 19.10 模型端口契约是跨适配器宪法

`ChatRequest`、`ChatResponse`、`VisionResponse` 和 `ImageResponse` 是所有供应商适配器共享的契约。修改这些结构的成本高于新增一个适配器。

修改契约前必须回答：

- OpenAI 和 Anthropic 是否都能表达该语义；
- 不支持的供应商如何显式降级；
- role、tool call、finish reason 和 token 统计如何归一化；
- 旧适配器能否继续编译；
- `ChatService` 是否仍不需要供应商分支；
- 新字段是请求级、消息级还是调用期上下文；
- 是否会改变持久化格式或上下文裁切。

禁止在 `ChatService` 中通过 `if (api_standard == "OpenAI")` 修补适配器差异。供应商阻抗必须在 adapter 内吸收，无法吸收时通过统一 response 明确返回“不支持”。

### 19.11 模型适配器不得访问用户和 QQ 状态

适配器只接收 `ChatModel`、模型名称和统一请求 DTO。不得读取 `MANAGER_QQ`、group ID、用户人格 map、OneBot 消息或长期记忆数据库。

用户 ID 等调用期信息如工具确有需要，通过 `ToolContext` 传入 Tool；不要把用户 ID 构造注入到全用户共享的 Tool 实例。

### 19.12 所有共享队列操作必须原子化

禁止恢复 `empty() → front() → pop()` 三个公开操作的组合。这个模式在多线程下存在 TOCTOU：检查后队列状态可能变化。

正确接口是单次加锁的 `try_pop()`：

```text
lock → 判断 empty → move front → pop → unlock
```

同理，定时任务必须通过 `popDue(now)` 在单次加锁内原子完成“批量取出全部到期事件、删除或滚动到下一次”，不能向外暴露裸 map 或分离的检查/删除方法。

### 19.13 不新增 detached 业务线程

每条消息曾经通过独立线程处理，难以限制并发、追踪异常和等待退出。当前统一进入 `KeyedTaskScheduler`；禁止绕过它重新创建每消息线程。

新后台工作必须满足：

- 有明确拥有者；
- 有停止标志或关闭接口；
- 析构或主退出路径能够 join；
- 异常不会穿出线程函数导致 `std::terminate`：由 `utils/StepGuard` 保证，长驻线程的每个独立步骤（一项周期检查、一条提醒、队列里的一个任务）都要经过它的 `run`。任何类型的异常只跳过这一步，记一条带“哪条线程的哪一步”的 ERROR，同一步骤 5 分钟内的后续失败只计数；失败过的步骤跑成功、且 5 分钟没再失败时记一条 WARNING 说明已恢复。每条线程自己持有一份，不做成单例。目前主循环（`Message/InboundLoop`）、消息执行器的线程（`Message/InboundHandler`，每条线程一份）、定时、渲染执行器、瞥视、长期记忆、回想、配置面板都在用；它只兜住意料之外的异常，不重试，可预期的失败仍由各步骤自己处理。有人在等回应的步骤，除了跳过还要交代一句：处理一条消息出错而什么都没发出去时回固定的出错提示，一批消息交不给执行器时回“系统繁忙”；
- 外部 JSON（模型、协议端、第三方接口、手写的注册表）的标量字段经 `utils/JsonRead` 读：键不存在、值是 null、类型不符、父节点不是对象都给默认值，不抛异常；读得出时与 nlohmann 的 `value()` 结果相同。例外是默认值等于“成功”的字段（协议端 HTTP 响应的 `retcode`、投递回执的 `status`）：写了却读不出按失败或 `unknown`，不用默认值；
- 队列和资源在停止顺序上有文档；
- 不捕获生命周期不确定的裸引用。

### 19.14 不新增单例或隐藏服务定位

历史重构的核心目标之一是移除 `Message` 内部临时创建或全局查找服务。新服务默认由 `main` 创建并注入。

允许继续使用的旧单例是兼容妥协，不构成新增单例的先例。新增单例会造成：

- 依赖在构造函数上不可见；
- 测试无法替换；
- 初始化和析构顺序不透明；
- 多实例或多配置运行困难；
- 线程安全责任模糊。

### 19.15 配置热更新不得虚标能力

一个键只有真的接通了应用动作，才能标成实时生效（ADR-023）。这条由类型保证：规则表里生效方式只能由 `restart()` 与 `applies(应用函数)` 两个工厂产生（过渡期的 `notYet` 已于 L2.e 清零删除），只有 `applies` 能产生 Dynamic，而它的参数是函数引用、传不了空指针；重载反馈与面板的字段说明都按规则表如实写“已生效 / 需重启”，不把快照发布说成运行实例已经更新。候选配置必须先完整加载和校验，再生成 `ConfigDiff`，最后整体发布；应用只在发布成功之后进行，只替换活值快照，不会失败。

运行时生效的唯一方式是活值：模块只持 `const Live<T> &`，每次操作开头取一份不可变快照、之后都用这一份，不把配置值再存回成员；需要按配置维护派生状态时比较快照指针，变了就在自己的锁内重建。禁止业务模块包含 `Bootstrap/` 或 `Configuration/`、持有全局可变配置、自行给配置加 setter 或注册回调。**现状（L2.e，2026-11-15）**：`UserSessionService`、`ChatService`、`Voice`、`MemoryService`、`Dock` 的两个适配器、`TavilySearchProvider`、`WebSearchAction`、`WebFetchAction`、`GlanceService`、`GroupContextService`、`EngagementService`、`Message`、`DecisionRecorder` 与策略外壳已改持各自的 `const Live<T> &`（不保留按值构造的重载），三个专用端点来源与 judge 的调用目标在调用时取活值；规则表里带应用函数与只能重启的行数见[卷04 §5 规则表与影响等级](tech-max/04-配置系统.md#规则表与影响等级configrulescpp-全表)。开关类对象用稳定外壳（ADR-023 ④），运行时不建也不销对象与线程。

### 19.16 删除语义必须跨层一致

任何“删除对话”“重置用户”“忘记事实”功能都必须回答并同步处理：

- 内存 history；
- `conversations` 原始行；
- `memories` 长期记忆；
- pending memory batch；
- 正在执行的 memory extraction；
- 未来引入的图片元数据和磁盘文件；
- 用户人格、模型和语音配置是否属于删除范围。

只删除其中一层会产生幽灵上下文、记忆复活、孤儿文件或 UI 与数据库不一致。

## 20. 并发模型与锁约束

### 20.1 共享状态清单

| 共享状态 | 保护机制 | 主要访问线程 |
| --- | --- | --- |
| `InboundMessageQueue` | 实例内 mutex | 活动入站传输、主线程 |
| 活值快照指针（`LiveSettings` 的各 `Live<T>`，ADR-023） | 各自的 mutex：叶子锁，只在取、换指针时短暂持有，不与任何业务锁嵌套；一次“重载并应用”由 `ConfigReloader` 的 reloadMutex 串行 | 写：重载入口（面板请求线程、执行 `#刷新配置文件` 的消息 worker）；读：消息 worker（对话、工具、@ 回复、会话轮）、记忆与瞥视的后台线程、模型调用与联网请求所在线程，各在一次操作开头取快照、都不持业务锁；写：另有 `AdminControlAction` 改语音总开关（L1.c） |
| `OutboundMessageQueue` | 实例内 mutex | 消息工作线程、定时线程、渲染执行器、活动出站传输 |
| 消息执行器与渲染执行器各自的 lane、ready key 和任务计数 | `KeyedTaskScheduler::mutex + condition_variable` | 主线程（消息）、定时线程（渲染）、动态 Worker |
| 用户 map 和会话 | `UserSessionService::mutex_message` | 多个消息工作线程 |
| Conversation SQLite connection | `ConversationStore::dbMutex` | USS、Recall、MemoryService |
| Memory SQLite connection | `MemoryStore::dbMutex` | memory worker、reset/undo 路径、recall |
| Memory pending 与正在提取的那一批 | `MemoryService::queueMutex` | 消息工作线程、memory worker、reset/undo |
| 撤回、重置与后台提取的先后 | `MemoryService::undoMutex`（memory worker 只在写请求、收结果时持有，等模型时不持有） | memory worker、reset/undo |
| 瞥视队列与 stopping | `GlanceService::queueMutex + condition_variable`（预算历史与去重表仅 worker 线程访问，无锁） | 消息工作线程（observe 入队）、瞥视 worker |
| 回想队列与 started/stopping | `ReflectionService::queueMutex + condition_variable`（按群去重：每群至多排一次） | `pollingThread`（`pump` 入队）、执行 `reflect_now` / `tidy_guidance` 的消息工作线程、回想线程 |
| 忘掉一个群与写回结果的先后 | `ReflectionService::forgetGate`（`utils/ForgetGate`）；没写进库的进度另由 `progressMutex` 护着（叶子锁） | 执行 `forget_guidance` 的消息工作线程、回想线程、`pollingThread`（推地板） |
| 认识账本连接与打开状态 | `KnowledgeLedger::mutex`（读写与 `open()` 都在锁内；`apply` 的代码校验与依据核对在取锁之前做完，锁内不碰决策库） | 消息工作线程（账本工具、@ 路径取用）、群 lane（会话轮取用）、`pollingThread`（回想到期判断）、回想线程 |
| 人物卡缓存 | `PersonCards` 的 mutex（只护缓存；读写库经记忆库自己的 `dbMutex`） | 消息工作线程、群 lane |
| 群卡缓存 | `GroupCards` 的 mutex（只护按群的缓存；调后端读写库时不持它，库经记忆库自己的 `dbMutex`） | 消息工作线程（@ 回复、写群卡工具、`forget_guidance`）、群 lane、回想线程 |
| 群缓冲镜像 | `GroupContextStore::mutex`（SQLite 写在锁外） | 消息工作线程、定时线程、群 lane、瞥视 worker（findText/updateText） |
| 模型用量连接 | `ModelUsageStore::dbMutex`（叶子锁：持有时除日志队列锁外不取别的锁） | 全部会调模型的线程（写）、面板线程（读）、定时线程（清理明细） |
| 定时提醒队列与 reminders 连接 | `ReminderService::queueMutex` + `ReminderStore::dbMutex` | 消息工作线程（工具调用）、定时线程（取出）、渲染执行器（放回重试）、传输线程（回执） |
| 主动消息出口的队列 | `OutreachOutbox::queueMutex_`（只护入队、取走整批与把未发完的放回队首；`flush` 先 swap 再在锁外处理） | 任意线程 `post`（模型 worker、事件 worker、定时线程）；定时线程 `flush` |
| 主动消息出口的去重与每小时计数 | `OutreachOutbox::stateMutex_`（叶子锁：只护 (来源,主题)→上次发送时刻与冷却、计入上限的发送时刻表、名额耗尽告警位，锁内不做渲染、不发消息） | 定时线程 `flush`、渲染执行器（没写成时退还名额与冷却）；`post` 不取它 |
| 主动消息出口的记录环与序号 | `OutreachOutbox::recordsMutex_`（叶子锁：只护 `nextSequence_` 与 50 条记录；发消息的端口调用在锁外） | 定时线程与渲染执行器（写记录）、传输线程（`onReceipt` 回填）、任意读 `recent` 的线程 |
| 健康汇总器的窗口与冷却 | `HealthAggregator::mutex`（只护 `(来源, 对象)` 的样本与状态；上报与 `collect` 都在锁内做完数值判断，锁内不渲染、不发消息） | 任意 `report` 线程（模型 worker、传输线程、定时线程）、定时线程 `collect` |
| 健康档案与出口来源声明 | 两个注册表各自的 mutex（启动期写、之后只读；`find` 返回副本） | 组合根（注册）、各上报方与出口（读取） |
| 日志队列 | `Log::Impl::mutex_ + condition_variable` | 所有线程、日志线程 |
| `running` | `std::atomic<bool>` | 主线程及长生命周期线程 |
| 退出信号编号 | `sig_atomic_t` | 信号处理器、主线程 |

### 20.2 当前锁顺序

主要路径采用以下顺序：

```text
USS mutex
  → ConversationStore dbMutex
```

```text
USS mutex（撤回、重置）
  → MemoryService undoMutex
  → queueMutex，或 ConversationStore / MemoryStore / LearningBacklog 的 dbMutex（这几把互不嵌套）
```

Memory worker 的重要规则：

- 在 `queueMutex` 内只选择并移出 batch；
- 释放 `queueMutex` 后再执行耗时模型调用；
- 持有 `queueMutex` 时不碰数据库；
- 写请求与收结果时持有 `undoMutex`，等模型回复时不持有；它不反过来取 USS 的锁。

禁止在持有全局会话锁时执行外部 HTTP 请求。当前聊天路径会在 `buildChatRequest` 返回后释放 USS 锁，再调用模型，这是必须保持的行为。

回想写认识（ADR-030）不嵌套存储锁：`KnowledgeLedger::apply` 先在锁外做完代码校验（依据核对器读决策库，取放 `DecisionStore.mutex`），再取 `KnowledgeLedger.mutex`、`BEGIN IMMEDIATE`，事务里只用校验结果。`DecisionStore.mutex` 与 `KnowledgeLedger.mutex` 都是叶子锁：持有时除日志队列锁外不取别的锁；决策库从不回调账本。两者在同一个 SQLite 文件上：账本持写锁期间不取决策库锁，写记录的一方至多等账本这次事务提交（`busy_timeout` 5 秒内），见 tech-max 卷22 §4。回想写群卡（ADR-036）在账本 `apply` 返回之后，只取放群卡缓存锁与 `MemoryStore.dbMutex`，不与账本锁嵌套；`forget_guidance` 按群清除时依次清账本、积压、群卡，三步互不嵌套。这两件事各自整段在 `ReflectionService::forgetGate` 里做：它是最外层的锁，持有时可以取上面这些锁，持有上面这些锁时不取它；模型调用在它之外。

### 20.3 并发消息语义

`KeyedTaskScheduler` 以 `user_id` 作为 lane key。每个 key 同时最多执行一个任务，任务完成后才把该 key 的下一项重新放入 ready queue，因此同一用户保持提交顺序；不同用户的 key 可以被不同 Worker 同时处理。调度器每轮只执行一个 key 的一项任务再重新排队，避免单个用户长期占用 Worker。

任务总数受程序内部定值限制（`1024` 条，不开放配置）；容量包含已接收但尚未完成的任务。队列满时主循环不阻塞通信线程，而是拒绝新任务、记录警告，并仅对原本会被处理的消息回复“系统繁忙”。

未配置 `chat.worker_threads` 时启用自动模式：初始 Worker 数为 `hardware_concurrency()`，探测失败时使用 `4`；最大 Worker 数为初始值的 4 倍。独立用户 lane 超过空闲 Worker 数时扩容，额外 Worker 空闲达到内部定值 30 秒后缩减，但不会低于初始值。显式配置 `worker_threads >= 1` 时初始值等于最大值，并关闭动态扩缩容。

### 20.4 关闭语义

`KeyedTaskScheduler::shutdown()` 会拒绝新任务，丢弃各用户 lane 中尚未开始的任务，只等待已经被 Worker 取出的活动任务退出，然后 join 当前及已缩减的 Worker。活动模型请求会先收到进程停止状态并主动取消，因此退出不会继续处理用户积压消息，也不会把取消产生的空响应当作 JSON 错误。`MemoryService::shutdown()` 同样会清空 pending batch，不再提取尚未处理的记忆。`GlanceService::shutdown()` 丢弃尚未处理的瞥视任务（不写"未看"标记），进行中的视觉调用经 `CurlRequestControl` 取消，worker 返回后看到 stopping 不写回。`ReflectionService::shutdown()` 丢弃排队的群并 join 回想线程；进行中的回想模型调用同样被取消，这次回想不写反馈与认识、游标不动。

这种差异必须保留在文档和产品预期中：

- 用户已经得到回复的原始对话仍在 SQLite；
- 最后几轮长期记忆可能尚未提取；
- 重启后不会自动扫描 conversations 补提取；
- 若要保证记忆不丢，应先持久化 extraction job，而不是简单在 shutdown 中同步调用模型。

## 21. 历史问题档案与防回归规则

| 历史问题 | 造成的后果 | 当前修复 | 防回归规则 |
| --- | --- | --- | --- |
| `Message` 上帝对象同时做命令、会话、模型、语音、协议输出 | 修改一点影响全局，难测试和扩展 | 拆出 Command、USS、ModelRegistry、ChatService、SenderPort | 新业务优先进入独立服务，禁止把状态重新塞回 `Message` |
| Command 的 `handled` 混淆匹配和成功 | 命令失败后错误进入 LLM | `optional<CommandResult>` | 匹配状态和业务结果永远分开 |
| 命令直接生成 CQ 码 | 命令绑定 QQ，转义复杂 | `OutboundMessage + MessageSenderPort` | 业务只返回语义对象 |
| 手工拼 JSON | 双重转义、非法 JSON、维护困难 | 全面使用 `nlohmann::json` | 新 JSON 禁止字符串模板拼接 |
| `GeneratePictureCommand` 自建 Dock | 隐藏依赖、配置和生命周期分叉 | 构造注入共享 `Dock&` | 长生命周期服务由组合根创建 |
| 模型配置使用难读的 pair/vector | 字段位置易错 | `ChatModel` 明确命名 | 不回退无名 tuple/pair 表达领域配置 |
| 临时 `lock_guard` 立即析构、pending 用错锁、front 漏锁 | 数据竞争、未定义行为 | 原子 try_pop 和独立 mutex | 不暴露分离 empty/front/pop API |
| 每消息 detached thread | 无并发上限、退出时对象悬空 | 按用户分片、有界且可伸缩的 `KeyedTaskScheduler` | 新线程必须可停止、可 join、有拥有者；消息任务不得绕过调度器 |
| 语音判断散落在回复函数 | 重复判断和职责混乱 | 输出阶段统一判断 | 模型回复函数只返回文本/结构化响应 |
| tool 回合进入长期 history 的潜在设计 | slicing 可能制造孤儿工具消息 | tool history 仅在 request bundle | 工具回合禁止 append/persist |
| 整段 history 读改写 | 并发丢更新、O(n) 复制 | `appendMessage` 增量写穿 | 主路径只能增量追加 |
| admin seed 未走懒加载 | 内存和 SQLite 历史分叉 | public ensure 委托 Unlock loader | 所有首次创建用户必须走同一入口 |
| recall 无 LIMIT | 大历史可能无限回灌 | 最近 30 条限制 | 所有召回必须有硬上限 |
| reset 只清内存 | 重启后历史复活 | 同步清 conversations 和 memories | 删除功能必须列出跨层影响 |
| 后台提取与 reset 竞争 | 已删除事实被重新 upsert | 记下正在提取的那一批，撤回、重置时作废；写结果与撤回互斥 | 任何异步派生数据都要有版本/取消语义 |
| 配置叶子键扁平化 | 不同分类同名键会覆盖 | 已以 Schema v1、Schema DTO、Bootstrap 映射和模块 Options 根治 | 不恢复字符串键、全局配置或向核心传递 `RuntimeSettings` |
| 运行时刷新无锁 | map/vector 数据竞争 | 当前未根治 | 修复前不扩大 refresh；目标是不可变快照原子交换 |
| `std::map<timestamp,...>` 存提醒 | 同一秒多提醒 insert 失败 | 当前未根治 | 迁移为唯一事件 ID 或 `multimap` |
| 图片下载不设上限 | SSRF、内存耗尽、超时 | 时限 30 秒、大小 20MB 已限（#41），格式按文件头认（#42），SSRF 未根治 | 上线外部 URL 能力前必须补安全限制 |
| 会话轮把无工具调用的非空 content 当成发言（"宽容规则"，2026-09-16 起） | 她写给自己的旁白被发进群（截至 2026-11-14，主动轮 459 条里 5 条） | 会话轮只认工具调用里的话，判定唯一实现 `Application/EngagementTurn`（L3 护栏，2026-11-14） | 会话轮发言只取 `group_say` 的 text 与离场的 final_text，不得恢复"content 非空即说话"；`EngagementTurnTests` 与 `EngagementTests` 的裸文本用例守住 |
| 配置重载发布语义校验失败的候选：`ConfigSnapshotStore::reload()` 先把诊断移进结果再调 `canStart()`，后者只剩“config 非空”一个条件（该函数 2026-07-26 引入时就是这个写法，2026-11-15 发现） | 手改 `.config.json` 出错（如缺 `bot.id`、档案 `path` 不以 `/` 开头）后 `#刷新配置文件` 仍发布坏快照、返回 success=true、反馈“已刷新”，只有 JSON 解析失败或文件打不开才被拒绝；面板保存有 `ConfigWriter` 严格校验在前，不受影响 | 先判 `canStart()` 再移动诊断（L0.d）；失败时诊断完整带回、旧快照不变、差异为空 | `ConfigSnapshotStoreTest.KeepsCurrentSnapshotWhenParsedCandidateHas{Fatal,Error}` 用能解析但不合格的候选（不能只用解析失败的候选测“不发布”）；`ConfigReloaderFixture.ParsedButInvalidCandidateAppliesNothing` 钉住这类候选不触发应用 |

历史问题档案的用途是防止“代码看起来更短”但重新引入过去已经付出代价解决的问题。重构时如果删除某个抽象，应先确认它是否对应表中的历史故障。

### 21.1 小债务设计登记

本表不是立即执行清单，而是每项低利息债务的“未来应该怎么还”。只有达到触发条件，或该债务开始影响可靠性、开发速度和测试能力时，才启动对应改造。

| ID | 当前债务 | 触发条件 | 目标设计 | 推荐迁移路径 | 暂不做的理由 |
| --- | --- | --- | --- | --- | --- |
| DEBT-004 | `InboundMessage` 仍包含 QQ 群/私聊和数字 ID 假设 | 接入 Milky/Satori 时出现字符串 ID、频道或公会语义 | 从多个协议能力交集演进 target/source identity | 新协议先实现 decoder；只有真实字段无法映射时再扩展 variant 或适配器上下文 | 避免在只有 OneBot 实现时凭空设计通用平台模型 |
| DEBT-005 | `ConversationStore` 没有存储端口 | 出现第二个存储后端、内存测试替身或远程存储 | `ConversationStorePort` | 先冻结 USS 需要的最小方法集合；SQLite 适配器实现；测试替身实现；再替换 USS 引用 | 当前只有一个 SQLite 实现，具体类边界已足够 |
| DEBT-006 | Voice 未完全过端口 | 出现第二个 TTS 后端或需要独立测试 | `TtsPort` | 先按现有调用返回值建立最小端口，不把配置字段全部塞进接口；适配器保留协议细节 | 当前主要由 QQ 入口使用，收益低于并发和配置问题。Stable Diffusion 与 Realesrgan 适配器已于 2026-08 移除（生图统一走 `models.drawing`；图片放大暂无内置路径，如重建按 `ImageProcessingPort` + 托管/本地适配器设计） |
| DEBT-007 | `Message` 同时做路由和输出策略 | 出现第二个消息平台或 Message 构造函数继续膨胀 | `MessageRouter` + QQ 入站适配器；输出策略由应用层结果或专用策略对象承载 | 先提取纯函数 `classify`、`dispatchTarget`；保持外部行为；最后迁移资源和命令注册 | 现在它仍然是明确的 QQ 适配器，直接拆分会制造更多对象 |
| DEBT-010 | 长期记忆 pending 不持久化 | 记忆完整性成为产品承诺 | 可恢复的 `memory_jobs` 表或对话 offset 扫描 | 先保存 batch source ID 和状态；worker 幂等；启动恢复未完成任务；保留撤回时作废的语义 | 当前长期记忆是增强功能，原始历史仍可召回 |
| DEBT-011 | 模型/语音设置只在内存 | 用户要求重启后保留个性化设置 | `user_settings` 表和版本化设置 DTO | 先定义 reset 的设置语义；写入成功后更新内存；启动懒加载；旧用户使用默认值 | 人格已由 `user_persona` 表持久化（见 10.4），模型和语音仍未持久化 |
| DEBT-012 | SQLite 没有迁移版本 | 已还（ADR-057） | 每个模块在 `schema_meta` 里有自己的版本，升级逐步在事务里做，没成就撤销、保留旧库（§10.5） | 以后加列、加表在模块的步骤末尾接一步（卷 20 §7） | — |
| DEBT-013 | 提醒使用 timestamp 作为 map key | 同一时间允许多个提醒 | 唯一 event ID + 按时间排序的容器 | 先把 value 加 ID；改为 `multimap` 或 priority queue；再决定是否持久化 | 当前提醒创建入口已经缺失，先恢复产品入口再扩展 |
| DEBT-014 | HTTP 代码在两个 adapter 重复 | 第三个 HTTP 模型适配器出现 | `HttpClient` 只承载传输、代理、超时和响应 | 先锁定三个 adapter 的共同参数；抽纯传输 DTO；适配器继续负责供应商 JSON | 两个实现尚不足以确定稳定抽象 |
| DEBT-015 | 图片下载缺少安全边界 | 开放公网图片、生产部署或出现恶意 URL | 下载策略对象：协议白名单、DNS/IP 限制、大小、超时、MIME 校验 | 响应大小和总时长已限（#41）；再做 URL/IP 校验；最后接入隔离下载器 | 当前功能已存在，但安全风险不能在公网场景下继续接受 |
| DEBT-016 | 工具结果不具备统一结构 | 工具数量增加、出现图片/文件/表格结果 | `ToolResult` 包含文本、结构化数据和资源引用 | 先保留文本协议；第二个非文本工具出现时抽交集，并继续禁止工具直接发 QQ | 当前两个工具都是文本结果 |

每项债务开始偿还时，应遵循相同的迁移模板：

```text
记录触发原因
    ↓
冻结旧行为和边界测试
    ↓
新增并行接口/实现
    ↓
在组合根切换一条调用路径
    ↓
验证旧路径与新路径等价
    ↓
删除旧路径和兼容代码
    ↓
更新本文档与债务状态
```

小债务偿还不是“看到穿刺就抽接口”。如果没有触发条件，继续保留简单实现反而更安全；如果开始影响数据一致性、线程安全或外部安全，则不应再以“架构纯度不重要”为理由延期。

## 22. 变更实施规范与检查清单

### 22.1 通用变更原则

1. 一次只迁移一个清晰切片，保持每一步可编译；
2. 先增加新路径并验证，再删除旧路径；
3. 解决根因，不以复制状态、增加全局变量或捕获异常后静默忽略作为修复；
4. 不为假设中的未来需求提前抽象；第二个真实实现出现后再从交集抽接口；
5. 不因为“当前只有一个调用者”就绕过现有服务边界；边界的价值是保护未来变化；
6. 新增 `.cpp` 或删除 `.cpp` 后重新执行 `cmake ..`；
7. 修改请求、响应、表结构或配置时同步更新本文档；
8. 行为变化必须记录用户可见影响、迁移要求和回滚方式。

### 22.2 新增命令

必须：

- 新建实现 `Command` 的类；
- 通过构造函数注入依赖；
- 返回 `OutboundMessage`；
- 在 `Message` 构造阶段注册；
- 管理命令使用 `requiresAdmin()`；
- 明确命令匹配是否允许前后空格、中文/英文冒号和别名；
- 验证未匹配文本仍进入聊天，已匹配失败不会进入聊天。

禁止：

- 在 `Message::handleMessage` 新增一长串 `if (text == ...)`；
- 命令内部创建 Dock、Store、配置加载器或线程；
- 命令直接操作 `InboundMessageQueue` 或 `OutboundMessageQueue`；
- 命令返回 OneBot JSON/CQ 字符串冒充普通文本。

### 22.3 新增模型供应商

步骤：

1. 实现 `LLMPort`；
2. 把统一 request 映射到供应商协议；
3. 把响应、错误、finish reason 和 token 统计归一化；
4. 对不支持的 chat/vision/image/tool 能力返回明确错误；
5. 在 `Dock` 注册唯一 `api_standard`；
6. 在模型配置中使用该 standard；
7. 验证普通聊天、错误响应、代理、超时和至少一个边界场景。

不得要求 `ChatService` 为新供应商增加分支。若统一契约不够表达，先评审端口变更对所有适配器的影响。

### 22.4 新增工具

必须：

- 工具名称全局唯一且稳定；
- schema 使用严格 JSON，限制字段类型、长度、数量和必需项；
- 调用期用户信息通过 `ToolContext`；
- 工具结果是返回给模型的文本或未来统一结构，不直接给 QQ 发消息；
- 明确超时、异常和无结果文本；
- 保证最多 5 轮循环仍能结束；
- 验证工具回合未写入 conversations。

高风险工具还应在应用层增加权限、白名单、只读模式或人工确认，不能把模型生成参数直接当作可信输入。

### 22.5 修改会话或上下文算法

必须同时检查：

- 冷启动 `loadAll` 后的顺序是否稳定；
- user/assistant 是否保持完整轮次；
- tool messages 是否仍只在临时请求；
- 时间裁切和数量/token 裁切是否可能留下非法 role 序列；
- reset、undo 和数据库删除是否同步；
- 并发同用户消息是否会丢更新；
- 旧数据库是否需要迁移；
- recall 是否会重复注入当前窗口已有内容。

若升级为 token-aware slicing，token 预算至少应拆分为 system、工具 schema、历史、当前问题和输出预留，不能只对 history 估算总长度。

### 22.6 修改持久化结构

必须提供：

- 在那个模块的升级步骤末尾接的新一步（§10.5），已有的步骤不改；
- 这一步对旧数据做了什么；失败时会整步撤销，但没有自动备份，改或删旧数据的要另说怎么恢复；
- 换回旧程序还能不能读写；
- 索引和查询计划考虑；
- 数据库不可用时的降级行为；
- reset/undo/用户删除的同步规则；
- WAL、busy timeout 和多连接行为验证。

禁止去改已有步骤里的 `CREATE TABLE IF NOT EXISTS`：升过的库不会再跑它，没升过的库里表已经在了，这一句也不会给它加字段。

### 22.7 新增后台线程或异步任务

设计说明必须包含：

- 谁创建和拥有线程；
- 输入队列是否有界；
- 如何唤醒；
- 如何取消；
- shutdown 是排空还是丢弃；
- 是否允许重复执行；
- 如何处理任务执行期间的 reset/delete；
- 是否需要取消标记、版本号或幂等 key；
- 异常和失败如何记录；
- 对象析构顺序。

### 22.8 新增消息类型或平台

新增 `OutboundMessage` alternative 时，必须同步更新所有 sender 的 `std::visit` 分支。当前 `static_assert` 会在遗漏时阻止编译，这是有意的穷尽性保护。

增加 Milky、Satori 等协议时，应实现独立 decoder/encoder 并复用两类语义队列。只有 `InboundMessage` 或 `OutboundTarget` 无法表达真实协议能力时才扩展公共 DTO，平台特有字段优先保留在适配器上下文，不能把完整协议 JSON 复制进通用模型。

### 22.9 合并前最低验证矩阵

| 改动类型 | 最低验证 |
| --- | --- |
| Command | 匹配、失败不兜底、权限、私聊/群聊输出 |
| ChatService | 模型错误、finish reason、写回 |
| Tool | schema、调用循环、未知工具、异常、轮次上限、不落库 |
| Session | 首次用户、重启恢复、reset、undo、并发追加 |
| Store | 空库建表、写读、特殊字符 LIKE、数据库失败降级 |
| Memory | batch、idle、upsert、delete、recall fallback、撤回与重置时作废 |
| WebSocket | 连接、断线重连、停止期间退出、消息不重复 |
| Outbound | 语义队列 FIFO、QueuedMessageSender target、各 variant 的 OneBot 编码、UTF-8 长文本分段 |
| Config | 缺失、非法值、可选能力降级和独立 `--check-config` |
| Lifecycle | SIGINT/SIGTERM、活动任务取消、待执行任务丢弃、线程 join、日志刷新 |

## 23. 当前限制和技术债

以当前源码为准，以下能力不能表述为已完成：

1. 上下文裁切已是 token 水位（启发式估算，2026-11-08），但预算只覆盖 history 与摘要，未拆分 system、工具 schema 与输出预留，也不按完整 tool 结构裁切；
2. 原始历史与长期记忆使用 LIKE，尚未使用 FTS5、BM25 或 embedding；
3. 长期记忆提取是异步最终一致，进程退出时 pending batch 会被丢弃，撤回之后等着重新提取的轮次也在里面；
4. Anthropic 当前没有接入本项目的 Function Calling；
5. 定时任务只在内存中，重启丢失，且相同时间戳可能覆盖；
6. 用户模型和语音设置不持久化（人格已通过 `user_persona` 表持久化）；
7. 消息队列没有容量上限和背压；
8. 客户端模式 WebSocket 没有多连接管理；
9. 视觉输入按文件头认格式，下载有 30 秒与 20MB 的限制，但没有 SSRF 校验；
10. 图片放大能力（原 Realesrgan 适配器，本就是未实现桩）已于 2026-08 移除，当前无内置路径；
11. 已接入 GoogleTest/CTest 并覆盖 Action、Command 适配、WebSocket 鉴权、协议无关出站队列、OneBot 编码和存储层，但尚缺少 ChatService、网络传输契约、模型协议和完整多模态链路测试；
12. 配置已建立 Schema v1、统一诊断和不可变候选快照；未来 Schema 升级仍需增加显式迁移器；
13. 没有统一的重试、超时、熔断和供应商降级策略；
14. 日志和运行指标不足以支持完整生产运维。
15. 群回应请求里的临时上下文 `requestContext` 仍是裸字符串（B4）：R1 的 `SituationCard` 只把**决策输入**结构化（派生字段，落 `state_json`），表达模型侧仍拼字符串，属部分解决。
16. 撤回上一轮之后恢复不了的（ADR-053）：`memories` 没有历史版本，被停用的那一批改写过的更早的同名开放记忆回不来，要等以后再说到（结构化事实有历史，会退回旧值）；存在积压里、行号又是借来的请求，参考过被撤回的记忆时不会作废；没落库的话如果和别的轮次一起已经提取成记忆，撤回时认不出来；实体的名字与别名不记来自哪一行，撤回不收回它们。

## 24. 演进路线

### P0：可靠性和数据安全

- 为 WebSocket、HTTP、图片下载补充连接/读取/总时长超时；
- 给入站、出站和记忆队列增加容量、拒绝或降级策略；
- 为未来 Schema 升级增加显式版本迁移器和配置差异分类；
- 对日志中的外部 URL 做脱敏（聊天原文、模型输出与面板令牌已不进日志，见 §17）；
- 修复定时任务同一时间戳覆盖，改用 `multimap` 或唯一 ID；
- 增加 SQLite 备份、健康检查和关闭失败告警。

### P1：上下文和检索质量

- （已部分完成 2026-11-08：history 按 token 水位裁切 + 滚动摘要）后续：预算拆分 system/工具 schema/输出预留，保留完整 user/assistant/tool 结构；
- 将 `MAX_TURNS` 从硬编码改为配置并按完整轮次裁切；
- 用 SQLite FTS5 替代原始 LIKE，保留 LIKE 作为回退；
- 对 memory 搜索加入词法评分、时间衰减和 importance/confidence 排序；
- 情感迭代复用现有上下文召回并保留 source evidence；不引入新的 RAG、向量库或平行检索链路；
- 增加记忆版本、失效原因和提取批次记录。

### P2：持久化会话和运维

- 持久化模型、语音开关和会话元数据（人格已通过 `user_persona` 表持久化）；
- 为长期记忆 pending batch 提供可恢复队列；
- 增加结构化日志、请求 ID、延迟、错误率和队列深度指标；
- 增加供应商重试、指数退避、熔断和模型 fallback；
- 扩展现有测试，覆盖消息解析、ChatService、模型协议、权限入口和完整工具调用链。

### P3：协议和能力扩展

- 抽象多个 OneBot/消息平台适配器；
- 支持客户端模式 WebSocket 多客户端和连接状态管理；
- 把图片、音频和音乐能力拆为独立端口；
- 增加图片类型检测、内容大小限制和安全下载代理；
- 完善 Anthropic 原生工具协议和多供应商能力矩阵。

### v2.4.2：可学习社交行为（M0/M1 已落地；M2+ 暂停，2026-10-25；**2026-10-28 重规划，见 v2.4.2 重规划：行为与工具调用（内部笔记）**）

> **2026-10-28 重规划**：本节以下的学习路线（条件模仿学习 + 线性 Bandit、从群聊原文学习）已被放弃；现行任务顺序、验收指标与实施纪律以 v2.4.2 重规划（内部笔记） 为准（R0 回执与反馈 → R1 judge 决策层影子 → R2 节奏 → R3 工具行为 → R4 群手册与自我日志 → R5 反思回路）。M0/M1 实况仍如下文所述。生产配置已于 2026-10-28 开启 `affect.enabled=true`。

2026-09-20 确认以 `EngagementService` 为基线，逐步接入“情境与情感／关系状态 → 可学习策略 → `BehaviorPlan` → 确定性编译 → 程序执行约束 → 实际结果与反馈 → 参数更新”。本节是规划，§10.8 的现有会话、EMA 与 `moodLine` 行为仍是当前实现；尚无通过社交反馈训练的行为模型。2026-10-25 起暂停 M2 及后续学习/决策方向，重启条件待定；以下设计内容保留为记录，M0/M1 实况见下。

- 小模型负责是否／何时回应、接法与工具使用等行为选择；API 大模型继续负责理解和表达，不修改远端模型权重。独立算法稿（内部笔记）推荐条件模仿学习 + 线性上下文 Bandit，64 维情境、10 个完整行为方案，首批渐进学习群聊参与与文字表达；C++17 本地训练／推理，默认不随机探索。参数、标注与效果尚待验证，延迟／工具等维度继续预留。
- 行为计划通过代码转换为生成指令、请求工具集合与执行限制，不增加必经的数值解释 LLM。沉默不调用表达模型／不发送，延迟在执行前重新检查，工具调用在请求和执行层共同约束；语气等语义目标不能仅凭 prompt 保证。
- 复用 §11.6 的自动／工具召回及 §10.8 的群短时召回，不新增 RAG。新心境、画像与行为材料只进入请求副本；群背景经 `conversationText` 保存并参与记忆提取的边界已于 2026-10-25 修复（§10.8 M0 边界），临时材料不再当成用户事实。
- 经历、情感状态、经验文本与训练参数分别管理；决策 ID 关联计划、真实执行和反馈。观察群友互动是弱监督先验，无人回应与模型自评不自动成为可靠标签；未知送达不能按成功处理。
- 先建立可替换策略、数据和执行合同，再渐进接入选定模型；支持关闭、冻结与回滚。v2.4.3 新行动沿用这些合同，仍需各自的样本和验证。
- 2026-10-25 登记的进化阻塞：统一决策合同（B1）已由 M1 落地，出站真实 `message_id`（B2）已由 R0.2（2026-10-28）关闭；群级画像存储（B3）仍未解决，规划为 R4/ADR-018（群级派生状态，只存派生文本）。详见 进化设计阻塞清单（内部笔记）。

**经历层（2026-11-16 设计）**：取代重规划中 R4“部署者写群手册”与 R5“提案默认人审”——每轮先定、再说、后核，事实卡，她从经历中整理认识并记在可回滚的账本里，见 经历层设计（内部笔记）。E0 事实卡与回复关系（ADR-026）、E1 先定再说后核（ADR-027）、E2 账本、当场察觉与教导（ADR-028）、E3 回想（ADR-030）已实施，E4 的取用一半（ADR-029）先于 E3 实施，同期实施的还有去闸（ADR-031）与人物卡（ADR-032）；此后行为模板化（ADR-035）把新写的认识限定为不挂群、不挂人的“当…时，我…”，关于群的事实改由群卡（ADR-036）承担。现状见 §10.8、§11.8、§11.9；后续阶段见经历层设计（内部笔记）。

**M1 影子合同实况（2026-10-25）**：`src/Affect/` 已落地 `BehaviorPlan`（`schema_version`、`action`、`speech_act`、`tone`、`max_codepoints`、`tool_policy`、`allowed_tools`）、统一的决策/执行/反馈记录类型、`DecisionRecorder` 与 `DecisionStore`。配置 `affect.enabled` 默认 false；开启后普通聊天回复（群 @ / 私聊，`Message`）和 `EngagementService` 主动轮共用同一记录器，各产生一条 decision 和一条 execution，`queued` 只表示已交给出站队列；**2026-10-28 R0.2 起**传输层回执把它推进为 `sent`（含协议端返回的 `outbound_message_id`）/ `failed` / `unknown`（超时、断连），B2 关闭。群自消息也经同一关联键回填真实 `message_id`，`EngagementService::replyToSelf` 由此可用。M1 只记录，不改变实际回应、不接策略/状态/训练；`affect.enabled=false` 时完全保持 v2.4.1 行为。2026-11-15（ADR-023 L2.c）起 `affect.enabled`、`affect.policy`、`affect.judge_model` 重载即生效：记录器与决策库始终构造，决策库在第一次需要记录且开关为真时才打开建表（没启用过就没有这三张表，打开失败只试一次、之后降级为不记录），策略外壳 `SwitchingPolicy` 每次决策按当前配置选基线或 judge。三张表为 `affect_decisions`/`affect_executions`/`affect_feedback`，与其余 Store 共用主 SQLite 文件。`affect_feedback` 的人工反馈来自 R0.3（2026-10-28）的 `#好`/`#坏` 命令，`source` 按标注人分 `manual_admin`（confidence 1.0）/ `manual_user`（0.6）；这两个命令已随经历层 E2 移除（ADR-028），旧行照旧可读，现在的反馈来自当场察觉与回想（§10.8）。

**可追溯（ADR-039）**：每条执行记录带 `recall_json`，记下这次回应拿到了哪些条目，只有编号：`before` 是回复前放进请求的（她的认识、人物卡、群卡、自动召回到的事实 / 记忆 / 原始对话），`tools` 是她在工具里查到的（`recall_conversation`、会话轮的 `recall_context`）；什么也没拿到时是 `{}`。回应不如预期时据此分清是没记、记错还是没召回到。各组件只报自己返回了什么（`RecallTrace`：`MemoryService::recall` / `recallForMessage` 的可空参数、`ToolResult::recalled`、`ToolLoopResult::recalled`、`ChatReply::recalled` / `toolRecalled`），调用方在写执行记录时合并。判定器看到的认识编号照旧在决策记录的 `knowledge_ids`。

**认识账本与当场察觉（经历层 E2，ADR-028，2026-11-20）**：`src/Affect/KnowledgeLedger` 在决策库同一个 SQLite 文件里另开连接，多两张表 `affect_knowledge`（当前值）与 `affect_knowledge_history`（每次变化一行，只增不删；按人 / 按群清除是唯一会删历史的操作），同样延迟打开：只在 `affect.enabled` 为真时，由管理员私聊里的账本工具（`remember_guidance`、`review_guidance`、`forget_guidance`，2026-11-20 晚取代原来的五个 `#` 命令）、取用（ADR-029）或回想（ADR-030）第一次用到时建表，没启用过 affect 的库里没有这两张表。写入只经 `apply`（`KnowledgeGuard` 代码校验 + 教导不可被回想与整理改写 + 每次她写的改动 ≤ 8 条、检验 ≤ 40 条，整理的一次运行 ≤ 160 条，一个事务一个运行号），回滚只追加 `rollback` 行。行为模板化（ADR-035）起，新写的条目（回想与教导都一样）是 `scope_group`、`scope_user` 都为 0 的全局条目，kind 为 habit，回想另可写 kind=style（ADR-044），都必须带检索词；写正文时（新增与改写）正文是一行“当<一类情况>时，我<怎么做>。”，可再接“例：<一句例子>”，“例：”之前 ≤ 80 码点、例子 ≤ 40 码点（`KnowledgeRules::kMaxTextCodepoints` / `kMaxExampleCodepoints`）；正文与检索词不得有像群号、QQ 号的长数字（`utils/StoredText`：连着 5 位以上，或用空格、连字符、点等隔开、合起来 7 位以上；全角也算，日期与时刻不算），改动的理由（`why`）照抄材料或带长数字时只丢掉理由，不得含本次材料里在场的人的昵称（`KnowledgeRunContext.presentNicknames`，回想由装配方给；去空白后不足 2 个码点的昵称不算）。挂群、挂人的旧条目不迁移：按编号改写（同样要写成模板，范围保持它自己的）、按人按群清除、取用、翻看与回想时列出都照旧处理它们。说话方式（ADR-044）是 `kind=style` 的全局条目（回想写入，教导工具新增的仍是 habit），正文同样写成“当…时，我…”，同样可以被检验、改写、放下；整理只收 habit，合并与整理都不碰 style（`merge` 的来源里有 style 时整条不收）。说话方式的正文（“例：”之前）里必须有至少一个用中文引号括起的标记（1 到 7 个码点的词或符号；再长就是一句话，不算标记），没有就不收；回想写的（新增，或改写已有的 style）每个标记都要有多人证据（见回想）；部署者按编号改写 style 不核对群聊证据。照抄检查对 style 先与 habit 同一条规则查原文（连续 8 码点相同算照抄），再把正文、检索词与材料都去掉引号符号查一次，相邻短标记拼成的整句、材料里本来带引号的整句都挡得住，不比 habit 松。对已有条目的改动（按编号）一律按那一条自己的 kind 选检查规则，改动里写的 kind 不算数（`apply` 先在锁里读出那一条的 kind 再过护栏；事务里再读到的 kind 与之不一致时这一条不收）。认识是永久的（ADR-034，取代原来的 30 天半衰期遗忘）：强度不随时间变，只随回想的检验变（ADR-040）：某次经历里用着的认识成立一次 +0.1（`confirm`）、不成立一次 −0.2（`contradict`），上下限 0.1–1.0，教导写入为 1.0；强度低不自动改状态，低于 0.15 的不取用，有过不成立且低于 0.3 的在下次回想里单独列出，由她收窄、改写或放下。状态三种：active、retired（她自己在回想里放下的）、withdrawn（部署者撤回的）；回想不能撤回，教导不能放下。每作用域至多 200 条 active，满了拒绝新增，不自动淡掉旧的。`affect_feedback.source` 新增 `in_the_moment`（会话轮下一轮判定写的 `reaction_to_last`，挂到她上一句的决策上，不加调用）、`self_reflection`（回想写，E3）与 `teaching`（预留，目前没有写入方），表结构不变。E2 里账本不进判定器与表达请求；取用（ADR-029）起经只读的 `recallPool` 进入（§10.8），`candidatesFor(群, 在场的人)` 留给测试与排障。

```sql
CREATE TABLE IF NOT EXISTS affect_knowledge (
    id INTEGER PRIMARY KEY AUTOINCREMENT,      -- 编号（工具参数 id / replaces；翻看时显示为 #编号）
    kind TEXT NOT NULL,                        -- habit / style / group / person（ADR-035 起新写的只有 habit；group、person 是此前的旧条目；style 是 ADR-044 的说话方式）
    scope_group INTEGER NOT NULL DEFAULT 0,    -- 0 = 全局（新写的恒为 0）
    scope_user INTEGER NOT NULL DEFAULT 0,     -- 只有旧的 person 条目非 0
    key TEXT NOT NULL,
    text TEXT NOT NULL,                        -- 一句认识：“当…时，我…”，“例：”之前 ≤ 80 码点、例子 ≤ 40 码点
    search_text TEXT NOT NULL DEFAULT '',      -- 检索词（≤ 120 码点；新写的必须有，E4 取用用）
    strength REAL NOT NULL,                    -- 0–1，不随时间变；取用直接看它
    status TEXT NOT NULL,                      -- active / retired / withdrawn（ADR-040 之前的旧行可能是 faded）
    version INTEGER NOT NULL,
    created_at INTEGER NOT NULL,
    updated_at INTEGER NOT NULL,
    last_confirmed_at INTEGER NOT NULL,
    UNIQUE(kind, scope_group, scope_user, key));
CREATE INDEX IF NOT EXISTS idx_affect_knowledge_scope ON affect_knowledge(scope_group, scope_user, status);
CREATE TABLE IF NOT EXISTS affect_knowledge_history (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    knowledge_id INTEGER NOT NULL,             -- affect_knowledge.id
    version INTEGER NOT NULL,
    text TEXT NOT NULL,                        -- 这一版的结果状态
    search_text TEXT NOT NULL DEFAULT '',
    strength REAL NOT NULL,
    status TEXT NOT NULL,
    change TEXT NOT NULL,                      -- add / modify / confirm / contradict / retire / withdraw / strengthen（教导再教一遍）/ merge（整理合并出的新条目）/ rollback；旧行另有 weaken / fade
    origin TEXT NOT NULL,                      -- reflection / teaching / decay / rollback
    evidence_json TEXT NOT NULL DEFAULT '{}',  -- 依据 id、by、why、回滚的 to / to_version / restored_origin
    run_id TEXT NOT NULL DEFAULT '',
    created_at INTEGER NOT NULL);
CREATE INDEX IF NOT EXISTS idx_affect_knowledge_history_entry ON affect_knowledge_history(knowledge_id, id);
CREATE INDEX IF NOT EXISTS idx_affect_knowledge_history_run ON affect_knowledge_history(run_id);
```


**R1.a 决策合同（2026-11-01）**：`src/Affect/` 新增 `SituationCard`（决策输入，只含派生字段；会话 `topicLine` 是触发句原文故不进 card；`planSummary` 为对话计划预留，R1 恒空）、`DecisionPolicy` 接口、`BaselinePolicy`（@ / 私聊 → `reply`，会话类 → `group_say` 即交给她本人，与 `makeBaselineDecision` 同口径）、`JudgePolicy`（worker 模型只输出 JSON 计划；动作空间按触发类型划定：@ 只能 `reply`，点名/引用/追问窗口只能 `group_say`，只有 lull/冷启动可 `no_reply`/`leave_topic`；每群每小时 30 次预算；一切失败回退 Baseline 并记 `fallback_reason`，绝不回退成沉默）；`src/Application/ToolPolicyFilter.h` 按计划收窄工具名单。配置 `affect.policy/enforce/judge_model`（Restart）。R1.a 只在组合根构造策略，未接线，行为不变。**R1.b**：会话轮在请求主模型前装配 card 并 decide、@ 路径在投递之后 decide（预分配 `decision_id`，执行行先于决策行落库，见 `Application/ShadowDecision.h`）；`policy=judge, enforce=false` 时计划只进记录、执行标 `shadow`，请求/工具/动作与基线逐字相同；基线或未设策略时记录走事后 `makeBaselineDecision` 原路。judge 调用 15 秒 HTTP 超时（2026-11-24 放宽到 60 秒）（`ChatRequest.timeout_ms` → 适配器 `CurlRequestControl::configure`，其余调用仍 300 秒）。**R1.c**（默认关闭）：`affect.enforce=true` 时会话轮在 lull/冷启动兑现 judge 的 `no_reply`（不请求主模型，按 Pass 收尾），其余计划经 `Application/ReplyConstraints.h` 给出分寸注记并按 `tool_policy` 收窄注册表工具（会话动词不动）；@ 路径 judge 前置、`ChatService::reply` 新增可选 `const ReplyConstraints*` 末参（空 = 与此前逐字相同）；她与计划不符时执行记 `model_override:<实际>`。

**暂停与备选方向（2026-10-25）**：10 月新数据的 30 条验收未通过（采样 27.3% vs 基线 24.0%，argmax 33.3% vs 多数类 36.7%），原始群聊存在注意力分散、实体/隐私噪声、风格标注主观、缺少 Klein 自身发言等问题，故暂停从群聊原文学习风格/参与的路线；M2/M3/M4 重启待定。备选方向包括分层 AI 决策（本地闸门 + 便宜 judge + 强模型表达 + 护栏）、群模式/playbook、部署者偏好审阅/候选排序、JEV 类单对话 judge 作为 L1、少量策略变体 Bandit。详见 心境迭代暂停与备选方向（内部笔记）。

**独立原型实况（2026-09-20）**：已在 `tmp/affect_mvp`（本地实验，未入库） 建立 Python／NumPy 离线 MVP，包含训练、策略、反馈修订、模型持久化、Fake 执行及独立测试。合成实验暴露默认参数过于保守；保留默认对照，经验证集选择参数后可改变行为，具体证据见算法稿（内部笔记）§14。原型不接 QQ／真实模型 API，不属于 C++ 生产模块；真实语义理解、自然反馈及社交效果未验证。

详细范围见 v2.4.2 迭代计划（内部笔记），公式、反馈、训练产物与验收见算法设计（内部笔记），跨版本安排见 多感知路线图（内部笔记）。本次未新增生产配置键、表、线程、构建依赖或运行时代码。

## 25. 开发和验证要求

Linux Debug 与测试：

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

Linux 发布构建：

```bash
cmake --preset linux-release
cmake --build --preset linux-release
```

构建类型只看标准的 `CMAKE_BUILD_TYPE`，不指定时是 Release；只有 Debug 定义 `DEBUG` 宏、产物名带 `_debug`。旧的 `DEBUG` 开关只为老命令与老缓存换算，规则见 tech-max 卷02 §2.1。

内存与数据竞争检查用 `linux-asan`、`linux-tsan` 预设，CI 每次都跑，见 tech-max 卷21 §3.5、§3.6。

Linux 预设的 buildPreset 默认 `jobs: 4`；配置阶段检测到 ccache 时会自动用于 C/C++ 编译（`-DKLEINBOT_USE_CCACHE=OFF` 可关闭），找不到时照常构建、只打一条 STATUS 提示。

Windows MinGW 发布构建：

```bash
cmake --preset windows-mingw-release
cmake --build --preset windows-mingw-release
```

当前 CMake 将生产源码构建为 `kleinbot_core`，主程序和 `kleinbot_tests` 分别链接该核心库。GoogleTest 不存在时跳过测试目标，不影响主程序构建。

测试与工具（`tests/`、`tools/replay`、`tools/console`）由 `BUILD_TESTING` 控制，默认值跟着构建类型走：Debug 默认编译，发布版默认不编译，不走预设、手动 `cmake ..` 时也一样。命令行或预设里明确给了值的，以给的为准：想在发布版里编测试就加 `-DBUILD_TESTING=ON`，或改用 debug 预设。默认值只在第一次配置时起作用，已有的构建目录缓存着旧值，重新 `cmake ..` 或只改构建类型都不会变；要换成不编译，执行一次 `cmake -DBUILD_TESTING=OFF ..`，或清掉缓存重新配置。

`tools/console` 的 `kleinbot_console` 是命令行对话：最小装配加命令行插头，不接任何 QQ 的东西，由 `ConsoleSymbolsPython` 对着编出来的程序查符号守住（ADR-051）。

离线评测留在生产边缘：`tools/replay` 经真实会话轮导出第一份模型请求，默认不接注册表工具；`--web-tools` 只接联网搜索、抓取的真实定义与群会话轮使用说明，执行端用离线假件。`scripts/affect_eval/probe.py` 复用回放脚本做多次采样，只记录第一步动作、不执行工具；在库外 `replay.sqlite` 的 `probes` 表逐条提交，按场景、变体与模型补足样本并输出计数汇总，不写生产库。对应 C++ 回归与 `AffectEvalProbePython` 的覆盖见 tech-max 卷21。

`tools/replay` 的 `--at-reply` 经真实的 `Message::handleMessage` 导出群里被 @ 后的第一份模型请求，配 14 个虚构场景，供改这条路前后逐字节对照。它与 `tests/AtReplyBaselineTests.cpp` 钉住的都是**现状**：会话历史、滚动摘要、召回、长期记忆、人格和模型按提问者存取，不分私聊和群，所以私聊内容会进群聊的请求。带“现状基线”字样的几条是已知问题，会话拆分打开时会有意改掉；打开后的样子写在同一个文件里名字以 `WhenSplit` 结尾的用例与 `tests/ConversationSplitTests.cpp`，整份请求用 `--at-reply --split` 导出（ADR-050），连续上下文也打开后的几轮用 `--at-reply --split --continuous`（ADR-056）。导出时的时间由注入的时钟给出：这条路上的 `Message`、`ChatService`、`UserSessionService`、`GroupContextService`、`PerceptionChannel`、`MemoryService` 与 `MemoryStore` 构造时都可以收一个 `WallClock`（`utils/WallClock.h`），不给就是系统时间，生产装配不传。

行为变更至少应验证：

- 服务器模式和/或客户端模式 WebSocket 能否连接；
- 私聊、群聊和 @ 过滤；
- 命令匹配与管理员权限；
- 有状态上下文、重置和回滚；
- SQLite 重启恢复；
- 工具调用和长期记忆召回；
- 长文本分段、图片、语音或音乐路径；
- SIGINT/SIGTERM 退出时线程和日志能否完成回收。

## 26. 文档维护规则

- `docs/design-philosophy.md`：项目唯一的设计哲学，也是评审标准；其余规则与它冲突或没有覆盖到时以它为准；
- `docs/technical-design.md`：只记录当前采用的整体设计和实现约束，功能变更必须同步更新；
- `docs/adr/`：架构决策记录，一条一个文件，回答“为什么是现在这样”；已采用的不改写正文，决策变了就新增一条；
- `CHANGELOG.md`：面向使用者与部署者的更新日志，只写对外可见的变化；随每次改动维护“未发布”一节，发版时改成版本号与日期；
- `AGENTS.md`：记录跨 Agent 通用的开发流程、构建验证、依赖规则和阶段性文档同步要求，是仓库工作规则的统一来源；一次改动从开工到收尾怎么走、各在哪里登记，只写在它的“工作流程与角色”一节；
- GitHub Issues：待办、缺陷与没排期的想法；本文 §23 的已知限制是当前事实，不重复建成 Issue；
- `CLAUDE.md`：只保留入口说明、必要的架构背景和维护者的当前进度（§12，本地笔记的入口），必须引用 `AGENTS.md`，不得复制一套独立且可能漂移的构建/维护规则；
- `docs/design-notes/`：维护者的设计笔记与迭代日志，记录阶段性设计、代码前调研和待决策方案，不作为最终事实来源；
- `docs/experiments/`：记录实验、性能对比和验证数据；
- `docs/archive/`：保存已经废弃但仍有追溯价值的方案；
- 公开范围（2026-11-24 起）：`AGENTS.md`、`docs/design-philosophy.md`、本文档、`docs/adr/` 与 `docs/tech-max/` 随仓库公开；`CLAUDE.md` 与 `docs/` 下其余目录是本地工作笔记，保持 Git 忽略，不得提交。提交 `docs/` 下任何内容前先检查密钥、真实 QQ 号与群号、聊天摘录和本机路径；
- 文档描述实现时应引用模块名、配置名、表名和数据结构名；
- 对未完成能力使用“未实现”“部分实现”“计划中”，不要使用“支持”造成误导；
- 修改线程、存储、模型协议或数据结构时，应同时更新生命周期、故障处理和迁移说明。
- 完成一个有明确边界的开发阶段，或用户要求阶段性总结时，必须回顾并更新当前实现、构建链、打包流程、测试覆盖、已知限制和下一阶段边界；
- 文档同步必须修改已经过时的原描述，不能只在文末追加新结论。
