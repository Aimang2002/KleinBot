# Repository Guidelines

## Design Philosophy & Review Standard

Read [`docs/design-philosophy.md`](docs/design-philosophy.md) before designing or reviewing any change. In one line: features live at the edge, the core only grows mechanisms, and the closer code is to the core, the more abstract and reusable it must be. It is also the review standard: decide whether a change belongs, and where it belongs, by that document first; only then look at the implementation. When the rules below conflict or do not cover a case, that document decides.

## 工作流程与角色

一次改动从开工到收尾怎么走、每一步在哪里登记，只写在这一节。`CONTRIBUTING.md`、PR 模板和维护者的本地笔记都指向这里，不各写一套。

### 三个角色

规则按角色写，不按人写。现在三个角色由同一个人担任；以后人多了，换的是谁担任，这一节不用改。

| 角色 | 是谁 | 能做什么 |
| --- | --- | --- |
| 贡献者 | 任何拿到仓库的人 | 提 Issue、提 PR |
| 维护者 | 能往版本分支合入的人 | 评审与合入、写 ADR、维护本地笔记 |
| 部署者 | 运行线上实例的人 | 换版本、看回归、对她的行为与线上的事做裁决 |

AI 代理没有自己的角色：它替哪个人干活，就按那个人的角色行事，不替人升级权限。提交、推送、以某个人的账号建或改 Issue、碰线上，都要先得到那个人的明确同意；一次同意只管那一次。

### 每样东西只有一个去处

| 内容 | 去处 | 谁能看到 |
| --- | --- | --- |
| 待办、缺陷、没排期的想法 | GitHub Issues | 公开 |
| 动手之前的设计 | 贡献者写在 Issue 里；维护者也可以写成本地的设计笔记 | Issue 公开，笔记不公开 |
| 已经定下的架构决策 | `docs/adr/` | 公开 |
| 系统现在是什么样：整体、边界、为什么 | `docs/technical-design.md` | 公开 |
| 系统现在是什么样：流程、表、字段、常量 | `docs/tech-max/` 对应的卷 | 公开 |
| 对使用者可见的变化 | `CHANGELOG.md` | 公开 |
| 已知限制（当前事实，不一定打算改） | `docs/technical-design.md` §23 | 公开 |
| 当前进度、部署记录、迭代日志、设计笔记 | 维护者的本地笔记，入口是仓库根的 `CLAUDE.md` §12 | 不公开，克隆仓库拿不到 |

本地笔记不入库，是因为里面有线上的情况。贡献者完成一次改动不需要它们：公开的这几样已经够用。`CLAUDE.md` 这个文件名是历史原因，用任何工具的维护者都从它进入。

### 六步

| 步 | 做什么 | 谁 |
| --- | --- | --- |
| 1. 开工 | 读[设计哲学](docs/design-philosophy.md)。看有没有对应的 Issue；要先写设计的改动、或不打算马上做的事，先建一条。维护者另从本地笔记确认当前在做哪一片。 | 所有人 |
| 2. 判断要不要先写设计 | 按下面的判据。要写的，写清楚并得到维护者同意后再动手。 | 所有人 |
| 3. 改动 | 代码、测试、描述现状的文档在同一次改动里改完（见“Documentation and Milestone Sync”与“关联点必须一次改全”）。做了架构层面的决定就加一条 ADR；使用者看得见的变化记进 `CHANGELOG.md`。 | 所有人 |
| 4. 提交与合入 | 提交信息或 PR 里写 `Fixes #N`，合入后 Issue 自动关闭。CI 通过，维护者按设计哲学评审。 | 贡献者提，维护者合 |
| 5. 部署 | 换版本后在部署记录最上面加一行；回归看过之后补上结果。 | 部署者 |
| 6. 收尾 | 把“当前进度”改写成下一步；设计笔记的状态变了就改那一行；当天的裁决与回归结果写进当天的迭代日志；过程中新发现的问题建成 Issue。 | 维护者 |

第 5、6 步发生在代码合入之后，没有测试替它们把关，最容易漏。收工前照这两行过一遍。

### 什么改动要先写设计

默认不写。改错了难撤回、或者波及面大的才写，具体是下面任何一种：

- 新增或改动 SQLite 表、线程、配置键、对外契约；
- 跨模块，或要动核心（`Message`、`ChatService`、`Application/ToolLoop`、`UserSessionService`、`Port/`）；
- 改她的行为机制（判定、学习、取用、入场与出场）；
- 一次做不完、要拆成几片先后上线的工作。

其余的改动不用先写设计：原因、取舍和验证写在提交信息与 PR 里。

要写的话，至少写这四样：

- **起因**：现在是什么状况，给具体的现象或数字；
- **最小的一片**：第一步只做哪一条能跑通的路径；
- **不做**：有意不做的事，以及为什么；
- **怎么算做完**：可以检查的条件。

设计是动手之前的推演，做完就成了历史，不用回头维护。它得出的、之后还要用来解释结构的结论，写成 ADR。

## Project Structure & Module Organization

KleinBot is a C++17 QQ bot built with CMake. Core source lives in `src/`, grouped by responsibility: `Action/` for reusable business actions, `Command/` for explicit command adapters and dispatch, `Tool/` for model-callable tools, `ChatService/` for chat/tool orchestration, `Asset/` for image resources, `Persistence/` and `Memory/` for SQLite-backed state, `Network/` for WebSocket clients, and `ModelApiCaller/` for model/image/voice adapters. Runtime resources and secrets live under `build/` and must not be committed.

`Library/` contains deliberately vendored dependencies only. `nlohmann/json.hpp` is included directly. `Library/boost/` contains the pinned minimal Boost.Asio/Beast header archive and license; do not replace it with a full Boost source tree.

## Build, Test, and Development Commands

Prefer committed CMake Presets rather than developer-specific paths. The Linux presets build with 4 parallel jobs. If `ccache` is installed, configure uses it automatically; pass `-DKLEINBOT_USE_CCACHE=OFF` to disable it.

Linux Debug and tests:

```bash
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
```

Linux Release:

```bash
cmake --preset linux-release
cmake --build --preset linux-release
```

Sanitizers (ASan + UBSan with GCC; TSan needs Clang, GCC 11 reports false positives on timed condition-variable waits):

```bash
cmake --preset linux-asan && cmake --build --preset linux-asan && ctest --preset linux-asan
cmake --preset linux-tsan && cmake --build --preset linux-tsan && setarch x86_64 -R ctest --preset linux-tsan
```

CI runs both on every push, so running them locally is optional.

Our own targets build with `-Wall -Wextra` and must stay warning-free: CI turns on `KLEINBOT_WARNINGS_AS_ERRORS` for `linux-debug` and `linux-release`. New targets must call `kleinbot_enable_warnings` (`cmake/CompileWarnings.cmake`).

Without a preset, configure defaults to Release; pass `-DCMAKE_BUILD_TYPE=Debug` for a debug build. Do not use the retired `DEBUG` option.

Windows MinGW Release:

```bash
cmake --preset windows-mingw-release
cmake --build --preset windows-mingw-release
```

Windows requires MinGW-w64 with POSIX thread support. The Windows build defaults to bundled dependencies: pinned Boost headers from `Library/boost/`, downloaded SQLite amalgamation, and statically built curl using Schannel. The MinGW runtime is statically linked by default. Linux defaults to system Boost, curl, and SQLite through `find_package()`.

`CMakeUserPresets.json` is optional local configuration and must not be committed or required for a normal build. Never add developer-machine absolute dependency paths to `CMakeLists.txt`.

Sources use `GLOB_RECURSE CONFIGURE_DEPENDS`; CMake checks for added or removed `.cpp` files during builds.

## Coding Style & Naming Conventions

Follow the existing C++ style: 4-space indentation in newer files, braces on their own line for functions/classes, PascalCase class names, and local naming consistent with nearby code. Keep headers paired with `.cpp` files inside the same module directory. Prefer `nlohmann::json` objects over manual JSON strings. New reusable operations should be implemented as Actions, then exposed through Command and/or Tool adapters only when required.

## Testing Guidelines

GoogleTest and CTest are available under `tests/`. Unit tests cover Actions, Tool adapters, and Command mappings; integration tests cover SQLite conversation and image-asset lifecycles. Add focused tests for behavior changes when a public seam already exists. Only adjust production dependencies when testing difficulty reveals a real coupling problem, such as an internally constructed network client or mandatory global singleton.

Run the narrowest relevant tests first, then `ctest --preset linux-debug`. Do not call real model APIs in automated tests; use Fake/Mock adapters and temporary databases/directories. Real QQ/model verification remains a manual smoke test.

## Dependency and Build Rules

- Keep Windows and Linux dependency strategies behind CMake targets; production code must not know where libraries came from.
- Pin automatically downloaded dependency versions and verify archive hashes.
- Keep bundled dependencies minimal; do not vendor full Boost, OpenSSL, or platform-specific prebuilt library trees without an explicit design decision.
- MinGW and MSVC binaries are ABI/toolchain-specific and must not share compiled third-party artifacts.
- Update `README.md`, `CMakePresets.json`, and `docs/tech-max/02-构建体系与依赖.md` whenever supported build commands, dependency versions, runtime DLL requirements, or packaging behavior changes; update `docs/technical-design.md` as well when the build or packaging approach itself changes.

## Documentation and Milestone Sync

Write each fact in one place and link to it from everywhere else. When documents disagree with each other or with the code, the code wins; fix the document.

| Document | What belongs there |
| --- | --- |
| `docs/technical-design.md` | The whole picture: module boundaries, data flow, invariants, why it is designed this way, known limitations. No function-level steps and no constant values; link to the volume instead. |
| `docs/tech-max/` volumes | The details: flows, tables, fields, constants. Each constant's value appears once, in the volume that owns it, next to its name in the code. Everywhere else, including the same volume, use the name or a description. |
| `README.md` | What users need: setup, commands, and the numbers they have to know. No development details. |
| `docs/adr/`, released sections of `CHANGELOG.md` | History. Do not rewrite them when the current state changes. |

Do not write counts that change as the project grows (how many tables, tests, commands, config keys, threads). Name the things or link to the list.

At the end of a meaningful development phase—or whenever the user asks for a阶段性总结—review `docs/technical-design.md` and update it before final handoff.

Documentation rules:

- Record implemented behavior as current fact.
- Mark planned, partial, experimental, and unsupported behavior explicitly.
- Update build chain, dependency acquisition, release packaging, resource lifecycle, context persistence, permissions, and test coverage when those areas change.
- Remove or rewrite statements made obsolete by the implementation; do not only append new notes.
- For every change visible to users or deployers (features, behavior changes, config keys or commands added or removed, fixes), add a line to the “未发布” section of `CHANGELOG.md` in the same change, written for users rather than developers. Internal refactors do not need one. At release time that section is renamed to the version and date, and its text becomes the GitHub release notes.
- When a change touches behavior described in a tech-max volume, update that volume in the same change, including enum lists, cross-volume references, and end-to-end walkthrough examples. Touch `docs/technical-design.md` only when the whole picture changes.
- `AGENTS.md`, `docs/design-philosophy.md`, `docs/technical-design.md`, `docs/adr/` and `docs/tech-max/` are tracked and public (since 2026-11-24). Everything else under `docs/` and `CLAUDE.md` are local working notes and stay Git-ignored; do not force-add them. Before committing anything under `docs/`, check it for secrets, real QQ/group IDs, chat excerpts and machine-specific paths.

### 关联点必须一次改全（2026-09-15 项目规则，起因：perception 节漏进配置骨架/示例致面板分区不渲染）

改动不能只改"手头这一处"。任何被多个文件描述的事实（配置键、消息字段、表、线程、枚举、模块清单）都有若干**关联点**，必须同一次改动内全部更新，否则就会出现"代码能用但面板看不见/用户照抄示例收到未知字段警告/文档与代码不符"的半成品状态。

做法：动工前先 grep 该标识符在全仓的出现，列出关联点清单再逐项改完；提交前复查清单。

已知的高频关联点（详见 `docs/tech-max/20-扩展开发指南.md` §6 与 §9）：

- **加/改配置键**：`SchemaConfig.h`、`ConfigLoader.cpp`（两级 unknownFields 白名单 + 校验）、**`ConfigTemplate.cpp`（首跑骨架）**、**`config.example.json`**、`RuntimeSettings` 映射、规则表 `Bootstrap/ConfigRules.cpp` 加一行并回答是否实时生效（`applies(应用函数)` 或 `restart()`，2026-11-15 起取代改 `ConfigDiff.cpp`）、模块 Options + 组合根装配、`panel.html`（专用交互则接 `collectConfig`）、测试（含 `ConfigRulesTests` 的键数断言）、卷04 + README。
- **加/改入站字段**：`Port/InboundMessage.h`、`OneBotEventDecoder`、卷05 字段提取表、卷06 字段表、消费方所在卷。
- **加 SQLite 表或列**：在那个模块的升级步骤末尾接一步（不改已有的步骤，见卷20 §7）、卷13 表汇总与生命周期总表、`SchemaUpgradeTests`。
- **加线程/调度点**：`main.cpp` 生命周期、卷22 线程表、退出链；线程的种类变了再改 technical-design §4.2。
- **加模块/源文件**：卷01 目录地图与体量参考、`architecture_dependency_test.py` 依赖约束、测试文件清单（卷21）。
- **枚举变化**：全仓 grep 该枚举名。
- **改常量的值**：改拥有它的那一卷；使用者要知道的再改 README。顺手 grep 旧值，发现别处又写了一遍就换成常量名。

自检命令：`cp config.example.json /tmp/check.json && ./build/KleinBot_debug --config /tmp/check.json --check-config`（未知字段告警须为 0）。

### 窄腰模型与接口生命周期（2026-10-05 项目规则）

对外接口与模块边界遵循沙漏/窄腰（narrow waist）模型：腰（契约）越窄越稳定，腰两侧（上层用法、下层实现与插件）越多样。后续插件化方向（MCP 门、外部脚本）一律以此裁决冲突。三条纪律：

1. **稳定压倒聪明**：已定稿的契约默认不动；扩展必须版本化（新增类型/端点，旧路径保留一个版本周期），并同步 `supported` 类能力声明，绝不静默变更语义。
2. **拒绝与接受同等重要**：接口的非目标（外部不主动、消息流/内部状态不出进程、只发消息不改行为）是承重墙；放宽任何一条视为架构变更，必须新增 ADR（`docs/adr/`，一条一个文件，写法见该目录的 README）并同步 technical-design。
3. **语法与语义分离**：契约只定义「怎么说」（Target + 类型化 ContentBlocks + 边界规则），不得编码「说什么/为什么说」——具体功能语义住在消费者/插件侧。禁止为单一用途在通用契约中增加专用字段。

接口生命周期与兼容承诺：

- **草案**：新契约默认为草案，可自由修改乃至推倒；但每次推倒必须产出 ADR（记录旧方案为何失效、新方案假设什么）与防回归测试，否则同类推翻会循环发生。
- **转正**：至少存在 2 个真实独立消费者，且经历过一次未破坏契约的扩展，契约才算标准。
- **冻结**：只有存在外部用户/部署者真实依赖时才承诺向下兼容；无消费者期间不预先承诺兼容——兼容是给消费者的礼物，不是给自己的束缚。

规则落地优先级：能机检的不停留在文档（测试/编译期 static_assert/`architecture_dependency_test.py` 同款）；能挂外部标准的不自造（OneBot/MCP/HTTP，继承其稳定性）；必须自造的把表面积压到最小——接口表面积与 churn 概率成正比。

## Commit & Pull Request Guidelines

Use conventional prefixes such as `feat:`, `fix:`, `refactor:`, `test:`, `docs:`, and `chore:` followed by a short Chinese description. Before committing, run relevant builds/tests and `git diff --check`. **Do not commit automatically after a change; wait for explicit user confirmation before running `git commit`.**

迭代工作流（项目规则，2026-09-05；2026-10-25 修订）：功能开发在特性分支上进行；每个工作项完成后准备独立提交作为登记，但**每次修改完成后不要自动提交到本地，必须等待用户明确确认后再执行 commit**；每次提交前必须完成相关测试与构建验证。**推送到任何远程（origin/cnb）必须先取得用户明确批准，未经批准绝不 push**；推送时同步所有相关分支。

## Security & Configuration Tips

Do not commit API keys, QQ IDs, certificates, generated media, SQLite databases, local `build/config.json`, `CMakeUserPresets.json`, or runtime logs. Release packages must include third-party license notices and must not include user data or secrets.
