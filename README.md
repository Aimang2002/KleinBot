<div align="center">

<img src="assets/avatar-rounded.png" width="180" height="180" alt="KleinBot" />

# KleinBot

**基于 C++17 的自托管多模态 QQ Agent**

*KleinBot 是一个以 QQ 为交互载体、在应用层实现多模态感知、工具调用与任务编排的对话式 Agent*

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)](#快速开始) [![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows-lightgrey)](#快速开始) [![OneBot](https://img.shields.io/badge/protocol-OneBot%2011-green)](#简介) [![Agent](https://img.shields.io/badge/Agent-tool%20calling-purple)](#核心特性) [![Multimodal](https://img.shields.io/badge/multimodal-application%20layer-orange)](#核心特性) [![License](https://img.shields.io/badge/license-MIT-yellow)](#开源协议)

</div>

<p align="center"><a href="README.md">中文</a> | <a href="README.en-US.md">English</a></p>

---

## 目录

- [简介](#简介)
- [核心特性](#核心特性)
- [快速开始](#快速开始)
- [配置](#配置)
- [模型接入](#模型接入)
- [内置命令](#内置命令)
- [模型工具](#模型工具function-calling)
- [长期记忆](#长期记忆)
- [运行时架构](#运行时架构)
- [运行资源目录](#运行资源目录)
- [开发与测试](#开发与测试)
- [使用了第三方工具](#使用了第三方工具)
- [开源协议](#开源协议)

## 简介

KleinBot（下文简称 **Klein**）是一个使用 C++17 开发、以 QQ 为交互载体的应用层多模态 Agent。它通过 OneBot 接入 QQ，统一编排文本、图片、语音和音乐等消息，并组合不同厂商的 LLM、视觉、绘图与语音能力。

模型可以根据自然语言自主选择搜索、网页阅读、图片处理、长期记忆和提醒等工具；Klein 负责上下文、工具执行、结果回灌、权限和资源边界，将模型推理组织成可控的任务闭环。

> Klein 不实现协议端本身，而是对接支持 CQ 码的第三方 OneBot 实现。测试使用的协议端为 [LLOneBot](https://github.com/LLOneBot/LLOneBot)，其他兼容 OneBot 11 的实现原则上也可以对接。

## 核心特性

| 能力 | 说明 |
| --- | --- |
| **Agent Loop** | 模型自主决定调用哪些工具、调用几轮，直到给出回答；应用层负责工具执行、结果回灌和边界控制；对产生畸形参数的第三方网关做了兼容 |
| **联网能力** | `klein_web_search` 关键词检索（Tavily，时间策略由模型参数表达）+ `klein_web_fetch` 抓取指定链接正文（超长内容自动按问题摘要） |
| **长期记忆** | 无向量检索的用户资料、偏好与事实记忆，后台自动提取、按需召回，`#重置上下文` 一并清除 |
| **Web 配置面板** | 浏览器中表单化编辑配置（策略类配置节 `affect`/`glance` 只在配置文件手改）：白天（橙）、黑夜（薄荷绿）两套配色，克制的“实验记录”式界面（字段说明常驻、生效方式逐项标注、未保存改动有计数）、密钥掩码显示、保存即校验并原子写回、按影响等级报告变更 |
| **多模态** | 支持视觉的模型直接读图，其余模型自动走独立视觉模型；图片按用户隔离存储为可复用资产 |
| **语音回复** | 对接 [GPT-SoVITS](https://github.com/RVC-Boss/GPT-SoVITS) 的文字转语音；用不用语音由她按对方是否明确要求决定，管理员可全局开关 |
| **定时提醒** | 自然语言注册（模型解析为结构化时间）、SQLite 持久化、每天/每周重复，重启后 24 小时内漏触发的提醒会补发 |
| **消息调度** | 同一用户消息严格串行、不同用户并行，队列满时平滑拒绝 |
| **多平台** | Linux / Windows（MinGW-w64）双平台构建，Windows 产物零外部 DLL 依赖 |

## 快速开始

### 环境要求

- **CMake ≥ 3.21**，以及支持 C++17 的编译器
- **Linux**：GCC + 系统 Boost、curl、SQLite（通过 `find_package` 解析）
- **Windows**：带 **POSIX 线程模型**的 MinGW-w64（推荐 MSYS2 UCRT64/MINGW64），`gcc`、`g++`、`mingw32-make` 在 `PATH` 中。依赖自动获取：仓库内最小 Boost.Asio/Beast 头文件、固定版本的 SQLite 与 curl（Schannel，无需 OpenSSL 和 CA 证书）

### Linux

```bash
git clone https://github.com/Aimang2002/KleinBot.git
cd KleinBot
cmake --preset linux-release
cmake --build --preset linux-release
```

Linux 预设默认 4 路并行编译；装了 ccache 时 configure 会自动启用（`-DKLEINBOT_USE_CCACHE=OFF` 可关闭）。

产物：`build/linux-release/KleinBot`（文件名不含版本号，版本与构建信息用 `--version` 查看）

不用预设时，手动执行 `cmake` 和 `make`（默认就是发布版；调试版加 `-DCMAKE_BUILD_TYPE=Debug`，它会把与模型的往返原文打到标准输出）：

```bash
mkdir -p build && cd build
cmake ..
make -j4
```

产物：`build/KleinBot`

发布版默认不编译测试和评测工具。想要测试，加 `-DBUILD_TESTING=ON`，或改用 `linux-debug` 预设。

> **已有的构建目录**记着上次配置的值，不会自动换成新的默认值。以前不带参数配置出来的目录仍是调试版，要换成发布版执行一次 `cmake -UDEBUG -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF ..`；以前用 `cmake -DDEBUG=OFF ..` 配置过的目录仍是发布版，若还在编译测试，执行一次 `cmake -DBUILD_TESTING=OFF ..`。

### Windows

```bash
git clone https://github.com/Aimang2002/KleinBot.git
cd KleinBot
cmake --preset windows-mingw-release
cmake --build --preset windows-mingw-release
```

产物：`build/windows-mingw-release/KleinBot.exe`（默认静态链接 MinGW 运行时，仅依赖 Windows 系统 DLL）

> 若 CMake 报错 `POSIX thread support`，说明当前 MinGW 使用 win32 线程模型，请更换为带 POSIX 线程支持的工具链。

### 运行

1. 首次运行：工作目录下没有 `.config.json` 时会自动生成一份**包含全部配置节的骨架**（占位值，密钥为空；Web 面板同时启用；访问令牌只在生成的这一次打印，之后在 `.config.json` 的 `webui.access_token` 里找），也可以手动复制 `config.example.json` 为 `.config.json`（点前缀隐藏文件；从旧版本升级请把原 `config.json` 改名，或用 `--config` 指定旧路径）；
2. 准备一个 OneBot 协议端（如 [LLOneBot](https://github.com/LLOneBot/LLOneBot)）并建立通信；
3. 运行可执行文件，向机器人私聊或群内 @ 它即可对话。

查看构建信息（版本号、git 提交、构建时间、构建类型、编译器、libc 版本、架构）：

```bash
./KleinBot --version   # 或简写 -V
```

## 配置

KleinBot 使用 Schema 化 JSON 配置，运行时读取当前工作目录的 `.config.json`，仓库中的 `config.example.json` 是不含密钥的完整模板。根节点按职责划分：

| 节点 | 作用 |
| --- | --- |
| `schema_version` | 配置结构版本，当前必须为 `1` |
| `bot` | Bot ID、管理员、名称、别名（`aliases`，群友对她的另一个叫法，单个字符串如 `"克莱茵"`，留空表示没有；面板不展示，只在 `.config.json` 手改）和群聊策略 |
| `chat` | 默认模型、采样参数、消息限制和 OneBot action 名称 |
| `models` | 模型注册文件、绘图/视觉/轻量模型（后台任务，可选）配置 |
| `voice` | TTS 开关、服务地址和参考音频（音频写入系统临时目录） |
| `memory` | 长期记忆模型、批次和召回限制 |
| `affect` | 决策层：`enabled` 决策记录开关（默认关闭；开着时群聊回复还会带上当前日期时刻与 `source/facts.md`，见[运行资源目录](#运行资源目录)）；`policy` 取 `baseline`（默认，复现既有行为）或 `judge`（worker 模型为每轮产出行为计划）；`enforce` 默认 `false`，即只记录计划不改变回应（影子）；`judge_model` 留空用 `models.worker`。**面板不展示，只在 `.config.json` 手改**（面板保存时原样带回）。开影子：`enabled=true, policy=judge, enforce=false`；四项改了都即生效（下一次群回应决策起）。R1.b 起 @ 回复与话题会话轮都接入决策点：影子期 judge 只写计划（执行记录标 `shadow`），实际回应不变；关闭影子把 `policy` 改回 `baseline` 即可。`enforce=true`（R1.c）让计划生效：冷场/冷启动轮 judge 说不开口就不请求主模型，其余轮按计划给分寸提示并收窄工具；影子期达标前不要打开 |
| `glance` | 群聊瞥视开关与每群每分钟预算，默认关闭。面板不展示，只在 `.config.json` 手改（面板保存时原样带回） |
| `web_search` | Tavily 联网搜索、超时和单次结果裁剪配置 |
| `web_fetch` | 网页抓取工具的正文上限、超时和缓存配置 |
| `storage` | SQLite 与图片资源目录 |
| `network` | 公共代理配置 |
| `communication` | 协议、活动传输 Profile 和网络默认值 |
| `alerts` | 自检提醒开关（`enabled`，默认开）：模型调用失败、配置里引用的模型不在注册表、以及部分消息发送失败（例如群里发不出去而私聊仍正常）时私聊管理员，修好后再报一次“已恢复”；关掉只是不再发这些消息。与协议端整体断开时自检消息本身也发不出去，那段时间只能看日志 |
| `webui` | Web 配置面板开关、绑定地址、端口和访问令牌 |

### 密钥管理

Secret 字段统一支持本地字面量或环境变量两种来源，推荐后者：

```json
{"literal": "local-token"}
```

```json
{"from_env": "KLEIN_ONEBOT_TOKEN"}
```

### 联网搜索（默认关闭）

通过环境变量提供 Tavily Key 后启用：

```bash
export KLEIN_TAVILY_API_KEY="tvly-..."
```

```json
"web_search": {
    "enabled": true,
    "provider": "tavily",
    "api_key": {"from_env": "KLEIN_TAVILY_API_KEY"},
    "search_depth": "basic",
    "max_results": 5,
    "max_content_chars": 2000
}
```

搜索完全由模型自主决策，没有关键词强制触发。搜索证据只注入当前工具轮次，不写入对话历史和长期记忆；模型侧函数名为 `klein_web_search`（避免部分网关抢占保留名 `web_search`）。

### 网页抓取（默认关闭）

`klein_web_fetch` 无需第三方 API Key：

```json
"web_fetch": {
    "enabled": true,
    "max_content_chars": 12000,
    "cache_ttl_seconds": 900
}
```

抓取流程：本机 curl 下载（大小上限、超时与取消保护）→ 按页面声明的编码转成 UTF-8（GBK、Big5、Shift_JIS 等）→ 提取标题与正文（丢弃 script/style/nav 等噪声）→ 超过 `max_content_chars` 时把「用户问题 + 正文」交给默认模型做原文摘录，蒸馏失败退回 UTF-8 安全截断。结果按 URL 缓存 15 分钟；只允许公网 http/https 地址，本地回环、内网段和重定向到内网的目标会被拒绝。

### 观察通道（默认关闭）

白名单群的只读观察与话题跟进。**总开关与群选择都是运行时状态：在 Web 面板的「群聊设置」页勾选即可，写入数据库并立即生效，无需改配置文件、无需重启。**

它做什么：
- **内容短时缓冲**：被观察群的群聊消息（含 Klein 自己的回复）保留**每群最近 300 条 / 24 小时**（双上限，先到先删），供被 @ 时按相关性挑选上下文——群里聊了半小时某话题后有人 @ 她问"你觉得呢"，她能接上话。并行话题按触发消息的相关性自然分开，不预分割。
- **话题会话**：有人 @ 她直接进入话题；**提到她的名字**（无 @；`bot.name` 或 `bot.aliases` 这个叫法，英文不区分大小写）时，她自己读现场判断是不是在叫她、要不要接（每群每小时有次数上限，避免打扰）；**群聊突然聊爆**（消息速率超过该群基线——基线按群人数与日常对话量自动学习）且没有进行中的会话时，她会按自己的性格判断要不要凑个热闹（同一波热度只看一次）。介入后每群保持**一个话题会话**，每轮自主决定：说话（简短一句）/ 沉默一拍 / 离场（话题翻页、没人接话、话题沉寂都会让她自然收场，单会话最多陪聊 300 条群消息兜底）。会话结束后上下文保留 2 小时供续接，之后自动清理；同群开了新话题，旧上下文立即让位。
- **轻量模型（可选）**：`models.worker` 从注册表里配一个更便宜的模型名承接决策层判定（开启 `affect` 时）与上下文压缩（端点与密钥由注册表条目提供）；不配则回落默认模型。

隐私边界：
- **短时缓冲边界**：原文与发言人 QQ 号只存在上面说的短时缓冲里，**永不进入长期记忆与日志**（日志只写群号、消息编号、字数；调试构建会打印模型往返的原文，不要拿来长期运行）——她旁观的群聊只是短时草稿；她参与过的私聊对话才进永久记忆。
- 私聊与非观察群完全不被观察。
- **群图片同样是短时原料**：群里任何人发的图、Klein 在群里生成的图只存群资产库（每群最近 300 张 / 24 小时，到期连文件一起删），**不进任何人的个人图片库**；群里问「刚才那张图」「识别第二张」在 24 小时内都能找到原料，过期后 Klein 会说找不到。
- **瞥视描述同样是短时派生文本**（开启 `glance` 时）：图片描述只写进该条群消息的缓冲文本，与群缓冲同生命周期，不进长期记忆、不另存。
- **关闭方式**：面板「群聊设置」页关掉总开关（立即生效），或直接改数据库 `perception_meta.feature_enabled=0`。

### 群聊瞥视（默认关闭）

开启后，观察群里每张图片都会被视觉模型（复用 `models.vision`）"瞥一眼"，写成一行描述存进群缓冲，例如 `[image asset_id=gimg_… source=inbound | 表情包：一只猫趴在键盘上，搞笑]`——被 @ 时的上下文、话题判定与主动接话由此能"看见"群里的图。它只丰富上下文，**不会因为看到图而主动说话**；想看细节时 Klein 仍会按需调用看图工具。

```json
"glance": {
    "enabled": true,
    "per_group_per_minute": 6
}
```

- `enabled`：总开关，默认 `false`。需要同时开启观察通道并配置好视觉模型；视觉模型没就绪时日志会说明一次，并在就绪后自动恢复。改了即生效（下一张图起）。
- `per_group_per_minute`：每个群每分钟最多瞥视几张图（1–60，默认 6）。刷屏超出的图标记为「未看（刷屏）」；同一张图（如反复刷的表情包）只看一次，重复出现不计数。改了即生效（下一张图起，已用的次数照常计入一分钟窗口）。
- 表情包与系统表情不额外花钱：QQ 标记为表情包的图片会带上 `sticker` 标记，商城表情/小黄脸直接以 `[表情 …]` 文字记入缓冲。

### 通信配置

使用命名 Profile，通过 `active_transport` 互斥选择一种传输（服务器模式 / 客户端模式 / HTTP）。模式名按**协议端**的角色命名：服务器模式对应配置值 `forward_websocket`（协议端作服务器、Klein 主动连出），客户端模式对应 `reverse_websocket`（协议端作客户端、主动连入 Klein）。一次运行只启用一种完整通信模式；两种 WebSocket 模式都使用单条 Universal 连接同时接收事件和发送动作，`http` 模式组合 OneBot HTTP API 与 HTTP 事件上报：

```json
"communication": {
    "protocol": {"type": "onebot", "options": {}},
    "active_transport": "onebot-http",
    "transports": {
        "onebot-http": {
            "type": "http",
            "api": {
                "base_url": "http://127.0.0.1:3000",
                "access_token": {"from_env": "KLEIN_ONEBOT_API_TOKEN"}
            },
            "events": {
                "bind": "127.0.0.1",
                "port": 8080,
                "path": "/onebot/events",
                "secret": {"from_env": "KLEIN_ONEBOT_EVENT_SECRET"}
            }
        }
    }
}
```

HTTP 的两个方向使用不同认证语义：Klein 调用 OneBot API 时通过 `api.access_token` 发送 `Authorization: Bearer`；协议端上报事件时通过 `events.secret` 对原始请求体计算 HMAC-SHA1 签名（`X-Signature: sha1=<hex>`）。旧版 `events.access_token` 仍兼容。

### 配置校验与热刷新

配置加载统一完成类型转换、默认值填充和语义校验：可选字段损坏时使用安全默认值或关闭对应功能；核心身份、活动协议和活动传输无效时拒绝启动。业务模块不读取配置文件，也不依赖全局配置对象。

`#刷新配置文件` 和 Web 面板保存都会重新读取同路径的配置并完整校验：候选无效时什么都不变，继续使用当前配置；校验通过则发布新配置，能实时生效的项立即生效，其余项要重启机器人后才生效。刷新结果会如实列出已生效几项、哪些项需要重启。

目前改了即生效、不用重启的配置（下一条消息起按新值处理）：

- `chat.default_model`：没有用 `#切换模型` 手动选过模型的用户跟着新的默认模型走；手动选过的保持自己的选择（手动选择只保存在内存里，重启后恢复为跟随默认模型）。
- `chat.temperature`、`chat.frequency_penalty`、`chat.presence_penalty`。
- `chat.max_message_tokens`、`chat.message_survival_seconds`。
- `models.drawing`、`models.vision`、`models.worker` 的 `model`、`endpoint`、`api_key`、`api_standard`：生图、看图、群聊瞥视和后台杂务（话题会话、私聊摘要）下一次调用就用新配置。视觉模型启动时没配好、之后才补上的，群聊瞥视从下一张图起开始；决策层 judge（`affect.policy` 为 `judge` 时）没指定 `judge_model` 时用的 worker 端点同样下一次决策即用新配置。
- `voice.enabled`：改了就把语音总开关置为新值；之后管理员的 `#激活语音`、`#冻结语音` 还能再改，以最后一次为准。只改其他 `voice` 参数时总开关不动。
- `voice.host`、`voice.port`、`voice.reference_audio`、`voice.reference_text`：下一次合成语音就用新参数。
- `memory.model`（没写时跟着 `chat.default_model` 走）、`memory.batch_turns`、`memory.idle_minutes`、`memory.recall_limit`：后台提取最迟一两秒内按新的批次条件挑下一批、用新模型，召回从下一次起按新条数。
- `memory.enabled`：关掉后不再收新的对话轮次、召回不再查长期记忆（只查原始对话），已经排队的批次照常提取完；打开后下一轮对话起照常积累提取。
- `web_search.enabled`、`web_fetch.enabled`：打开后下一次对话（私聊、@ 回复、话题会话轮）的工具列表里就有联网搜索或网页抓取，关掉后下一次就没有（搜索打开但没配 `api_key` 时仍视为关闭）。
- `web_search`、`web_fetch` 的其余参数（`web_search.provider` 除外，它仍要重启）：下一次搜索、抓取就用新值；抓取缓存里已有的条目按存入时的有效期过期，条目上限在下一次存入时按新值淘汰。
- `network.proxy`：模型调用、联网搜索、网页抓取三处一起换，下一次请求就走新代理。
- `bot.group_chat_enabled`：下一条群消息起按新开关处理。
- `bot.name`、`bot.aliases`：下一条群消息起按新名字和别名判断是不是在叫她，她之后的发言以新名字记入群聊缓冲；之前的发言保留当时的名字。`bot.id`、`bot.manager_id` 仍要重启。
- `affect.enabled`：打开后下一次群回应起开始写决策记录（第一次打开时才建决策表，从没打开过的库里没有这些表），群聊回复带上日期时刻与 `source/facts.md`，群聊和私聊都会用上她学到的做法；关掉后不再写新记录、回应与从未开启时完全一致；管理员私聊里认识账本的工具（见[管理员私聊：认识账本](#管理员私聊认识账本)）随之出现或消失（账本表第一次用到时才建）。
- `affect.policy`、`affect.judge_model`：下一次决策起按新策略、新 judge 模型；judge 调用的模型与记录里的 `judge_model` 每次决策按当前配置一起解析，二者一致。judge 每群每小时的调用预算跨切换保留。
- `affect.enforce`：下一次群回应决策起按新值在影子期与生效期之间切换。
- `glance.enabled`：下一张图起开始或停止瞥视（已排队的图照常看完）；仍需要启动时观察通道已开启（群内容缓冲在启动时建立）、视觉模型就绪。
- `glance.per_group_per_minute`：下一张图起按新预算。
- `alerts.enabled`：关掉后不再把自检结果（模型调用失败、配置引用的模型失效、部分消息发送失败）私聊给管理员，汇总器只累积样本、不再判定；打开后按当前情况照常判定（坏掉的问题会补报）。好友申请通报与每日早安不受这个开关影响。注意：与协议端整体断开时，提醒本身也发不出去。

其余配置仍需重启机器人才生效：`schema_version`、`bot.id`、`bot.manager_id`、`chat.worker_threads`、`web_search.provider`、`storage`、通信配置 `communication`、`webui`。`chat.top_p` 已删除（从未送进模型请求）；旧配置里还留着这个键时照常启动和刷新，只给一条“未知字段已忽略”的告警，删掉即可。

### Web 配置面板（可选）

在浏览器中编辑 `.config.json`，替代手工改文件：

```json
"webui": {
    "enabled": true,
    "bind": "127.0.0.1",
    "port": 55346,
    "access_token": {"from_env": "KLEIN_WEBUI_TOKEN"}
}
```

```bash
export KLEIN_WEBUI_TOKEN="自定一个强令牌"
```

启动后访问 `http://127.0.0.1:55346/`，首次打开输入访问令牌即可（令牌先验证、通过后才保存在本机浏览器里，输错会有即时提示；顶栏“清除本地令牌”可以删掉它）。面板为“顶栏 + 左侧导航 + 右侧内容”：导航按用途分“概况 / 角色 / 聊天 / 模型 / 联网 / 系统”六组；顶栏的按钮切换白天和黑夜两套配色，没切过时跟着系统走，选择只记在这个浏览器里；窄屏（手机）上导航收进顶部的“分区”切换条。面板行为：

- 页面文件 `panel.html` 位于可执行文件旁（构建时自动从 `src/WebUI/panel.html` 同步），改动后刷新浏览器即可生效；文件缺失时 Web 面板不会启动（启动日志报 error 级提示），补回文件后重启即可恢复；
- “概况”组的“基础信息”页展示机器人 QQ 头像、昵称、QQ 号、签名（协议端支持时）与 Klein 版本、构建类型、运行时长、通信模式、协议端连接状态；
- “概况”组的“用量”页给私聊、群聊各写出对话输入的合计，再画一个命中率的环：对话的输入里有多少用上了供应商的提示词缓存（单位是 token），下面是每天一根柱；可选今天、7 天、30 天。工具调用之后的后续各轮算在同一次对话里，群里的话题会话算群聊；判定、回想、看图这类后台工作不在这一页。只有总体的数，不分群和人；
- “概况”组的“学习”页给出她从相处里总结出的做法：在用几条、最近新学几条、事后自己觉得成立不成立、最近用上了几条，每天新学、改写、放下各几条；在用的做法列成一张表，可以只看用到的、没用上的或部署者教的，点开一条能看到它是怎么一步步变成现在这样的。只读；要改、要撤回仍在私聊里跟她说。打开过 `affect.enabled` 才有内容；
- “默认人格”页查看和编辑 `source/soul.md`（最多 16384 字节），保存后没设过个人人格的人从下一句话起用新的，聊天记录不清；群聊判定读的也是这个文件；
- 表单化编辑配置节（含未知字段）；策略类配置节（`affect` 心境与决策、`glance` 群聊瞥视）和别名字段 `bot.aliases` 不在面板展示，只在 `.config.json` 手改，面板保存时原样带回、不会抹掉。保存时先跑与启动相同的完整校验，并且比启动更严格：类型不对的值（启动时只告警并丢弃）也会被拒绝，逐字段提示，不会写坏文件；
- 每个字段下方常驻用途说明，名称旁的徽标标出生效方式（“保存后立即生效”或“需重启生效”，由程序里的配置规则表经 `GET /api/config/effects` 推出，与刷新结果一致；读不到时不标），页头统计本页各有几项；
- 改过的字段、分区与保存栏都会标出未保存的改动处数，“重新读取”、清除令牌或关闭页面前会先确认；保存被拒时，出错字段下方写明原因，页顶列出全部问题，“前往”可直接跳到对应字段；
- 文件里没有的配置项不会出现在面板上，需要先在 `.config.json` 中添加；
- “模型供应商”页管理 `source/Model/ModelsName.json`：添加/删除供应商、批量填写模型名称、选择 API 标准，注册表保存后立即热加载，无需重启；移除供应商在保存前可以撤销；
- 模型名类字段（默认模型、记忆提取模型、视觉端点的模型）从注册表下拉选择，不提供自由输入（画图模型独立于注册表，仍为输入框）；轻量模型不单独成卡，选择框在“对话模型”区；
- 密钥字段（`api_key` / `access_token` / `secret`）以掩码显示，浏览器永远拿不到明文；留空表示保持原值，`from_env` 引用原样保留；
- 保存经临时文件原子替换并收紧文件权限为 0600，随后自动刷新内存快照，保存结果以右下角非模态通知弹出：哪些项已生效、哪些项需重启机器人后生效，快照刷新失败也会如实告知。

首次运行没有 `.config.json` 时会自动生成包含全部配置节的骨架配置（占位值，面板中所有模块立即可见），Web 面板随之启用：绑定 `127.0.0.1`、端口 55346，访问令牌随机生成，只在生成的这一次完整打印；之后每次启动只打印面板地址，令牌到配置文件的 `webui.access_token` 里找（写成 `from_env` 的，在它指定的环境变量里）。按日志提示在面板里补全机器人 QQ、默认模型和通信配置后重启即可。

安全边界：`enabled: true` 但令牌缺失时面板自动关闭；默认只绑定回环地址，绑定非回环地址会产生安全警告。如需远程访问，请由反向代理提供 TLS 后再暴露，不要直接把端口暴露到公网。

## 模型接入

模型在 `source/Model/ModelsName.json` 中按 API 分组注册（路径固定，不可配置）。同组内所有模型共享该组的 `api_key` 与 `api_endpoint`：

```json
{
    "Models": [
        {
            "ModelName": ["gpt-4o", "gpt-4"],
            "api_key": "sk-xxx",
            "api_endpoint": "https://api.xxx.com/v1/chat/completions",
            "APIStandard": "OpenAI",
            "Capabilities": { "vision": true }
        },
        {
            "ModelName": ["deepseek-chat", "deepseek-reasoner"],
            "api_key": "sk-yyy",
            "api_endpoint": "https://api.yyy.com/v1/chat/completions",
            "APIStandard": "OpenAI"
        }
    ]
}
```

- `Capabilities.vision` 可选，默认 `false`。开启后当前消息中的图片会直接作为多模态内容发给该模型；未声明视觉能力的模型继续走独立视觉模型和 `inspect_image` 工具。若接口以明确 4xx 声明只接受文本，本次会自动降级到工具路径；超时、鉴权和服务不可用不触发降级。
- 兼容 OpenAI API 规范的本地推理服务或第三方中转网关，均可通过 `OpenAI` APIStandard 接入。
- 专用模型 `models.vision`（看图、群聊瞥视）、`models.drawing`（生图）与 `models.worker` 一样可以只填 `model`：名字在注册表里时，端点、密钥与 API 标准由注册表条目提供（注册表保存后即时生效）；显式填写 `endpoint`/`api_standard` 的完整形态仍直连。

| API 标准 | 支持 | 说明 |
| --- | :---: | --- |
| OpenAI | ✅ | 全功能：工具调用、联网、图片生成 |
| Anthropic | ✅ | 文本聊天、视觉调用与工具调用（原生 tool_use 协议）；不支持图像生成 |
| Google | ❌ | 暂不实现 |
| Azure | ❌ | 暂不实现 |

## 内置命令

所有命令以 `#` 开头。带参数的命令使用 `:` 分隔，如 `#切换模型:gpt-4o`。

### 公有命令

| 命令 | 说明 | 示例 |
| --- | --- | --- |
| `#帮助` | 向发送者介绍操作命令 | `#帮助` |
| `#重置对话` | 清空当前对话上下文、换个话题重新开始；历史记录与长期记忆保留，旧话题仍可召回 | `#重置对话` |
| `#重置上下文` | 彻底删除该用户全部对话历史、长期记忆与图片资源 | `#重置上下文` |
| `#删除上条对话` | 回退最近一轮对话（别名 `#rewind` / `#undo`） | `#删除上条对话` |
| `#设置人格` | 设置自定义人格描述，持久化到 SQLite，重启后保留 | `#设置人格:你是一个傲娇猫娘` |
| `#人格还原` | 清除自定义人格，恢复 `source/soul.md` 默认人格 | `#人格还原` |
| `#切换模型` | 切换到已注册的模型 | `#切换模型:deepseek-chat` |
| `#查询当前模型` | 查询当前使用的模型 | `#查询当前模型` |
| `#模型列表` | 列出所有已注册模型 | `#模型列表` |
| `#搜歌` | 搜索网易云音乐并返回卡片（目前仅支持网易云） | `#搜歌:rubia` |
| `#图片生成` | 按描述生成并发送图片（别名 `#生成图片`） | `#图片生成:赛博朋克城市夜景` |

其中部分公有功能也支持自然语言触发，不要求使用 `#` 命令前缀。模型会根据语义调用对应工具：

| 功能 | 自然语言示例 |
| --- | --- |
| 查询当前模型 | 「你现在使用的是什么模型？」 |
| 用语音说话（需管理员开启语音且语音服务可用；没有明确要求时她用文字回复） | 「用语音回答一下」「说句话给我听」 |
| 图片生成 | 「帮我画一张赛博朋克城市夜景」 |
| 设置、查询或取消提醒 | 「明天早上 9 点提醒我开会」「我有哪些提醒」「取消编号 1 的提醒」 |

自然语言触发由当前模型判断意图并调用工具，可能受模型能力和相关功能配置影响；`#重置对话`、`#重置上下文`、`#设置人格`、`#人格还原`、`#切换模型` 等命令仍需使用显式命令格式。

### 管理员命令

仅管理员（`bot.manager_id`）可用，普通用户发送会被忽略或提示权限不足。

| 命令 | 说明 |
| --- | --- |
| `#激活语音` / `#冻结语音` | 全局允许 / 禁止语音回复 |
| `#刷新配置文件` | 重新校验并加载配置（见[配置校验与热刷新](#配置校验与热刷新)） |
| `#获取服务器inet4` / `#获取服务器inet6` | 获取本机所有 IPv4 / IPv6 地址 |
| `#获取服务器公网IP` | 获取本机公网 IP |

### 管理员私聊：认识账本

没有命令。需要 `affect.enabled=true`；只在管理员（`bot.manager_id`）和她的私聊里有，群里、别人的私聊里都没有。你像平常一样跟她说话；她觉得你是在说她以后该怎么做的，会用自己的话在认识账本里记一句——记不记、记成什么由她判断，记了她会用自己的话回你。

| 你可以这样说 | 她用的工具 | 说明 |
| --- | --- | --- |
| 「以后别人倒苦水时少给建议」「夜深了就少说话」 | `remember_guidance` | 记一个做法，写成“当…时，我…”（至多 80 字，可以再带一句例子），对哪里都算，不分群、不分人；也能改写已有的某一条。记下的算你的教导：不随时间淡掉，她回想时改不了，只有你能让她忘掉。关于某个群、某个人的事实不记在这里，记在群卡、人物卡上 |
| 「你都记了些什么」「关于阿青你记了什么」「第 3 条是怎么变过来的」 | `review_guidance` | 按范围或编号翻看（编号、范围、原文、强度、来源、最后确认时间；至多 30 条），她转述给你 |
| 「第 3 条别记了」「关于阿青的都忘掉」 | `forget_guidance` | 按编号撤回某一条（变化记录保留）；按人、按群整个删掉（连同变化记录，不可撤销；按群删时那个群的群卡、还没学成的旧群聊也一起删，没删干净时她会说是哪一部分） |
| 「回想一下最近在群里的事」 | `reflect_now` | 让她现在就回想最近在群里的经历（平时是自动的）。在后台进行，结果之后让她翻看 |
| 「整理一下你记的东西」→「给我看看方案」→「执行吧」/「算了」 | `tidy_guidance` | 让她把自己记下的做法整理一遍：说同一件事的几条合成一条，早先写的、还挂在某个群上的改写成对哪里都算的“当…时，我…”，改写不成做法的放下。不会自动进行，而且分两步：她先在后台出一份方案（账本不动），你让她给你看时方案会原样发给你；你看过、回了话之后她才能执行，也可以让她作废。你教的，和关于某个群、某个人的条目不动 |
| 「把上次的整理撤回」 | `tidy_guidance` | 把最近一次执行的整理撤回：被并掉、放下的条目恢复原样，别的条目不受影响。只能撤最近一次 |

她自己在回想里写下的认识，会在之后的回想里被检验：当时用着的那几条这一次成立不成立，成立的更牢靠，不成立的更不牢靠；多次不成立的由她自己收窄、改写或放下。你教的不参与检验。

整理的方案只存在内存里，重启后要重新出；放了 24 小时没执行会作废。整本账的回滚不对外提供。

### 管理员私聊：模型用量

在管理员和她的私聊里直接问「今天命中率多少」「这段聊天用了多少 token」「最近 7 天群聊用了多少」，她会去查再用自己的话回答；群里和别人的私聊里问不到。她能看到的是：你和她当前这段私聊从上次重置之后的用量（逐次记录只留 14 天），以及全部私聊、全部群聊在今天、最近 7 天或最近 30 天的合计，与面板“用量”页的数一致。记忆提取、判定这类后台调用不算在内。

### 图片消息

发送图片不需要任何命令。用户消息附带图片时，若当前主模型声明了视觉能力，图片直接作为多模态内容交给模型；否则 Klein 会把图片存为用户资产，模型通过 `inspect_image` 工具查看。之后询问「这张图 / 刚才那张图」的内容、要求重新发送或重新生成，都会走对应的图片工具。

## 模型工具（Function Calling）

对话过程中模型可自主调用以下工具，无需用户指令触发。工具调用使用标准 OpenAI tools 协议；`Anthropic` APIStandard 的模型走原生 tool_use 协议，由适配器自动完成双向转换。

| 工具 | 作用 | 典型场景 |
| --- | --- | --- |
| `klein_web_search` | Tavily 联网搜索，支持 topic / time_range / days 时间参数 | 「最新的 XX」「今天的新闻」 |
| `klein_web_fetch` | 抓取指定网址并提取正文，超长内容自动按问题摘要 | 用户发出链接要求阅读 |
| `inspect_image` | 查看当前或历史图片内容 | 「这图片里是什么」 |
| `generate_image` | 生成图片并直接发送 | 「帮我画一张 XX」 |
| `send_image` | 重新发送历史图片 | 「把刚才那张图再发一次」 |
| `recall_conversation` | 检索长期记忆与原始历史 | 「我以前跟你说过什么」 |
| `update_group_card` | 改这个群的群卡（关于这个群的几项事实，同一项以新的为准）；只在群里，需要长期记忆 | 「我们群现在主要玩崩铁了」 |
| `set_reminder` | 注册定时提醒（支持每天/每周重复） | 「明天早上9点提醒我开会」 |
| `list_reminders` | 列出当前用户的待触发提醒 | 「我有哪些提醒」 |
| `cancel_reminder` | 取消指定编号的提醒 | 「把提醒取消了」 |
| `get_current_model` | 查询当前使用的模型 | 「你现在是什么模型」 |
| `send_voice` | 把这句话用语音说出来；只在对方明确要求语音时使用，合成失败改发文字原话；语音不能引用或 @ 人 | 「用语音回答一下」 |
| `admin_control` | 管理员控制（语音开关、刷新配置、服务器网络查询） | 管理员命令对应 |
| `get_time` | 获取当前时间 | 时间相关问题 |

工具循环为标准 agent loop：模型请求工具 → Klein 执行并把结果回灌 → 模型继续，直到给出文本回答或达到轮次上限（达到上限时基于已收集的证据收尾作答）。联网相关两个工具默认关闭，启用方式见[配置](#配置)。

## 长期记忆

Klein 完整保存原始对话，并在后台从多轮对话中提取用户资料、偏好、关系、事件、状态、决定、任务和技术事实，使用稳定的 `memory_key` 更新同一事实。

**召回不依赖 Embedding**：对当前问题或模型提供的检索短语做 ASCII 归一化与中文二元/三元短语扩展，同时检索长期记忆和原始历史，按文本相关性、重要程度、置信度和更新时间统一排序。长期记忆命中后不阻止原始历史参与召回，重复来源消息会被过滤。

对于用户偏好、人物资料等明确属性，提取器还会写入开放的**实体—属性—值事实层**：保留当前值与历史版本，支持 `current` / `earliest` / `previous` / `timeline` 四种时间查询；删除最近上下文时自动恢复仍有有效来源的上一版本。

主模型回答前，系统用规则识别「以前说过」「最早」「上一版」等召回和时间意图，再规划结构化查询，不额外调用一次模型。记忆提取在后台线程进行，不阻塞聊天回复；提取前会先查这个人已有的记忆，说的是同一件事就沿用原来的名字，值变了以新的为准。同一个对象的不同叫法会记成别名，用哪个叫法问都能召回（ADR-038）。提取首选 `memory.model`，它没成或超时时依次改用 `chat.default_model`、`models.worker`；回想也按这个顺序。三个都没成时，这次发给模型的内容原样存进积压（重启不丢），隔一会儿重试几次，之后等模型恢复了全部补上，存满 7 天的丢弃（ADR-037）。`#重置上下文` 会同时清除该用户的原始历史和长期记忆；`#重置对话` 只清空当前上下文窗口，历史与记忆保留、仍可召回。

## 运行时架构

- **Agent 运行时**：`ChatService` 负责一次任务的运行时编排，`ToolRegistry` 暴露可用工具，`ToolContext` 传递用户、消息和会话上下文；这一层也承担 Harness 的职责：模型负责意图判断与工具选择，应用层负责执行边界与结果整合。
- **Agent Loop**：模型请求工具 → Klein 校验权限并执行 → 工具结果与出站消息回灌 → 模型继续规划，直到返回最终回答、工具产生终止消息或达到轮次上限。
- **消息调度**：按 `user_id` 分片的 `KeyedTaskScheduler`——同一用户严格串行，不同用户并行。未配置 `chat.worker_threads` 时初始线程数为 CPU 逻辑核心数、最大 4 倍，空闲自动缩减。
- **背压**：待处理消息最多 1024 条（程序内部定值），达到上限时拒绝新消息并返回繁忙提示。
- **优雅退出**：所有线程共享运行状态，收到 `SIGINT` / `SIGTERM` 后停止重连、等待任务结束并依次回收资源；日志线程退出前排空日志队列。
- **定时提醒**：后台线程定时检查到期提醒，经模型渲染后私聊送达（模型失败时兜底直发原文），确认送到才删，协议端明确说没发成功的隔一分钟重试、一共三次；提醒持久化于 SQLite（`reminders` 表），重启后 24 小时内漏触发的补发、超窗的滚动到下一轮或丢弃。
- **图片资产**：聊天图片按用户隔离存储，上下文中以 `asset_id` 占位；`#重置上下文` 会同步清理关联图片文件。

## 运行资源目录

可执行文件工作目录下的 `source/`（目录与数据库文件由机器人按需自动创建，首次部署只需放入 `KleinBot.exe` 与 `panel.html`）：

| 目录 | 作用 |
| --- | --- |
| `Model/` | 模型注册文件 `ModelsName.json`（路径固定，见[模型接入](#模型接入)；首次运行时不存在属正常，在面板「模型供应商」页保存后自动创建并加载） |
| `soul.md` | 默认人格文本（原文直接作为 system prompt）；未用 `#设置人格` 设置自定义人格的用户都用它，文件缺失时使用内置中文兜底。可以在 Web 面板的“默认人格”页编辑，也可以直接改文件；改了下一次请求即生效，不用重启 |
| `facts.md` | 可选：关于她自己的真实情况，由你来写（比如是不是机器人、声音从哪来、哪些事没有记录）。`affect.enabled=true` 时群聊回复会带上它，连同程序算出的当前日期与时刻；文件不存在或为空就不加；改了下一次请求即生效，不用重启 |
| `image_assets/` | 聊天图片资产（按用户隔离，`#重置上下文` 时同步清理） |
| `.conversations.db` | 会话、记忆、提醒、图片资产元数据的 SQLite 数据库（点前缀隐藏，改名前请先停止机器人） |

`#帮助` 的文本硬编码于 `src/Command/HelpText.h` 并编译进可执行文件（内容定稿后不常改，调整时只改该文件）；TTS 生成的语音写入系统临时目录（Linux `/tmp/kleinbot/`、Windows `%TEMP%\kleinbot\`），发送成功后自动删除。

## 开发与测试

想参与贡献，先看 [CONTRIBUTING.md](CONTRIBUTING.md)。

```bash
# Linux Debug + 测试
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

测试基于 GoogleTest / CTest，覆盖 Action、Tool 适配器、命令映射，以及 SQLite 会话与图片资产生命周期的集成测试。自动化测试不调用真实模型 API，统一使用 Fake/Mock 适配器与临时数据库。Windows 对应 `windows-mingw-debug` 预设。

第三方依赖：[curl](https://github.com/curl/curl)、[Boost](https://github.com/boostorg/boost)（仅最小 Asio/Beast 头文件，随仓库提供）、[SQLite](https://www.sqlite.org/)、[nlohmann/json](https://github.com/nlohmann/json)（随仓库提供）、[cpp-httplib](https://github.com/yhirose/cpp-httplib)（v0.53.1 单头文件，随仓库提供，用于 Web 配置面板）、[GoogleTest](https://github.com/google/googletest)（仅测试构建）。Windows 构建会自动下载固定版本的 curl 和 SQLite 并校验哈希。

> 注意：本地 `build/.config.json`、API Key、Token、QQ ID、数据库和生成媒体不得提交到仓库。

## 使用了第三方工具

- [nlohmann/json](https://github.com/nlohmann/json)
- [cpp-httplib](https://github.com/yhirose/cpp-httplib)
- [Boost](https://github.com/boostorg/boost)
- [curl](https://curl.se/)
- [SQLite](https://www.sqlite.org/)
- [GoogleTest](https://github.com/google/googletest)

KleinBot 本身只是一个采用 MIT 许可证开源的 C++ 项目。然而，它的构建、运行、测试与文档编写等工作都使用了大量的第三方工具和服务。非常感谢！

## 开源协议

本项目以 [MIT License](LICENSE) 开源。随仓库分发的第三方依赖（nlohmann/json、Boost 头文件、cpp-httplib 等）保留其原始许可证；发布包须附带第三方许可声明，且不得包含用户数据与密钥。

---

<div align="center">

**KleinBot** · Maintained by [Aimang2002](https://github.com/Aimang2002)

</div>
