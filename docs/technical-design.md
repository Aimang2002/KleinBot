# KleinBot 技术设计文档

> 文档性质：整体设计。流程、表、字段与常量的细节在 [docs/tech-max/](tech-max/README.md)，两者与代码不一致时以代码为准（分工见 [§26](#26-文档维护规则)）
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
| 语言 | C++17 |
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
- `KnowledgeLedger` / `ReflectionService`：认识账本（ADR-028）与回想（ADR-030），见 §10.8；
- `LearningBacklog`：学习积压（ADR-037）——回想与长期记忆提取换过的模型都没成时，这次发给模型的请求原样存下来，之后重发；两个服务共用；
- `ModelUsageStore`：模型用量，按天累加，另按次留带会话标识的明细（§10.9、§13.5）；
- `ReminderStore` / `ReminderService`：提醒的 SQLite 持久化与内存到期队列调度（§15）；
- `Log`：错误、警告和重要信息的异步文件日志；
- `ModelRegistry`：从 `ModelsName.json` 注册模型名称到供应商配置的映射；另提供全部已注册模型名（`modelNames()`），供配置引用检查（`Configuration/ModelReferenceCheck`）与面板保存时对照。

### 3.2 主要对象关系

`main.cpp` 是组合根：组装对象、控制线程生命周期，不负责业务规则。装配顺序就是依赖顺序，析构按逆序进行：

1. `ConfigLoader` 读取并校验配置，得到不可变的 `SchemaConfig`；Bootstrap 把它映射成各模块自己的 Options 和 `TransportConfig`，活值集合 `LiveSettings` 声明在所有服务之前；
2. 模型注册表与各个 Store，它们打开同一个 SQLite 文件；
3. 会话服务、`Dock`、长期记忆，再是 Action 与 `ToolRegistry`，然后是 `ChatService`；
4. 消息队列、sender、OneBot 编解码、`Voice`、`CommandRegistry`，最后是只负责路由的 `Message`；
5. 按 `TransportConfig` 只启动一个活动通信线程，同时启动定时线程和按 `user_id` 分片的消息执行器。

每个对象的构造要点见[卷03 §6](tech-max/03-启动与生命周期.md#6-对象装配顺序精确到构造参数)；有哪些工具、什么时候开放见[卷09 §7](tech-max/09-Action与Tool体系.md#7-工具-schema-汇总表发给模型的能力清单)。

### 3.3 当前架构实况

日常阅读只使用下面几张小图。它们分别描述主流程、核心依赖、数据生命周期和线程生命周期；未来规划与低优先级债务不放入主流程图。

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

这张图强调这些概念不能合并：上下文是临时模型输入，原始历史是持久化事实，长期记忆是异步派生数据；联网搜索结果只作为当前工具轮次的临时证据，不写入原始历史或长期记忆，最终回答仍按普通 assistant 消息持久化。群聊的连续上下文打开时，查到的资料可以留到以后几轮（ADR-056），但只在内存里。

搜不搜由模型自己定，应用层不强制选工具。搜索工具对模型叫 `klein_web_search`，配置段仍是 `web_search`：部分网关会抢占保留的 `web_search` 名称，把搜索结果折叠成普通文本。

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
- `OneBotMessageEncoder` 位于协议边缘，出队后才构造 OneBot action；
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

反方向的约束：`Bootstrap/`（运行时设置映射、规则表、活值集合、重载入口）只允许组合根 `src/main.cpp` 与面板 `WebUI/` 包含，任何业务模块都不得包含（ADR-023，由 `ArchitectureDependencyPython` 机检）。

平台的代码（`Network/`、`Protocol/`、`Console/`）只许边缘模块包含，其余模块默认禁止，同样机检，没有例外（ADR-051）。核心要平台做的事经 `Port/` 里的端口，由组合根接上：发消息 `MessageSenderPort`、“正在输入” `TypingPort`、她在哪些群里 `JoinedGroupsPort`。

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
| `LiveSettings`（活值集合，ADR-023） | `main` 栈对象，声明在所有服务之前 | 只有 `ConfigReloader` 经规则表的应用函数替换成员快照（唯一例外：语音总开关 `globalVoice` 还由 `AdminControlAction` 改，后写者生效）；使用方只拿单个成员的 `const Live<T> &`，有哪些见[卷04 §0](tech-max/04-配置系统.md#0-三段式架构) | 必须晚于所有使用者析构 |
| `ConfigReloader`（唯一的重载入口，ADR-023） | `main` 栈对象，紧随 `LiveSettings` | `AdminControlAction` 的刷新回调、面板线程持引用 | 面板线程与消息任务退出前不可析构 |
| `ModelRegistry` | `main` 栈对象 | 多处持引用 | 必须晚于所有引用者析构 |
| `ConversationStore` | `main` 栈对象 | USS 和记忆服务持引用 | 必须早于 USS 创建、晚于 USS 析构 |
| `UserSessionService` | `main` 栈对象 | ChatService、Message、Command 持引用 | 消息任务退出前不可析构 |
| `Dock` | `main` 栈对象 | ChatService、MemoryExtractor、图片工具与 `#生成图片` 持引用 | 模型调用和记忆线程退出前不可析构 |
| `ModelUsageStore`（模型用量） | `main` 栈对象，紧接在 `Dock` 之前 | `Dock` 经端口持指针，面板线程持指针（读），`pollingThread` 持引用（清理明细），`ModelUsageAction` 持指针（读） | 晚于 `Dock`、面板线程与定时线程 |
| `MemoryService` | `main` 栈对象 | ChatService、USS、Recall tool 使用 | 消息线程完成后再 shutdown |
| `PersonCards`（人物卡，ADR-032） | `main` 栈对象，紧随 `MemoryService` | `Message`、`EngagementService` 持指针，`UpdatePersonCardAction` 持引用 | 先于工具注册表构造、后于它析构 |
| `GroupCards`（群卡，ADR-036） | `main` 栈对象，紧随 `PersonCards` | `Message`、`EngagementService`、`GroupReflectionScene` 持指针；写群卡工具与 `ForgetGuidanceAction` 的删除回调是捕获它引用的 lambda | 先于工具注册表构造、后于它析构 |
| `KnowledgeLedger`（认识账本，ADR-028） | `main` 栈对象，先于工具注册表构造 | 账本三工具与 `ReflectionService` 持引用，`Message`、`EngagementService` 持指针（取用） | 晚于所有使用者析构 |
| `GroupReflectionScene`（群的经历从哪来） | `main` 栈对象，紧挨在 `ReflectionService` 之前 | `ReflectionService` 持指针 | 晚于 `ReflectionService` 析构 |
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
3. **暂不抽通用 HttpClient**：模型调用、搜索、抓网页、语音各有各的 libcurl 用法，没有共同的形态，不为它们造一个通用客户端。两个模型适配器之间不属于这种情况，只有请求头不同，所以共用 `ModelApiCaller/ModelHttp`，只供模型适配器用。
4. **暂不抽 ConversationStorePort**：当前只有 SQLite 实现。USS 已经隔离“何时存”，Store 隔离“怎么存”；第二个真实存储后端出现前，额外接口收益有限。
5. **不为形式纯度一次性移除全部单例**：剩下的单例（如 `Log`）在有具体收益和测试保护时再逐步收敛；消息队列、提醒队列和配置快照都由组合根持有。

这些是“决策延迟”，不是忘记实现。后续修改如果要推翻，应先记录新需求、替代方案、迁移范围和验证结果。

### 3.7 核心模块契约

| 模块 | 输入 | 输出 | 允许修改的状态 | 失败语义 |
| --- | --- | --- | --- | --- |
| `MyWebSocket` | Universal WebSocket frame、两类队列、OneBot codec | `InboundMessage` 入队或 OneBot action write | 连接状态和两类队列 | 解析、连接、握手都有时限；对端长时间没有任何动静就断开；失败后记录并等一会儿重连 |
| `MyReverseWebSocket` | Upgrade 请求、两类队列、OneBot codec | `InboundMessage` 入队或 OneBot action write | 连接状态和两类队列 | 401/404 拒绝握手；连接失败或断线后立即接受下一个连接（对端长时间没有任何动静也算断线），仅监听失败时等一会儿重建监听 |
| `OneBotHttpTransport` | HTTP API/Webhook、两类队列、OneBot codec | HTTP action 或 `InboundMessage` | 连接状态和两类队列 | 协议/鉴权错误返回状态码，网络错误记录日志；监听失败等一会儿重建 |
| `OneBotEventDecoder` | OneBot JSON | `InboundMessage` 或忽略结果 | 无 | 非法 JSON 抛异常，由传输边缘捕获；标量字段类型宽容（数字字段字符串化可解析、垃圾值回退默认值，JS 系实现端差异不丢事件） |
| `OneBotEventTranslator`（未接入运行路径，ADR-046） | `InboundMessage`、`BotIdentity` | 平台无关的 `InboundEvent`；会话引用、消息引用与现有出站结构的互换 | 无 | 非 message 事件、指不出会话或发送者的消息、解析不了的编号返回空，不抛异常 |
| `Platform`（插座，ADR-051） | 由各平台实现；现在只有命令行 `ConsolePlatform` | 能力、收到的 `InboundEvent`、往会话里送一条、多带来的工具、关于人与会话的事实 | 由实现决定 | 由实现决定 |
| `DirectConversation`（只有 `kleinbot_console` 在用，ADR-051） | `Platform`、`ChatService`、参与者 → 内部编号的函数 | 收到一条就回一条，送回同一个会话 | 无（历史由 `ChatService` 写） | 按 `ChatReply` 的状态给固定句；出异常时记日志并告诉对方，不影响下一条；多人会话只记日志 |
| `CapabilityBroker`（`Protocol/OneBot`，只有“正在输入”在用） | `poll(now)` 周期调用 | 能力位（`supports(BotFeature)`）与端点摘要 | 探测状态机（互斥锁） | 探测失败冷却后重试；未就绪/不支持一律 false（保守关闭） |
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
| `ToolRegistry` | 工具名/schema | Tool 指针或 schema 集合 | 注册期工具集合；对外的工具名与 schema 只给当前可用的（`available()`） | 未知工具与注册了但当前不可用的工具，由工具循环转换为“未知工具”错误文本 |
| 联网搜索 | query、结果上限、Tavily 配置 | 带 source_id、URL、正文片段和可选时间/分数的 JSON | 无持久化副作用 | 参数不合要求返回错误 JSON；HTTP、鉴权、响应结构或大小异常抛 `ToolFailure`，服务返回的原文只进日志 |
| 图片工具 | JSON 参数、`ToolContext`、`ImageAssetStore` | `ToolResult`（模型文本、出站消息、上下文占位符） | 图片文件和图片元数据 | 找不到资源或视觉/生图失败时返回固定的错误文本，供应商原文只进日志 |
| `ConversationStore` | 用户、消息、关键词 | ID、消息列表 | conversations 表 | DB 不可用时不写；读返回空结果或“没读成” |
| `ImageAssetStore` | 用户、URL/Base64、来源、对话消息 ID | `ImageAsset` 或图片 Base64 | image_assets 表和本地图片文件 | 下载、解码或文件写入失败返回空结果 |
| `MemoryService` | 已完成对话轮次、召回请求 | pending job 或召回文本 | pending、正在提取的那一批、memory 表 | 提取失败不影响当前聊天；首选模型没成按顺序换下一个，都没成这次的请求原样存进学习积压、之后重发（ADR-037） |
| `QueuedMessageSender` | target + `OutboundMessage`（+ 可选 `correlation_id`） | `OutboundDelivery` 入队 | `OutboundMessageQueue` | 不负责协议编码、重试和 socket 生命周期；`correlation_id` 非空的投递由传输层索要回执（R0.2） |
| `DeliveryReceiptRegistry` | 带 `correlation_id` 的投递、OneBot 响应帧 | `DeliveryReceipt`（sent / failed / unknown + 真实 `message_id`）经 `DeliveryReceiptSink` 扇出 | echo→correlation 未决表（互斥锁；echo 与 API 通道分段） | 超时与断连按 unknown 兑现，绝不伪造 sent；HTTP 模式不经本表，发送线程按响应体直接回报 |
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
| [ADR-042](adr/ADR-042.md) | 评测期：冻结回想对账本的写入，并留出只带教导的对照组（已结束） |
| [ADR-043](adr/ADR-043.md) | 主动消息出口与健康汇总器：所有“主动找管理员”的地基 |
| [ADR-044](adr/ADR-044.md) | 学说话：群卡记这个群的说话形态，说话方式（kind=style）记可以带走的具体写法；有多人证据才记、按现场信号带 |
| [ADR-045](adr/ADR-045.md) | 模块分层与包含方向由依赖检查机检 |
| [ADR-046](adr/ADR-046.md) | 核心入站契约（草案）：平台无关的事件类型，由边缘分两段翻译 |
| [ADR-047](adr/ADR-047.md) | 模型用量在统一出口上报：按天累加，另按次留带会话标识的明细 |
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

所有“主动找管理员”的消息走同一个出口（`src/Outreach/`），由出口决定发不发、何时发、怎么合并、记下发了什么。各自检来源只把“这次成功还是失败”报给汇总器（`src/Health/`），由汇总器按来源自己的敏感度档案判断何时报警、何时报恢复。这样来源不用各写一套限频与去重，新来源只在组合根注册一条声明。

边界：

- 出口与汇总器都是通用机制，不认识具体来源，也不写死任何来源的数值；
- 只认平台无关的类型：收件人是组合根给的 `OutboundTarget`，换平台只改组合根那一处翻译；
- 报警不排在模型后面：不经模型的消息在定时线程上当场发出，要用她口吻写的交给渲染执行器（ADR-055）；
- 超出每小时上限的消息留在队列里等下一个名额，不丢弃；队列本身有上限，满了丢最旧的；
- 上报端口是 `Port/HealthReporter.h`，`Dock`、回执适配器与配置自检只包含它。

已知限制：自检只能发现模型调用失败、配置引用失效与部分出站失败；与协议端整体断开时自检消息本身也发不出去。没配管理员时整批丢弃。

去重、限频、两档失败的判断、开关与常量见[卷18 附](tech-max/18-支撑模块.md#附主动消息出口与自检adr-043)。

## 4. 启动和生命周期

### 4.1 启动流程

`ConfigLoader` 在组合根最前面加载配置，只有 `ConfigLoadResult::canStart()` 为 true 才继续。程序版本和配置 `schema_version` 是两个独立的概念。

启动时用到的文件：

- `.config.json`：不存在时生成一份能启动但没接线的骨架；存在但不合法就退出，不覆盖；
- `ModelsName.json`：注册失败时记录错误，后续模型请求无法执行；
- SQLite：各模块的表不存在时自动建，结构旧了自动升级（§10.5）；
- `logs/`：建不了就启动不了，日志是硬依赖；
- `source/soul.md`（默认人格）每次请求现读；`source/facts.md`（部署者写的事实，可选）启动时不读，`affect.enabled` 为真时群聊每次用到才现读（ADR-026）。两个路径都固定，不是配置项。

逐步走读见[卷03](tech-max/03-启动与生命周期.md)。

### 4.2 线程构成

除消息执行器与渲染执行器外都是单条常驻线程，各管一类 I/O 或轮询：

- **主线程**：取入站消息、提交任务、看退出信号；
- **消息执行器**：按 `user_id` 分 lane，同一个人串行、不同的人并行；话题会话的任务以群为 lane；
- **定时线程**：只判断到点没有，不等模型（ADR-055）；会等网络的只有能力探测与群列表刷新，都有时限；
- **渲染执行器**：有上限的第二个执行器，用她的口吻写到期提醒与早安并投递；
- **活动通信线程**：一次运行只有一种传输；
- **后台线程**：长期记忆、群图瞥视、回想、配置面板、日志。

各线程的数量、启动条件、停止方式和出异常之后怎样，见[卷22 §1](tech-max/22-并发与线程模型.md#1-线程清单含数量上下界)；定时线程上的各步见[卷03 §10](tech-max/03-启动与生命周期.md#10-pollingthread定时任务)。

### 4.3 退出顺序

退出是依赖方向的反向释放，顺序不能随意换：

1. 设 `running=false`，放开正在等协议端答复的线程；进行中的模型、语音请求随之取消；
2. 消息执行器最先收：它的活动任务还会往长期记忆与瞥视里投任务。没开始的任务丢弃；
3. 瞥视、长期记忆、回想依次收，各自丢弃还没处理的；回想在定时线程之前收，之后定时线程上的 `pump` 是空操作；
4. 定时线程，再是渲染执行器（它唯一的提交方是定时线程）；没送出去的提醒留在“发送中”，下次启动补发；
5. 通信线程、面板线程，日志线程最后。

被取消的请求一路带着“已取消”传回，不解析空响应、不继续工具循环；被取消的回想不写反馈与认识，游标不动。

信号处理器只写一个标志。清理完成前再次收到退出信号时直接强制终止，允许牺牲未完成的写入，换“明确连续中断时马上结束”。

完整的关闭调用与每一步的理由见[卷03 §11](tech-max/03-启动与生命周期.md#11-退出流程resourcecleanup)。

## 5. 入站消息处理

面板与日志里 `forward_websocket` 显示为“服务器模式”（协议端作服务器、Klein 主动连出），`reverse_websocket` 显示为“客户端模式”（协议端主动连入 Klein）；配置值、接口字段与代码类型名不变。

三种传输的收发循环、时限、鉴权与错误处理见[卷05](tech-max/05-网络与OneBot传输层.md)，时限与重试间隔集中在它的[时限表](tech-max/05-网络与OneBot传输层.md#时限transporttiming)，都是代码默认值，不是配置键。

### 5.1 服务器模式 WebSocket（forward_websocket）

Klein 连协议端的 Universal 路径，同一个连接既收事件也发动作。解析域名、连接、握手都有时限，并随时响应停止信号（#40）；断了等一会儿重连，对端长时间没有任何动静也当断开。

重试日志按原因限频，三种传输共用一份。日志里必须带本程序配置的地址：`Connection refused` 等系统错误原文不含端点，只看原文无法定位是哪套配置。

### 5.2 客户端模式 WebSocket（reverse_websocket）

Klein 监听一个地址，同一时刻只服务一个连接，没有多客户端广播或连接池。先验 Token 与路径，不对就拒绝握手；升级成功后与服务器模式共用同一个会话实现。

监听器常驻：拒绝握手、握手前出错或会话断开都只结束这一个连接，只有监听本身失败才重建。否则重连的协议端会撞上停听的空档。

两种模式不能共用同一个地址：加载配置时会扫描全部传输档案，重合就告警，但不阻断启动，因为用户可能保留多套档案按需切换。

### 5.3 HTTP 通信

`OneBotHttpTransport` 是一套完整模式：一条线程把出站动作 POST 给协议端，另一条收协议端上报的事件，按签名或 Token 鉴权。签名用恒定时间比较，日志不输出 Secret 或签名原文。

事件服务是明文 HTTP，公网 TLS 由反向代理终止。多条连接同时读、按连上的先后处理，一个不发数据的连接不会挡住别的事件；单个请求出错只影响它自己（#40）。

### 5.4 队列模型

- `InboundMessageQueue` 保存协议适配器产生的 `InboundMessage`；
- `OutboundMessageQueue` 保存协议无关的 `OutboundDelivery{target, OutboundMessage}`；
- 一次运行只有一个活动传输消费出站队列，OneBot 编码发生在传输边缘，所以队列不绑定协议。

两个队列都由 `main` 持有，`tryPop` 在一把锁里完成判断与弹出。它们不持久化、没有确认、也没有容量上限；背压在消息执行器那一层。出站发送失败会丢失当前投递，要知道送没送到的带 `correlation_id` 等回执。

**入站连发合并（私聊）**：短时间内连发的几条私聊文字攒成一批提交。合并只改时机，不改回复条数：N 条入站就有 N 次回复，绝不拼接成一条让模型一次回完；给模型的只是“后面还有哪几条”的事实。不新增线程，不做配置项。放行条件与常量见[卷07 §4](tech-max/07-消息调度与路由.md#入站连发合并r222026-11-08私聊范围)。

### 5.5 工作线程和长度检查

主线程把消息按 `user_id` 提交给 `KeyedTaskScheduler`。工作线程先分流 notice / request 事件，再做长度粗检与过滤，过滤前后都交给观察通道看一眼，最后才进 `Message::handleMessage`（[卷03 §9](tech-max/03-启动与生命周期.md#9-inboundhandlerworker-里的第一站)）。

长度检查按协议端原始报文的字节数乘一个系数放宽，不是 tokenizer，不能等价于模型 token 数。超长的消息不经观察通道。

### 5.6 普通聊天精确时序

从入站到出站的完整走读见[卷19](tech-max/19-端到端流程走查.md)，`reply` 内部见[卷10 §1](tech-max/10-ChatService与Agent循环.md#1-reply-主流程图)。下面是不能打破的时序约束：

- 用户消息在模型调用前落盘，因此模型失败时可能留下没有 assistant 的 user 消息；
- `buildChatRequest` 返回模型配置和 history 的值拷贝，外部 HTTP 期间不持有会话锁；
- 工具回合只修改这一次请求的 history；
- 只有最终成功且非空的 assistant 文本会写进历史；
- 长期记忆靠 user/assistant 两个 SQLite ID 回溯原文；数据库降级时 ID 为 0，证据回溯能力随之下降；
- sender 入队成功不代表已经送到：带 `correlation_id` 的投递才有回执，回执有三种，“不知道”不能当成功。

### 5.7 命令路径精确时序

聊天之前先过命令注册表：匹配到就执行、发出结果并结束，不进模型；没匹配到才进普通聊天。权限由注册表集中校验。

匹配与参数提取都用 `plain_text`（去掉 CQ 码与首尾空白）。用 `raw_message` 时，群里 @ 机器人会带上 `[CQ:at,…]` 前缀，全等命令永远命中不了；`raw_message` 只留作诊断。

### 5.8 异常边界

- 每条消息是受保护的一步，单条出错不影响后面的，也不会使工作线程退出；
- 回应途中出异常时，这一轮什么都没发出去就回一句固定的提示，已经发出过东西的不补；异常原文只进日志（[卷07 §5.2](tech-max/07-消息调度与路由.md#52-handlemessage-与-respond总入口逐段)）；
- Tool 执行异常由工具循环接住，转为工具结果；
- HTTP adapter 不应抛出跨越 Dock 的异常，应返回统一错误 DTO；
- 任何 catch 都不能在状态只更新一半后伪装成功，尤其是 reset、append 和 schema migration。

## 6. JSON 解析与消息过滤

`OneBotEventDecoder` 在网络边缘把 OneBot 事件投影为 `InboundMessage`，业务队列只保留规范化字段和报文大小，不保留协议 JSON。字段见[卷06 §2](tech-max/06-消息模型与队列.md#2-inboundmessageinboundmessageh入站消息的规范化形态)，各消息段怎么解析见[卷05 §8.2](tech-max/05-网络与OneBot传输层.md#82-事件解码oneboteventdecodercpp)。

第二段翻译 `OneBotEventTranslator` 把 `InboundMessage` 变成平台无关的 `InboundEvent`（ADR-046，契约草案）。它目前只被测试使用，没有接进运行路径，下文描述的处理都仍基于 `InboundMessage`。

**外部文字进入程序时就转成合法 UTF-8，内部只流通合法文本（#23）**。JSON 库遇到不合法的 UTF-8 会抛异常：解析时整条消息作废，序列化时整次请求作废。所以 OneBot 事件与响应、模型与搜索服务的返回、工具结果、命令行输入、人格文件与部署者事实在入口经 `utils::toValidUtf8`，网页按声明的编码经 `utils::charsetToUtf8` 转码（都在 `utils/Encoding`）；坏字节换成 U+FFFD，不丢整条。配置文件例外：不合法就报错，不替人改。截断文字统一用 `utils/TextSplit` 里的函数，切口落在字符边界上。

过滤分为两层：

1. 网络层：只滤掉心跳这类明显无关的事件；
2. 业务层：群聊总开关关着时不回应群消息；开着时要求消息的 at 段中明确出现机器人 QQ 号，按结构化的 `mentioned_ids` 判断，正文里出现号码数字不算；私聊直接允许。

notice/request 事件不进入 `Message::classify`：`InboundHandler` 按 `post_type` 分流给 `EventRouter`，按路由键分发，没有订阅者的静默丢弃。现在只有好友申请有订阅者：交给主动消息出口通报管理员（§3.9），绝不代为处理。进群欢迎与戳一戳曾经做过，因为模型对事件场景持续输出应答式的退化文本而撤下，重做要先解决模型侧的问题；教训见[卷07 §5.1](tech-max/07-消息调度与路由.md#51-classify两行分类器)。

以前没有聊过的人在私聊里说第一句话时，只在 system prompt 里注入这个事实，怎么开口由她自己定；部署者不算。

## 7. 意图路由和消息输出

### 7.1 意图分类

`post_type` 不是 `message` 的是系统事件，其余都是普通聊天。图片不单独分类：`ImageAssetStore` 先下载并登记，再把占位符追加到本轮文本。没取到时写明“[图片，没取到内容]”，不当成对方什么都没发。

一条消息怎么写给模型只有一份规则：`Application/InboundDescription`（#29），对话路径与群缓冲共用。没有文字时也写一句对方发了什么：空的 user 消息会让模型答非所问。

### 7.2 命令系统

命令是用户以 `#` 显式触发的确定性操作：自己声明匹配条件和要不要管理员，`CommandRegistry` 按注册顺序取第一个匹配的，并在执行前集中校验管理员。命令返回语义消息，不拼 CQ 码。

与工具共用的业务逻辑写成 Action，命令只是它的一个入口（ADR-014）；没有第二个入口的旧命令不强求迁移。各命令见[卷08](tech-max/08-命令体系.md)。

### 7.3 出站消息

语义消息有 `TextMessage`、`ImageMessage`、`MusicMessage`、`VoiceMessage`，字段见[卷06 §3](tech-max/06-消息模型与队列.md#3-outboundmessageoutboundmessageh语义出站消息)。投递是目标加语义消息，另有可选的回应元数据（引用哪条、@ 谁）与关联键。

投递不含 socket payload，协议编码只发生在传输边缘，所以换协议不用反向解析队列里的字符串。

她的一次回复就是一条消息，私聊与群聊相同：换行和空行原样保留，只在超过上限时按字符硬切。群里被 @ 时只有本轮第一条带引用和 @，不重复指向同一条。上限与分段间隔见[卷07 §5.4](tech-max/07-消息调度与路由.md#54-dispatchtext整段单发messagecpp)。

## 8. 普通聊天服务

### 8.1 有状态聊天

`ChatService::reply` 收一个由 `Message` 填好的 `ConversationScope`（ADR-048），里面分开写明谁在说话、历史读写谁的、人格与模型取谁的，以及召回和卡片够得着哪些。`ChatService` 只照着用，不推断字段之间的关系，也不知道这是私聊还是群聊。现在私聊与群里被 @ 都填说话人自己。字段表见[卷10 §1.1](tech-max/10-ChatService与Agent循环.md#11-这次回复的边界conversationscopeadr-048)。

一次回复是：用户原文落库 → 装配请求（人格、裁切后的历史、工具表）→ 自动召回 → 模型与工具循环 → 她的话落库 → 送去提取长期记忆。循环轮数有上限，到顶时让她用已有的材料收尾。流程见[卷10](tech-max/10-ChatService与Agent循环.md#1-reply-主流程图)。

**临时材料不进历史**：群背景、群卡、人物卡、她的认识、现场事实都只附在请求副本的最后一条 user 消息上，不落库、不参与记忆提取和自动召回的查询。部署者事实与私聊对方的卡片是稳定文本，进 system。群聊里各样材料怎么拼见[卷23](tech-max/23-观察通道与话题会话.md)与[卷14](tech-max/14-长期记忆系统.md)。

**判定器可以让她不回应 @**：只在 `affect.enforce=true` 且策略不是基线时。这时不请求表达模型、不发任何东西，这条 @ 也不写进她与对方的私聊会话（ADR-031）。

**会话拆分打开后群里被 @（ADR-050，临时开关 `kConversationSplitEnabled`，默认关）**，群有自己的边界：

- 不读也不写提问者的私聊历史，没有滚动摘要；人格与模型取管理员的；
- 自动召回只带来自群的，她自己去翻才看得到私聊里的，并标明出处；
- 在场的人只带别人能知道的称呼与备注（ADR-052，§11.8）；
- 她真的说出口之后才送去提取长期记忆，来源是这个群；
- 动自己那份对话的命令（重置、删除上条）在群里不执行；
- 只在群里 @ 过她的人第一次来私聊，看 TA 有没有人物卡来判断聊没聊过；长期记忆关着时没有卡片，仍算第一次。

逐项做法见[卷07 §5.2](tech-max/07-消息调度与路由.md#52-handlemessage-与-respond总入口逐段)。连续上下文（ADR-056）也打开、群有观察、计划没有生效时，这些材料不再每次重拼，而是接在这个群的连续上下文后面（[卷23 §5.1](tech-max/23-观察通道与话题会话.md)）；`ChatService` 只收下现成的历史，不知道它从哪来。

**她的话与程序的报错分开传（#25）**：`ChatReply::status` 说明这次回复是哪一种，`text` 只放她的话。程序出错或模型没给内容时，由 `Message` 换成一句固定的“系统提示”：不写助手历史、不进长期记忆、不记进群缓冲、不算她应答过，供应商返回的原因只进日志。混在一起传，报错就会被当成她说过的话记住、回想。回答被截断或拦下时，她的话保持原样，提示另发一条。各种状态与文案见[卷10 §8](tech-max/10-ChatService与Agent循环.md#8-chatreply-契约)。

### 8.2 无状态聊天

`replyInCharacter` 用同一套人格装配写一句话：不带历史、不带工具、不写会话、不入长期记忆，有时限，失败返回空串由调用方决定怎么降级，绝不把错误文案当回复发出。早安与提醒走这条路，避免定时消息污染用户会话（[卷10 §7](tech-max/10-ChatService与Agent循环.md#7-replyincharacterv241-t6人格化单轮路径)）。

有状态聊天对所有用户开放，不看是不是管理员。“以前没有聊过”只看库里有没有这个人的行，不看上下文起点，所以重启和 `#重置对话` 都不会把老朋友当成新朋友；查不出来时按聊过算。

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
- 每轮她用工具说话、沉默或离场。发进群里的只有 `group_say` 的文字和离场的最后一句；直接写出来的文字一律当作沉默，因为她常把“为什么不说话”写成一句旁白（ADR-017 的 L3 护栏，`Perception/EngagementTurn`）。
- 会话轮用 `ChatService::requestInCharacter`：历史与工具由调用方给定，不读任何人的私聊会话，不落库，不进长期记忆。
- 它也能看图、画图、搜索、发语音、写卡片，名单由组合根给，管理员工具永不开放。工具以群的身份执行，只看得到本群的图。
- 提示词先讲看懂再开口：不懂就问一句或查一下，装懂是最尴尬的行为；不写长规则清单，那会让她表演。
- 轮次节流、会话的消息量与不活跃上限、每小时上限都是资源预算，不靠模型自觉。

**入场、出场由她定（ADR-031）。** 程序只留底层护栏与资源预算，不替她决定说不说。在场账本（`affect::GroupPresence`，ADR-024）记下她主动说了几句、别人说了几句，只交给判定器参考，不当门；唯一的例外是她自己请求的退场，那段时间不主动接话，被 @ 仍回答。被 @ 时她也可以不答。

**决策点（ADR-017）。** 两条群回应路径在请求表达模型之前都经过同一个 `DecisionPolicy`：基线策略复现原有行为，judge 让杂务模型出一份行为计划。`affect.enforce` 关着时计划只进记录（影子），打开才约束表达与工具。judge 出任何错都回退到基线，绝不回退成沉默。计划生效时，她的话发出前再做一次只看结构的核对（ADR-027）。决策、执行与反馈分别记录；每条执行记录带上这次用了哪些工具、各自成没成（只有名字和结果），和拿到了哪些条目的编号（ADR-039），回应不如预期时能分清是没记、记错还是没召回到。

**她自己的认识。** 以下都由 `affect.enabled` 管（群卡、人物卡除外，它们跟着长期记忆的开关走）；关着或内容为空时请求逐字不变：

- **事实卡**（ADR-026）：部署者写的事实是稳定文本，进 system；日期、时刻每分钟都变，放在 user 侧末尾。
- **取用**（ADR-029）：每轮从账本挑几条认识，群聊私聊同一套；私聊只取全局的做法与关于对方本人的。教导优先，按强度截断、按编号输出，强度变化不会改动留下的文字。说话方式（ADR-044）另看现场有没有人在用，私聊看对方最近的话，不按固定比例带。
- **群卡、在场的人、她的认识**三段顺序固定，都在 user 侧，绝不进 system；判定器拿到同样三段（ADR-032、ADR-036）。
- **回想**（ADR-030、ADR-033、ADR-040）：她隔一阵把最近的开口、沉默、离场想一遍，一次看一个场合（现在只有群），写下读法，检验当时用着的认识，增改认识与群卡。怎么写由她定，代码只核对编号、长度、照抄、长数字、昵称与多人证据；部署者的教导改不了。它有自己的工作线程，不占定时线程与群聊的执行。
- **整理**（ADR-041）：只由部署者在私聊里触发，先出方案、看过再执行，最近一次可以撤回。

**连续上下文（ADR-056，默认关）。** 打开后会话轮不再每轮重拼材料，而是在上一轮的请求后面接一段，前缀缓存才接得上；写过的资料每轮核对，有一条不成立就重开。`affect.enforce` 生效的轮次仍走原来的拼法。

**瞥视（ADR-020）。** 观察群里的图片由视觉模型看一眼，写成一行描述存进那条消息的缓冲文字，她因此“看得见”群里的图。它只丰富材料，不触发任何回复；有每群预算与去重，描述与消息同生命周期。

**已知限制。** 群消息不做连发合并（只做了私聊）：群里每条 @ 有自己的决策记录与回执，等 `affect.enforce` 之后再议。常量调整靠真机观察，流程见卷23 §9。

### 10.9 模型用量 model_usage 与 model_calls 表（ADR-047）

每次模型调用记两份：按天、模型、用途累加的总数一直保留；一次调用一行的明细只留一段时间。只存数字与几个名字，不存任何请求或回复内容。统计失败不影响模型调用，也不值得为它久等写锁。

- 按会话的查询一次只能问一个会话，谁能问由调用方用代码限定；现在只有 `query_model_usage` 用它，问的是管理员自己当前的私聊（[卷09 §6.20](tech-max/09-Action与Tool体系.md)）。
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

**业务能力只写一遍（ADR-014）**：`Action` 是纯业务单元，`#命令` 和模型工具都是它的入口；`ActionTool` 按描述符把它包成 `Tool`。没有业务状态、或直连 Dock 与存储的小工具直接写成 `Tool`。注册哪些由组合根显式决定。各工具的参数、行为与权限见[卷09 §6](tech-max/09-Action与Tool体系.md#6-模型工具逐个详解)，清单见[卷09 §7](tech-max/09-Action与Tool体系.md#7-工具-schema-汇总表发给模型的能力清单)。

**开不开放看两件事**：配置开关与依赖是否就绪（`available()`），以及这次对话发生在哪（`offeredIn()`：私聊、群聊、管理员私聊）。工具始终注册，不可用的不出现在工具表里，模型硬叫也按未知工具拒绝。教她、翻看、回想、整理、查模型用量这几个只在管理员私聊里开放；只记事实的（人物卡、群卡）不要求管理员。工具实例由全体用户共用，这次是谁、在哪、看得到谁的卡片都走 `ToolContext`，由调用方给，不做成模型能填的参数。

**工具循环只有一份**（`Application/ToolLoop`，ADR-022），私聊、群里被 @ 与话题会话轮共用：模型要工具就执行、把结果接在这一次请求后面、再请求，直到她给出回答、工具声明结束，或到了轮数上限。轮数上限防的是反复调用造成死循环和费用失控；到顶时保留工具表、在末尾追加一条收尾指令，因为动工具表或 system 会让前缀缓存全部作废。工具往返不写入用户原始对话（§19.7）。产生了直接出站消息的工具一律视为结束，即使它忘了声明，免得图片重复发送。

**工具出错不等于结束这一轮（#26、#61）**：`Tool` 与 `Action` 不自己接异常，由工具循环一处接住，把一句固定的话作为结果交给模型，模型可以改了参数再试，次数只受轮数上限约束。异常原文与外面服务返回的原文只进日志。各种异常给模型的话见[卷09 §4](tech-max/09-Action与Tool体系.md#4-actiontool-适配器actiontoolh)。

**参数归一化**：部分兼容网关会把多个 JSON 对象拼在一起，解析器依次读取并合并；读不完整的仍按参数错误返回，不静默截断（[卷09 §5](tech-max/09-Action与Tool体系.md#5-toolargumentparser畸形参数归一化本卷核心算法之一)）。

**搜索的时间范围由模型定**：使用规则里给它本地日期作锚点，要求按发布日期判断时效；`WebSearchAction` 只校验参数，不替它改写查询，也不按日期过滤结果。抓网页有公网地址校验（[卷17](tech-max/17-联网能力.md)）。

**按计划收窄工具**：判定器的计划可以缩小这一轮开放的工具，工具表、使用规则与执行端用同一份名单；会话动词不受影响。计划给的分寸只写成一条注记提示她，长度不截断（[卷23 附：判定器与计划](tech-max/23-观察通道与话题会话.md)）。

## 13. 模型调用体系

### 13.1 ModelRegistry

模型注册表把模型名对应到供应商的端点、密钥、API 标准与视觉能力，一个供应商条目可以有多个模型名，视觉能力按模型名标注。查找返回拷贝；重载在锁外建好新表再整体换进去，任何失败都保留旧表。

在面板里保存立即生效，不用重启；直接改磁盘上的文件不会被发现。文件格式与宽容加载规则见[卷11 §2](tech-max/11-模型调用层.md#2-modelregistry模型注册表)。

### 13.2 Dock 和端口抽象

`Dock` 按 `api_standard` 把请求交给 `OpenAIStandard` 或 `AnthropicStandard`，统一暴露 `RequestChat`、`RequestVision` 和 `RequestDraw`。不支持的 API standard 返回错误结构，不让调用方直接操作适配器。

每种情况下适配器返回什么、重试规则，以及结束原因、思考内容、图片格式、用量的处理，约定写在 `Port/LLMPort.h` 开头；对照表见[卷11 §3.1](tech-max/11-模型调用层.md#31-适配器的约定)。

### 13.3 OpenAI 兼容聊天

载荷与解析见[卷11 §4–§5](tech-max/11-模型调用层.md#4-chatpayloadbuilder两种协议的载荷工厂)。几条决定：

- **只重试还没送到对方的请求**。发送或接收途中断开时对方可能已经处理并计费，重发会重复付费；超时也不重试。
- **坏响应不当作回答**。HTTP 200 但不是 JSON、或没有回复，都换成本地的失败码和一句固定的说明，不往正文里填占位文字。
- **部分服务不认采样参数**，首次返回 400 时去掉它们再发一次。
- **图片只存在于当前请求**，不写入聊天历史或 SQLite，日志只记数量。

**当前图片按能力路由**：主模型声明了视觉能力时，图片附在最后一条 user 消息上，一次调用完成理解和回答；否则留占位符，由模型调 `inspect_image`。供应商明确拒收图片时去掉图片重发一次，超时、鉴权失败和普通服务异常不触发这个降级。历史图片始终按需读取，避免每轮重复发送。路由结果的指令追加在 user 消息尾部而不是 system：每轮互斥的内容放进 system，会让图片与文本交替的对话反复作废整个前缀缓存。规则见[卷10 §4](tech-max/10-ChatService与Agent循环.md#4-图片路由与降级routecurrentimageaskfirst)。

### 13.4 Anthropic 和其他外部适配器

Anthropic 适配器属于同一 `LLMPort` 抽象，把统一请求转成 Anthropic 原生协议（含工具调用、图片）并解析回统一响应；图像生成明确返回不支持。新增供应商应实现 `LLMPort`、在 `Dock` 注册，不应把供应商字段泄漏到 `ChatService`。

Anthropic 的提示缓存必须显式打断点，不能依赖网关代为注入；OpenAI 兼容路径依赖供应商自动前缀缓存。断点打在哪、为什么，见[卷11 §6](tech-max/11-模型调用层.md#6-anthropicstandard-差异点anthropicstandardcpp)。

**前缀稳定性的总原则**：system 只承载会话级稳定内容（人格、静态规则、当日日期、部署者事实），每轮变化的内容（图片路由指令、召回证据、工具轮次到顶的收尾指令、现场事实）一律注入消息流尾部，注记只存在于当次请求、不落库。

GPT-SoVITS 是独立的能力，不走 `Dock`（§14.3）。

### 13.5 用量与用途标签（ADR-047）

`Dock` 是全部模型调用的唯一出口，每次调用结束后经 `Port/ModelUsageReporter.h` 报一次用量，取消的不报。用途标签与会话标识由调用方给，对 `Dock`、端口和存储来说都只是一段不透明的文字：不解释、不列枚举、不交给适配器，所以请求体里没有它们。会话标识的写法只在平台边缘。统计是旁路，出任何错都不影响调用。

哪些标签算私聊、哪些算群聊只写在 `Port/UsageLabels.h`；哪个调用点给什么见[卷11 §3.3](tech-max/11-模型调用层.md#33-用量上报用途标签与会话标识adr-047)。

## 14. 视觉、图片、语音和音乐

### 14.1 图片识别

图片先下载进资产库、历史里只留占位符，再按主模型的能力决定直接附上还是交给 `inspect_image`（§13.3）。支持视觉的主模型一次调用就能处理当前图片，专用视觉模型兼容纯文本主模型，两条路都不必每轮重发历史图片。

边界：Tool 路径依赖模型正确调用工具，所以注记里要分清“图片已附上”和“只有编号”；下载图片没有 URL 白名单、内网地址阻断和内容安全扫描，依赖“地址来自 QQ 图床”这个假设。细节见[卷16](tech-max/16-图片资产系统.md)。

### 14.2 图片生成与重新发送

`generate_image` 生成新图，`send_image` 重发已有的图；命令 `#生成图片` 与工具共用 `Action/ImageGeneration`，只在结果怎么说上不同。

- 发出图片就结束本轮，不再请求模型：避免重复生成，或把历史占位符误报成新结果；
- QQ 上只发图，不附“图片已生成”之类的话，也不展示内部编号；
- 查询按用户隔离，拿不到别人的图；群里先查群资产库（§18.1）；
- 要求修改或换一版时必须重新生成，不能拿旧图冒充。

### 14.3 语音

没有每人语音模式，用不用语音由她决定：对方明确要求语音时她调用 `send_voice`，平时以文字为主（ADR-025）。对话路径上它结束本轮、不再另发文字，话题会话轮里它是与 `group_say` 并列的定案动词。管理员的总开关开着、语音服务也连得上时才开放。

合成失败就改发原话的文字。历史与群缓冲里存的都是原话，不存音频。音频写在系统临时目录，投递落定后由传输层删除：队列没有重试，消息一旦离队，附件就不再有用。细节见[卷09 §6.3](tech-max/09-Action与Tool体系.md#63-sendvoicetool-send_voice2026-11-16-起取代-set_voice_modeadr-025)、[卷11 §7](tech-max/11-模型调用层.md#7-voicegpt-sovits-客户端voicecpp)。

### 14.4 音乐

`#搜歌` 查网易云，取第一个结果发音乐卡片。没有多候选交互、平台抽象或结果缓存（[卷18 §4](tech-max/18-支撑模块.md#4-cloudmusicid网易云搜歌submodules)）。

## 15. 定时提醒

`ReminderStore` 管怎么存，`ReminderService` 管什么时候响，提醒的几个 Action 管模型怎么用。流程、表与常量见[卷15](tech-max/15-提醒系统.md)。

### 15.1 注册路径

自然语言里的时间完全由模型解析，工具侧只做严格校验，不合格就告诉模型原因让它改了再试。校验里最要紧的一条是格式往返比对：不这样做，“2 月 30 日”会被系统函数悄悄换成 3 月 2 日。每人待触发的条数有上限；条数没核对成时宁可不设。

### 15.2 存储与调度

先落库再进内存队列，触发只看内存队列。同一秒可以有多条。取消要校验归属，防止模型伪造编号删掉别人的。每条记着是在哪个会话里设的（ADR-052），会话拆分打开、在群里列提醒时用来说明出处；这一列补不上时提醒照常设、照常响。

### 15.3 触发与送达

定时线程只取出到期的、交给渲染执行器，自己不等模型（ADR-055）；执行器上用她的口吻渲染再私聊送达，模型没写出来就直发原内容，不让提醒无声丢失。

送没送到看回执（#27）：送到才算完；明确失败的隔一会儿重试，次数有限，用完了标成失败、留在库里能查到；“不知道”可能已经送到，按送达处理，不重发。

### 15.4 重启恢复

启动时从库里重建队列。漏触发的、停在“发送中”的，在补发窗口内的立即补发并说明迟到，更久的一次性提醒丢弃、重复提醒滚到下一次。库没读成时这次运行不响，库里的不动，下次启动再补。

## 16. 配置和部署

### 16.1 配置加载管线

配置分三段：`ConfigLoader` 把 JSON 读成只属于 `Configuration` 的不可变 `SchemaConfig`；`Bootstrap` 把它映射成 `RuntimeSettings`；组合根再把各模块自有的 Options 注入消费者。业务模块不读取 JSON、不包含 `Configuration/`、不使用字符串键，`RuntimeSettings` 也不向内传递。依赖检查会拒绝违反的包含。

底层不调用 `exit()`，所有问题统一返回为诊断，由组合根决定是否启动：可选字段有问题用默认值，不完整的可选能力被关闭，身份、默认模型、活动传输这类缺了就没法工作的才拒绝启动。未知字段只告警。

**重载只有一个入口（ADR-023）**：`#刷新配置文件` 与面板保存都经 `ConfigReloader::reload()`。候选配置先完整加载和校验，不能启动的不发布、旧快照继续用；发布成功后按规则表把变化的键分成“已生效”和“需重启”两类如实反馈。差异只记字段路径，不记值。哪些键属于哪一类见[卷04 §5](tech-max/04-配置系统.md#规则表与影响等级configrulescpp-全表)。

**模型名引用**：配置里写的模型名统一对照注册表。启动与重载只记日志；面板保存只拦“这次弄坏的”，原本就失效的只告警。否则部署者先加新模型、再改默认模型时，会被旧故障两头堵死。

### 16.2 配置领域

每个长生命周期模块有自己的一份 Options，只含它要用的字段。字段、默认值与范围见[卷04 §1](tech-max/04-配置系统.md#1-schemaconfig全部字段参考schemaconfigh)，映射见[卷04 §4](tech-max/04-配置系统.md#4-bootstrap-映射runtimesettingscpp)。

通信配置写成多份命名 Profile，由 `communication.active_transport` 选一份；协议目前只支持 `onebot`，新协议通过独立的协议配置和 codec 扩展，不改变业务消息队列。

Token 和 API key 可以直接写，也可以引用环境变量；诊断不得包含 Secret 原文。无密钥模板是仓库根目录的 `config.example.json`。

### 16.3 Web 配置面板、配置写回与首次引导

接口、写回步骤、前端各页见[卷04 §6–§8](tech-max/04-配置系统.md#6-配置写回configwriter)。几条决定：

- **页面是部署的一部分**：`panel.html` 按请求现读，改了刷新浏览器即可；缺失时显式报错，不做内嵌兜底副本；
- **写回的是合并后的原始文档**，不是反序列化再写出，所以环境变量引用与未知字段往返后逐字保留；
- **写回比读取严格**：类型不符的值加载时会被丢弃或换成默认值，照样落盘就成了“保存成功”而运行时悄悄失效，所以拒绝写盘；
- **浏览器拿不到密钥明文**：下发时换成掩码，留空表示保持原值；数组里的密钥按身份恢复，不按位置，免得删除或重排后把一家的密钥写给另一家；
- 整份原子替换；两条保存路径共用一把锁，检查、写盘、重载整段串行；
- 字段旁的“立即生效 / 需重启”由规则表推出，不手写；
- 面板默认只绑回环地址，接口都要访问令牌，页面本身不含数据可以匿名打开。

首次运行没有配置文件时生成一份占位骨架并启用面板，访问令牌只在生成的那一次完整打印：标准输出常被重定向到文件，谁能看日志谁就能改配置（#46）。文件已存在时一律不覆盖，包括损坏的。

### 16.4 推送门（已移除）

外部脚本经 HTTP 投递消息的入口已从主干移除（Issue #14）。以后若需外部投递入口，另立契约，不原样恢复。老配置里残留的 `push` 段只告警（[卷04 §1.13](tech-max/04-配置系统.md#113-push已移除)）。

### 16.5 运行目录

从可执行文件所在目录运行，相对路径才能正确解析。目录里有什么见[卷02 §5](tech-max/02-构建体系与依赖.md#5-产物与运行时布局)。配置、数据库、日志、图片都是运行时数据，不进仓库。

可执行文件名不带版本号、架构与哈希，统一用 `--version` 查。版本号唯一来源是 `CMakeLists.txt` 的 `project()`，其余信息在构建时生成，内容不变就不触发重编（[卷02 §2.4](tech-max/02-构建体系与依赖.md#24-版本头生成机制)）。

依赖来自哪里对生产代码不可见：Linux 默认用系统包，Windows（带 POSIX 线程模型的 MinGW-w64）用固定版本、校验哈希的捆绑依赖，发布版只依赖 Windows 系统 DLL（[卷02 §3](tech-max/02-构建体系与依赖.md#3-依赖策略cmakedependenciescmake)）。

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

`Log` 是单例，写文件在专用线程上。警告及以上进日志文件，INFO 与 DEBUG 只上终端；DEBUG 日志只在 `DEBUG` 宏下编译。各级别去向、文件命名与截断见[卷18 §1](tech-max/18-支撑模块.md#1-log异步文件日志单例loghcpp)。

**聊天原文、模型输出、令牌不进标准输出与日志（#46）**：INFO 及以上只写能定位问题的派生信息——会话种类与号码、消息编号、字数（UTF-8 码点）、原因。INFO 虽然不进日志文件，但标准输出常被重定向到文件，所以同样受限。

- 两个公用的写法在 `Log/LogText.h`：`charCount(正文)` 写“N 字”；`reasonOf(异常)` 写异常原因，去掉 JSON 解析异常附带的那段输入，行列号与错误种类保留。
- 原因文字本身会引用原文的两处，写日志时另有说法：说话方式没收的原因（`KnowledgeGuard::reasonForLog`）、行为计划不合格的原因（`BehaviorPlan::errorForLog`）；给她、给部署者看的和存进库的不变。
- 有意保留的例外：主动消息里声明了 `logText` 的来源（目前只有自检提醒，正文是程序写的故障说明，ADR-043）；供应商返回的报错说明（经 `HealthAggregator::sanitizeDetail` 抹掉疑似密钥并截短，排查模型故障要靠它）；`LOG_DEBUG` 里的模型往返原文（只在 `DEBUG` 宏下编译，生产环境不要用 DEBUG 构建）。
- `tests/log_privacy_test.py` 机检（ctest `LogPrivacyPython`）：`src/` 里不直接写标准输出，日志里不直接拼已知装原文或令牌的字段与异常的 `what()`，放行的地方逐条写理由。它只看语句的写法，先存进别的变量再拼进日志的查不出来，要靠评审。

能看到什么：自检（§3.9）在模型调用、配置引用、出站投递出问题时主动告诉管理员；模型用量按天累计、按次留明细（§10.9）；每次回应拿到了哪些条目、用了哪些工具记在执行记录里（ADR-039）。

没有的：结构化 trace ID、请求耗时与队列长度指标、费用折算、给外部探活用的健康检查接口。

## 18. 安全和数据边界

当前必须遵守：

- 不把 API key、QQ ID、SQLite、图片和音频提交到仓库；
- 通过 `user_id` 对 conversations 和 memories 做 SQL 隔离；
- 工具只能通过注册表暴露，模型不能直接执行任意 C++ 函数；
- SQL 使用 prepared statement，LIKE 通配符被转义；
- 群消息默认需要 @ 机器人，降低误触发；
- 管理命令在注册表集中校验管理员 QQ；
- Web 配置面板默认仅绑定回环地址，`/api/*` 使用常数时间 Bearer 校验，密钥值以掩码哨兵下发且写回统一经过完整校验与原子替换；
- 传输层断线或监听失败后等待并重试，避免忙循环；
- WebSocket Token 不写入连接成功或认证失败日志；
- 退出时等待工作线程，避免数据库和服务对象被提前析构。

已知安全缺口：

- 配置文件读取侧没有权限检查，密钥仍以明文或环境变量引用形式存放（Web 面板写回时会把文件权限收紧为 0600，但手工编辑的既有文件不受影响）；
- 图片 URL 下载没有 SSRF 校验和内容安全扫描（大小与时限已限）；抓网页只校验地址本身，域名解析到内网的拦不住；
- DEBUG 构建会在终端打印模型返回的完整响应，生产环境不要用；
- 工具参数由各工具自己校验，没有统一的大小和字段限制；
- SQLite 数据没有自动备份、加密或按用户导出/删除审计。

### 18.1 群资产边界（ADR-019，2026-10-28）

- 群里的图片（任何人发的、她生成的）只存群资产库，有期限和每群张数上限，淘汰时文件随之删除；不进个人永久库，不进 `conversations`（除占位符文本），不进长期记忆。
- 图片工具在群聊先查群库，再查**触发者本人**的个人库；他人的个人资产在群里不可见。会话拆分打开后，触发者本人的个人库只能按 `asset_id` 取（ADR-050）。
- 瞥视描述（ADR-020）是派生文本：只写在群缓冲那条消息的图片占位符里，随那条消息淘汰，不另建表、不进长期记忆、不写日志；视觉模型输出按不可信数据清洗后作为数据写入。
- 功能对等但存储不对等，是设计而非缺陷。

期限与上限见[卷16 附](tech-max/16-图片资产系统.md#附群资产库与作用域解析adr-0192026-10-28)与[卷23 §2](tech-max/23-观察通道与话题会话.md)。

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

管理员权限由 `Command::requiresAdmin()` 声明，由 `CommandRegistry` 统一执行。禁止每个管理员命令自行比对管理员 QQ，否则容易出现：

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

适配器只接收 `ChatModel`、模型名称和统一请求 DTO。不得读取管理员 QQ、group ID、用户人格 map、OneBot 消息或长期记忆数据库。

用户 ID 等调用期信息如工具确有需要，通过 `ToolContext` 传入 Tool；不要把用户 ID 构造注入到全用户共享的 Tool 实例。

### 19.12 所有共享队列操作必须原子化

禁止恢复 `empty() → front() → pop()` 三个公开操作的组合。这个模式在多线程下存在 TOCTOU：检查后队列状态可能变化。

正确接口是单次加锁的 `tryPop()`：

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
- 异常不会穿出线程函数导致 `std::terminate`：由 `utils/StepGuard` 保证，长驻线程的每个独立步骤（一项周期检查、一条提醒、队列里的一个任务）都要经过它的 `run`。任何类型的异常只跳过这一步，记一条带“哪条线程的哪一步”的 ERROR，日志限频。每条线程自己持有一份，不做成单例（[卷22 §1](tech-max/22-并发与线程模型.md#1-线程清单含数量上下界)）。它只兜住意料之外的异常，不重试，可预期的失败仍由各步骤自己处理。有人在等回应的步骤，除了跳过还要交代一句：处理一条消息出错而什么都没发出去时回固定的出错提示，一批消息交不给执行器时回“系统繁忙”；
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

一个键只有真的接通了应用动作，才能标成实时生效（ADR-023）。这条由类型保证：规则表里生效方式只能由 `restart()` 与 `applies(应用函数)` 两个工厂产生，只有 `applies` 能产生 Dynamic，而它的参数是函数引用、传不了空指针；重载反馈与面板的字段说明都按规则表如实写“已生效 / 需重启”，不把快照发布说成运行实例已经更新。候选配置必须先完整加载和校验，再生成 `ConfigDiff`，最后整体发布；应用只在发布成功之后进行，只替换活值快照，不会失败。

运行时生效的唯一方式是活值：模块只持 `const Live<T> &`，每次操作开头取一份不可变快照、之后都用这一份，不把配置值再存回成员；需要按配置维护派生状态时比较快照指针，变了就在自己的锁内重建。禁止业务模块包含 `Bootstrap/` 或 `Configuration/`、持有全局可变配置、自行给配置加 setter 或注册回调。哪些模块持哪份活值见[卷04 §0](tech-max/04-配置系统.md#0-三段式架构)，哪些键属于哪一类见[规则表](tech-max/04-配置系统.md#规则表与影响等级configrulescpp-全表)。开关类对象用稳定外壳（ADR-023 ④），运行时不建也不销对象与线程。

### 19.16 删除语义必须跨层一致

任何“删除对话”“重置用户”“忘记事实”功能都必须回答并同步处理：

- 内存 history；
- `conversations` 原始行；
- `memories` 长期记忆；
- pending memory batch；
- 正在执行的 memory extraction；
- 图片元数据和磁盘文件；
- 用户人格、模型和语音配置是否属于删除范围。

只删除其中一层会产生幽灵上下文、记忆复活、孤儿文件或 UI 与数据库不一致。

## 20. 并发模型与锁约束

### 20.1 共享状态清单

跨线程共享的可变状态只有三类：进程级的停止标志、组合根的活值快照，以及各队列、Store 与服务自己锁内的数据。业务对象之间靠构造引用加值快照通信。每把锁护什么、谁会访问，见[卷22 §3](tech-max/22-并发与线程模型.md#3-同步原语清单)。

### 20.2 当前锁顺序

业务锁先于存储锁，存储锁之间不嵌套；回想的 `forgetGate` 在最外层。具体有哪几条嵌套链见[卷22 §4](tech-max/22-并发与线程模型.md#4-锁的嵌套关系与持锁时长)。

必须守住的：

- 持有会话锁或队列锁时不发外部 HTTP 请求：`buildChatRequest` 返回后先放锁、再调模型；
- 长期记忆的队列锁持有时不碰数据库；
- 撤回、重置与后台提取的先后由单独一把锁保证，等模型回复时不持有它；
- 写认识账本时，先在锁外做完校验与依据核对，再取锁和数据库写锁；
- 活值的锁只在取、换快照指针的瞬间持有，不与任何业务锁嵌套。

### 20.3 并发消息语义

`KeyedTaskScheduler` 以 `user_id` 为 lane：同一个人的任务按提交顺序一条条执行，不同的人并行；每轮只取一个 lane 的一项任务，免得单个用户长期占用 Worker。

任务总数有上限，含正在执行的。满了就拒绝新任务而不阻塞通信线程，并只对原本会被处理的消息回“系统繁忙”。Worker 默认按就绪的 lane 数自动伸缩，配置了 `chat.worker_threads` 就固定。尺寸规则与常量见[卷22 §2](tech-max/22-并发与线程模型.md#2-消息执行器动态线程池的设计核心问题的直接回答)。

### 20.4 关闭语义

各执行器与后台服务都只等正在做的那一件，丢弃还没开始的；正在做的模型请求会先收到停止状态而取消（§4.3）。所以：

- 用户已经得到回复的原始对话仍在 SQLite；
- 最后几轮长期记忆可能尚未提取，重启后不会自动扫描 conversations 补提取；
- 若要保证记忆不丢，应先持久化 extraction job，而不是在 shutdown 中同步调用模型。

## 21. 历史问题档案与防回归规则

| 历史问题 | 造成的后果 | 当前修复 | 防回归规则 |
| --- | --- | --- | --- |
| `Message` 上帝对象同时做命令、会话、模型、语音、协议输出 | 修改一点影响全局，难测试和扩展 | 拆出 Command、USS、ModelRegistry、ChatService、SenderPort | 新业务优先进入独立服务，禁止把状态重新塞回 `Message` |
| Command 的 `handled` 混淆匹配和成功 | 命令失败后错误进入 LLM | `optional<CommandResult>` | 匹配状态和业务结果永远分开 |
| 命令直接生成 CQ 码 | 命令绑定 QQ，转义复杂 | `OutboundMessage + MessageSenderPort` | 业务只返回语义对象 |
| 手工拼 JSON | 双重转义、非法 JSON、维护困难 | 全面使用 `nlohmann::json` | 新 JSON 禁止字符串模板拼接 |
| `GeneratePictureCommand` 自建 Dock | 隐藏依赖、配置和生命周期分叉 | 构造注入共享 `Dock&` | 长生命周期服务由组合根创建 |
| 模型配置使用难读的 pair/vector | 字段位置易错 | `ChatModel` 明确命名 | 不回退无名 tuple/pair 表达领域配置 |
| 临时 `lock_guard` 立即析构、pending 用错锁、front 漏锁 | 数据竞争、未定义行为 | 原子 `tryPop` 和独立 mutex | 不暴露分离 empty/front/pop API |
| 每消息 detached thread | 无并发上限、退出时对象悬空 | 按用户分片、有界且可伸缩的 `KeyedTaskScheduler` | 新线程必须可停止、可 join、有拥有者；消息任务不得绕过调度器 |
| 语音判断散落在回复函数 | 重复判断和职责混乱 | 输出阶段统一判断 | 模型回复函数只返回文本/结构化响应 |
| tool 回合进入长期 history 的潜在设计 | slicing 可能制造孤儿工具消息 | tool history 仅在 request bundle | 工具回合禁止 append/persist |
| 整段 history 读改写 | 并发丢更新、O(n) 复制 | `appendMessage` 增量写穿 | 主路径只能增量追加 |
| admin seed 未走懒加载 | 内存和 SQLite 历史分叉 | public ensure 委托 Unlock loader | 所有首次创建用户必须走同一入口 |
| recall 无 LIMIT | 大历史可能无限回灌 | 每条召回路径都有条数上限 | 所有召回必须有硬上限 |
| reset 只清内存 | 重启后历史复活 | 同步清 conversations 和 memories | 删除功能必须列出跨层影响 |
| 后台提取与 reset 竞争 | 已删除事实被重新 upsert | 记下正在提取的那一批，撤回、重置时作废；写结果与撤回互斥 | 任何异步派生数据都要有版本/取消语义 |
| 配置叶子键扁平化 | 不同分类同名键会覆盖 | 已以 Schema v1、Schema DTO、Bootstrap 映射和模块 Options 根治 | 不恢复字符串键、全局配置或向核心传递 `RuntimeSettings` |
| 运行时刷新无锁 | map/vector 数据竞争 | 不可变快照整份替换（活值，ADR-023） | 模块不自己给配置加 setter，每次操作开头取一份快照 |
| `std::map<timestamp,...>` 存提醒 | 同一秒的提醒互相覆盖 | 每条有唯一编号，同一秒可以排多条 | 时间不能当唯一标识 |
| 图片下载不设上限 | SSRF、内存耗尽、超时 | 时限与大小已限（#41），格式按文件头认（#42），SSRF 未根治 | 上线外部 URL 能力前必须补安全限制 |
| 会话轮把无工具调用的非空 content 当成发言（"宽容规则"） | 她写给自己的旁白被发进群 | 会话轮只认工具调用里的话，判定唯一实现 `Perception/EngagementTurn`（L3 护栏） | 会话轮发言只取 `group_say` 的 text 与离场的 final_text，不得恢复"content 非空即说话"；`EngagementTurnTests` 与 `EngagementTests` 的裸文本用例守住 |
| 配置重载发布语义校验失败的候选：`ConfigSnapshotStore::reload()` 先把诊断移进结果再调 `canStart()`，后者只剩“config 非空”一个条件 | 手改 `.config.json` 出错（如缺 `bot.id`、档案 `path` 不以 `/` 开头）后 `#刷新配置文件` 仍发布坏快照、返回 success=true、反馈“已刷新”，只有 JSON 解析失败或文件打不开才被拒绝；面板保存有 `ConfigWriter` 严格校验在前，不受影响 | 先判 `canStart()` 再移动诊断；失败时诊断完整带回、旧快照不变、差异为空 | `ConfigSnapshotStoreTest.KeepsCurrentSnapshotWhenParsedCandidateHas{Fatal,Error}` 用能解析但不合格的候选（不能只用解析失败的候选测“不发布”）；`ConfigReloaderFixture.ParsedButInvalidCandidateAppliesNothing` 钉住这类候选不触发应用 |

历史问题档案的用途是防止“代码看起来更短”但重新引入过去已经付出代价解决的问题。重构时如果删除某个抽象，应先确认它是否对应表中的历史故障。

### 21.1 小债务设计登记

本表不是立即执行清单，而是每项低利息债务的“未来应该怎么还”。只有达到触发条件，或该债务开始影响可靠性、开发速度和测试能力时，才启动对应改造。

| ID | 当前债务 | 触发条件 | 目标设计 | 推荐迁移路径 | 暂不做的理由 |
| --- | --- | --- | --- | --- | --- |
| DEBT-004 | `InboundMessage` 仍包含 QQ 群/私聊和数字 ID 假设 | 接入 Milky/Satori 时出现字符串 ID、频道或公会语义 | 从多个协议能力交集演进 target/source identity | 新协议先实现 decoder；只有真实字段无法映射时再扩展 variant 或适配器上下文 | 避免在只有 OneBot 实现时凭空设计通用平台模型 |
| DEBT-005 | `ConversationStore` 没有存储端口 | 出现第二个存储后端、内存测试替身或远程存储 | `ConversationStorePort` | 先冻结 USS 需要的最小方法集合；SQLite 适配器实现；测试替身实现；再替换 USS 引用 | 当前只有一个 SQLite 实现，具体类边界已足够 |
| DEBT-006 | Voice 未完全过端口 | 出现第二个 TTS 后端或需要独立测试 | `TtsPort` | 先按现有调用返回值建立最小端口，不把配置字段全部塞进接口；适配器保留协议细节 | 当前主要由 QQ 入口使用，收益低于并发和配置问题。Stable Diffusion 与 Realesrgan 适配器已于 2026-08 移除（生图统一走 `models.drawing`；图片放大暂无内置路径，如重建按 `ImageProcessingPort` + 托管/本地适配器设计） |
| DEBT-007 | `Message` 同时做路由和输出策略 | 出现第二个消息平台或 Message 构造函数继续膨胀 | `MessageRouter` + QQ 入站适配器；输出策略由应用层结果或专用策略对象承载 | 先提取纯函数 `classify`、`dispatchTarget`；保持外部行为；最后迁移资源处理 | 现在它仍然是明确的 QQ 适配器，直接拆分会制造更多对象 |
| DEBT-010 | 长期记忆 pending 不持久化 | 记忆完整性成为产品承诺 | 可恢复的 `memory_jobs` 表或对话 offset 扫描 | 先保存 batch source ID 和状态；worker 幂等；启动恢复未完成任务；保留撤回时作废的语义 | 当前长期记忆是增强功能，原始历史仍可召回 |
| DEBT-011 | 用户手动选的模型只在内存 | 用户要求重启后保留个性化设置 | `user_settings` 表和版本化设置 DTO | 先定义 reset 的设置语义；写入成功后更新内存；启动懒加载；旧用户使用默认值 | 人格已由 `user_persona` 表持久化（见 10.4），手动选的模型重启后跟随默认模型即可 |
| DEBT-015 | 图片下载缺少安全边界 | 开放公网图片或出现恶意 URL | 下载策略对象：协议白名单、DNS/IP 限制 | 响应大小、总时长（#41）与格式（#42）已管；再做 URL/IP 校验；最后接入隔离下载器 | 地址来自 QQ 图床或配置的生图接口，不是模型可控的输入 |
| DEBT-016 | 工具的结构化结果只是一段 JSON 文本 | 有消费方要读结构化字段，或出现文件、表格结果 | `ToolResult` 增加结构化数据和资源引用 | 先保留文本协议；出现第二个消费方时抽交集，并继续禁止工具直接发 QQ | 现在只有模型读结果；图片已经走 `outbound_messages` |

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
6. 新增或删除 `.cpp` 不用改 CMakeLists，构建时会自动发现；
7. 修改请求、响应、表结构或配置时，在同一次改动里更新写着它的那一处文档（§26）；
8. 行为变化必须记录用户可见影响、迁移要求和回滚方式。

### 22.2 新增命令

必须：

- 新建实现 `Command` 的类；
- 通过构造函数注入依赖；
- 返回 `OutboundMessage`；
- 在组合根注册；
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
- 工具一直不给结果时，循环仍能在轮数上限处结束；
- 验证工具回合未写入 conversations。

高风险工具还应在应用层增加权限、白名单、只读模式或人工确认，不能把模型生成参数直接当作可信输入。

### 22.5 修改会话或上下文算法

必须同时检查：

- 冷启动 `loadFrom` 后的顺序是否稳定；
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

新增 `OutboundMessage` alternative 时，必须同步更新所有 sender 的 `std::visit` 分支。`static_assert` 会在遗漏时阻止编译，这是有意的穷尽性保护。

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

1. 上下文按启发式估算的 token 水位裁切，预算只覆盖 history 与摘要，没有拆分 system、工具 schema 与输出预留；
2. 原始历史与长期记忆的候选用 LIKE 取，再做词法打分，没有 FTS5 或 embedding；
3. 长期记忆提取是异步最终一致，进程退出时 pending batch 会被丢弃，撤回之后等着重新提取的轮次也在里面；
4. 用户手动选的模型不持久化，重启后跟随默认模型；
5. 传输层的消息队列没有容量上限，出站没有持久化和重发（提醒除外），背压只在消息执行器；
6. 客户端模式 WebSocket 同一时刻只服务一个连接；
7. 图片下载没有 SSRF 校验；没有图片放大能力；
8. 提醒的每天、每周按固定秒数滚动，夏令时切换日会偏一小时；换时区部署，已有提醒的触发时间会跟着变；
9. 模型协议只有载荷、解析与错误路径的测试，没有连真实供应商的测试；
10. 配置只有一个 Schema 版本，以后升级需要显式的迁移器（数据库的升级已有，§10.5）；
11. 重试、熔断和换模型没有统一策略：对话请求失败就报错，只有回想与长期记忆提取会换模型、会攒着重发（ADR-037）；
12. 日志和运行指标不足以支持完整生产运维（§17）；
13. 群回应请求里的临时上下文 `requestContext` 是裸字符串：只有决策输入结构化成了 `SituationCard`，表达模型侧仍拼字符串；
14. 撤回上一轮之后恢复不了的（ADR-053）：`memories` 没有历史版本，被停用的那一批改写过的更早的同名开放记忆回不来，要等以后再说到（结构化事实有历史，会退回旧值）；存在积压里、行号又是借来的请求，参考过被撤回的记忆时不会作废；没落库的话如果和别的轮次一起已经提取成记忆，撤回时认不出来；实体的名字与别名不记来自哪一行，撤回不收回它们。

## 24. 演进路线

只列方向，具体待办在 GitHub Issues。

### P0：可靠性和数据安全

- 给入站、出站和记忆队列增加容量、拒绝或降级策略；
- 配置 Schema 升级时的显式迁移器；
- 对日志中的外部 URL 做脱敏（聊天原文、模型输出与面板令牌已不进日志，见 §17）；
- 增加 SQLite 备份、健康检查和关闭失败告警。

### P1：上下文和检索质量

- 上下文预算拆分 system、工具 schema 与输出预留；
- 用 SQLite FTS5 替代原始 LIKE，保留 LIKE 作为回退；
- 情感迭代复用现有上下文召回并保留 source evidence；不引入新的 RAG、向量库或平行检索链路。

### P2：持久化会话和运维

- 持久化用户手动选的模型；
- 为长期记忆 pending batch 提供可恢复队列（DEBT-010）；
- 增加结构化日志、请求 ID、延迟、错误率和队列深度指标；
- 增加供应商熔断和对话请求的模型 fallback。

### P3：协议和能力扩展

- 平台插座目前只支持一对一，接多人会话的平台（ADR-051）；
- 支持客户端模式 WebSocket 多客户端和连接状态管理；
- 把图片、音频和音乐能力拆为独立端口；
- 图片安全下载代理。

### 决策层与经历层

- **已放弃的路线**：从群聊原文训练社交行为模型。群聊里注意力分散、实体与隐私噪声多、风格标注主观，又缺少她自己的发言，离线验收不比多数类基线好。以后不要在没有新数据的情况下重走。
- **现在的做法**：先定、再说、后核，把经历整理成可以回滚的认识（ADR-026 到 ADR-044）。现状见 §10.8、§11.8、§11.9，细节见[卷23](tech-max/23-观察通道与话题会话.md)与[卷13](tech-max/13-持久化层.md)。它们都在 `affect.enabled` 后面，默认关；关着时行为与没有决策层时一样。
- **一直有效的约束**：小模型只管要不要回应和怎么接，理解与表达归主模型；计划由代码转成约束，沉默时不请求表达模型；经历、认识与真实执行分开记录，不知道送没送到的不能按成功处理；无人回应和模型自评不自动成为可靠标签。
- **还没打开的**：会话拆分（ADR-050）与连续上下文（ADR-056）已经实现，开关默认关。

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

Windows MinGW 发布构建：

```bash
cmake --preset windows-mingw-release
cmake --build --preset windows-mingw-release
```

生产源码构建为 `kleinbot_core`，主程序和测试分别链接它；GoogleTest 不存在时跳过测试目标，不影响主程序。构建类型、测试开关、ccache 与各预设见[卷02 §2](tech-max/02-构建体系与依赖.md#2-顶层-cmakeliststxt-逐段解读)和[§4](tech-max/02-构建体系与依赖.md#4-cmakepresetsjson)。

内存与数据竞争检查用 `linux-asan`、`linux-tsan` 预设，CI 每次都跑。`tools/console` 是不接任何 QQ 的命令行对话（ADR-051）；`tools/replay` 经真实的会话轮或 @ 回复导出第一份模型请求，供改这两条路前后逐字节对照，不执行工具、不写生产库。为了让导出能重复，这条路上取时间的类构造时都可以收一个时钟，生产装配不传。用法见[卷21](tech-max/21-测试体系.md)。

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
- `docs/technical-design.md`（本文）：写整体——模块边界、数据流、不变量、为什么这样设计、已知限制；不写函数级步骤，不写常量的值，需要时链接到对应的卷；
- `docs/tech-max/`：写细节——流程、表、字段、常量。一个常量的值只写在拥有它的那一卷的一处，带代码里的常量名，别处用名字或说法指过去；
- `README.md`：给使用者看，只写使用者要知道的；
- 会随改动变的计数（多少张表、多少个测试、多少个配置键）不写进文档；
- 文档之间或文档与代码不一致时，一律以代码为准并改文档；
- `docs/adr/`：架构决策记录，一条一个文件，回答“为什么是现在这样”；已采用的不改写正文，决策变了就新增一条；
- `CHANGELOG.md`：面向使用者与部署者的更新日志，只写对外可见的变化；随每次改动维护“未发布”一节，发版时改成版本号与日期；
- `AGENTS.md`：记录跨 Agent 通用的开发流程、构建验证、依赖规则和阶段性文档同步要求，是仓库工作规则的统一来源；一次改动从开工到收尾怎么走、各在哪里登记，只写在它的“工作流程与角色”一节；
- GitHub Issues：待办、缺陷与没排期的想法；本文 §23 的已知限制是当前事实，不重复建成 Issue；
- `CLAUDE.md`：只保留入口说明、必要的架构背景和维护者的当前进度（§12，本地笔记的入口），必须引用 `AGENTS.md`，不得复制一套独立且可能漂移的构建/维护规则；
- `docs/design-notes/`：维护者的设计笔记与迭代日志，记录阶段性设计、代码前调研和待决策方案，不作为最终事实来源；
- `docs/experiments/`：记录实验、性能对比和验证数据；
- `docs/archive/`：保存已经废弃但仍有追溯价值的方案；
- 公开范围（2026-11-24 起）：`AGENTS.md`、`docs/design-philosophy.md`、本文档、`docs/adr/` 与 `docs/tech-max/` 随仓库公开；`CLAUDE.md` 与 `docs/` 下其余目录是本地工作笔记，保持 Git 忽略，不得提交。提交 `docs/` 下任何内容前先检查密钥、真实 QQ 号与群号、聊天摘录和本机路径；
- 对未完成能力使用“未实现”“部分实现”“计划中”，不要使用“支持”造成误导；
- 完成一个有明确边界的开发阶段，或用户要求阶段性总结时，必须回顾并更新当前实现、构建链、打包流程、测试覆盖、已知限制和下一阶段边界；
- 文档同步必须修改已经过时的原描述，不能只在文末追加新结论。
