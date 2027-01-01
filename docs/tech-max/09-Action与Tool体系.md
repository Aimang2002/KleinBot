# 卷 09 · Action 与 Tool 体系：业务能力的三层复用

> 源码基准：`src/Action/`、`src/Tool/`。这是项目最重要的架构模式（ADR-014）：**业务逻辑只写一遍（Action），按入口形态挂两种适配器（Command 适配 / Tool 适配）**。

## 1. 三层关系总图

```mermaid
flowchart TB
    subgraph 入口层
        CMD[Command<br/>显式 #命令]
        LLM[模型 tool_calls<br/>自然语言]
    end
    subgraph 适配层
        C1[QueryModelCommand<br/>AdminCommand 等]
        AT[ActionTool<br/>通用适配器]
        DT[直接 Tool<br/>GetTime/图片三件套/召回]
    end
    subgraph 业务层
        A1[Action<br/>get_current_model / admin / search / fetch / 提醒×3 / 账本×3 / reflect_now / tidy_guidance / update_person_card / query_model_usage]
    end
    CMD --> C1 --> A1
    LLM --> AT --> A1
    LLM --> DT
```

- **Action**：纯业务单元。输入 JSON 参数 + ActionContext，输出 ActionResult。不知道 QQ 命令语法、不知道模型 tool_call 协议、不知道 OneBot 格式（依赖红线的原文）。
- **ActionTool**：把任何 Action 包装成模型工具——名称/描述/schema/管理员要求全部取自 `ActionDescriptor`，执行时解析参数后委托。
- **直接 Tool**：不走 Action 的小工具（时间、召回、图片三件套）——它们要么无业务状态要么直连 Dock/Store。

## 2. Action 接口（Action.h）

```cpp
struct ActionDescriptor {
    std::string name, description;      // 工具名与给模型看的说明
    nlohmann::json parameters_schema;   // OpenAI parameters 对象
    bool expose_as_tool = false;        // 元数据保留；实际注册与否由组合根决定
    bool requires_admin = false;
};
struct ActionContext { uint64_t user_id; int64_t user_message_id; std::string user_text;
                       std::string conversation_id; bool has_source_rows; int64_t borrowed_source_id;
                       std::string model_name; std::vector<uint64_t> whole_cards;
                       CardNoteReach card_notes; bool echo_whole_cards;
                       OriginNameOf reminder_place_of; };
struct ActionResult {
    std::string content;                        // 回灌模型/命令的文本
    std::vector<OutboundMessage> outbound_messages;  // 直接出站的媒体（如图片）
    std::string context_content;                // 追加进持久上下文的注记
    bool terminal = true;                       // Action 默认终态
    bool failed = false;                        // 没办成，同 ToolResult::failed
};
```

`Action` 另有虚函数 `usageGuidance(GuidanceScene, const GuidanceContext&) const`（默认空串）：暴露为工具时的使用规则，经 `ActionTool::usageGuidance` 原样转出（语义见 §3）。`guidancePlace(scene)`（默认不声明）与 `lookedUp(arguments)`（默认空串）同样由 `ActionTool` 转出。

注意 `ActionResult::terminal` 默认 true（业务动作通常一步完成），而 **ToolResult::terminal 默认 false**（工具结果一般还要回灌模型）——适配时 ActionTool 显式传递。

## 3. Tool 接口与 ToolRegistry（Tool.h / ToolRegistry.h）

```cpp
struct ToolResult {
    std::string model_content;               // 回灌模型
    std::vector<OutboundMessage> outbound_messages;   // 交给消息适配器直接发送
    std::string context_content;             // 追加到持久 assistant 上下文的注记
    bool terminal = false;                   // 终止本轮工具循环
    bool cancelled = false;                  // 进程停止，ChatService 立即放弃
    bool suppress_text_reply = false;        // 终态时不把 model_content 发给用户
    RecallTrace recalled;                    // 召回类工具报出返回了哪些条目（ADR-039）；循环合并后写进执行记录
    bool personal = true;                    // 可能带着只该给说话人自己看的；确定不带的才写假（ADR-056）
    bool failed = false;                     // 没办成；只进执行记录，不影响循环
};
inline bool terminatesToolRound(r) { return r.terminal || !r.outbound_messages.empty(); }
```

**兜底规则**：只要产生了出站消息就视为终止（`terminatesToolRound`），即使工具忘了声明 terminal——防止图片重复发送（[卷10 §4](10-ChatService与Agent循环.md#4-图片路由与降级routecurrentimageaskfirst)）。

**没办成要说一声（#5）**：执行记录要知道每次调用成没成，循环不去猜返回的文字。没办成又有话对模型说时，工具返回 `failedToolResult(说明)`，Action 返回 `failedActionResult(说明)`，或者抛 `ToolFailure`；说明照样回灌，循环照样继续。查了没查到、本来就是那样，算办成。`reflect_now` 还没有报，它没安排上时记成 `ok`。

`ToolRegistry`：`vector<unique_ptr<Tool>>`；`allSchemas()` 把每个工具拼成完整 OpenAI tool 定义 JSON 字符串（`{"type":"function","function":{name,description,parameters}}`）；`find(name)` 线性查找；`names()`。注册后不再变更（ChatService 持只读引用）。

**工具可用性（ADR-023 L2.a，2026-11-15）**：`Tool` 与 `Action` 各有虚函数 `available()`（默认真，写法同 `requiresAdmin()`；`ActionTool` 转给 Action）。`WebSearchAction`、`WebFetchAction` 读各自活值里的 `enabled`：联网两工具始终构造、始终注册，开关只决定此刻是否对模型开放。`ToolRegistry` 对外的 `names()`、`allSchemas()`、`schemaFor()` 只给当前可用的；`find()` 不看可用性，由执行端自己判断；`registeredNames()` 给全部注册名（只用于启动日志）。工具循环（`Application/ToolLoop`）对注册了但当前不可用的工具按“未开放”拒绝（回灌“错误：未知工具 X”），开放名单里有它也一样；使用规则组装（`composeToolGuidance`）跳过不可用的工具。对话路径（`ChatService`）每次把可用工具名取一次，工具表与使用规则用同一份；话题会话每轮开头再按可用性筛出本轮开放的名单（[卷23](23-观察通道与话题会话.md)）。改了 `web_search.enabled` / `web_fetch.enabled` 后，下一次对话的工具列表即随之变化。

`ToolContext{user_id, user_message_id, user_text}`：调用期数据走参数而非构造注入——工具实例是全用户共享的。

**适用场合（ADR-024，2026-11-16）**：`ToolContext.h` 定义 `enum class ToolVenue` 与 `venueOf`（`shared_scope_id` 非 0 即群聊，与 ADR-019 同一判据）；`Tool` 新增虚函数 `offeredIn(ToolVenue)`（默认真，与 `available()` 正交：`available` 看配置开关，场合看这次对话发生在哪），`ToolRegistry::namesIn(venue)` 给出当前可用且适用于该场合的名字。`ChatService::reply` 按 `venueOf(sharedScopeId, user_id, managerId)` 取工具表，`ChatService::toolNames()` 改为 `toolNamesIn(ToolVenue)`。`leave_topic` 覆写为只在群聊开放；`update_group_card`（ADR-036，§6.18）同样只在群聊开放。经历层 E2（ADR-028）起场合有三种：`ToolVenue { Private, Group, ManagerPrivate }`，群聊之外、对方是 `bot.manager_id` 时 `venueOf` 给 `ManagerPrivate`；`Action` 新增虚函数 `managerPrivateOnly()`（默认假），`ActionTool::offeredIn` 对它为真的 Action 只在 `ManagerPrivate` 开放（认识账本三工具、`reflect_now`、`tidy_guidance` 与 `query_model_usage`，§6.15、§6.16、§6.20）。

**工具自带使用规则（ADR-022，2026-10-31）**：`Tool::usageGuidance(GuidanceScene, const GuidanceContext&) const` 默认返回空串；`GuidanceScene{Conversation, GroupTurn, OutOfSight}` 与 `GuidanceContext{localDate}` 定义在 `src/Port/UsageGuidance.h`（Tool 与 Action 两层共用）。每个工具给出自己在两种场景下"何时该用我"的文本：图片三工具共用 `src/Tool/ImageToolGuidance.h` 的同一段（组装时去重）；联网两工具的文本在 `src/Action/WebToolGuidance.h`（对话场景的搜索规则带运行时本地日期锚点）；`set_reminder` 承载提醒三工具的规则；`recall_conversation`、`get_current_model`、`admin_control`、`leave_topic` 各一句（对话场景；`leave_topic` 只在群里被 @ 时开放，§6.14），`send_voice` 两个场景各一句（§6.3）；账本三工具、`reflect_now`、`tidy_guidance`、`update_person_card`、`update_group_card`、`query_model_usage` 没有使用规则，描述只讲机制；`get_time` 无规则。`src/Application/ToolGuidance` 的 `composeToolGuidance(registry, offeredNames, scene, context)` 负责拼接（只取既开放又已注册的工具；相同文本只出一次），ChatService（Conversation）与 EngagementService（GroupTurn）共用，不再按工具名 if。`OutOfSight` 是请求里没带、她可以自己去翻的：群里被 @ 接在连续上下文后面时，`Message` 经 `ChatService::toolGuidance` 取来加进 system，只有 `recall_conversation` 有一句（ADR-056），别的工具在这个场景必须返回空串。

**规则排在第几也由工具声明**：`Tool::guidancePlace(scene)` 返回 `GuidancePlace{order, group}`（定义在 `src/Port/UsageGuidance.h`），组装器按 `order` 从小到大排，里面没有任何工具名。各工具的先后集中列在 `src/Action/GuidanceOrder.h`，两种场景各一份，工具引用里面的常量；没有声明的按开放顺序接在最后（对话场景的 `leave_topic`、会话轮的 `send_voice`）。几个工具共用一个开头和结尾时指向同一个 `GuidanceGroup`，位置要挨着，现在只有会话轮里的联网两工具（`kWebToolsGroupTurn`，在 `src/Action/WebToolGuidance.h`）。对话场景另有一句不属于任何工具的固定文字，说重置与人格类命令不能当成工具调用，一个工具都不开放时也输出，所以留在组装器里，它的位置是 `kConversationFixedNoteOrder`。这些位置与工具的登记顺序无关：登记顺序决定请求里工具表的顺序。新工具只需实现 `usageGuidance`；想排在中间，再在 `GuidanceOrder.h` 加一个位置并声明。

**查到的留不留（ADR-056）**：`Tool::lookedUp(args)` 返回一句“这次查的是什么”（如“上网搜了‘X’”），默认空串 = 不留。给了的，工具循环把这句话和回灌的结果放进 `ToolLoopResult::lookups`，群聊的连续上下文打开时，话题会话轮与群里被 @ 的回复把它留到以后几轮；私聊不用。被 @ 的那一轮只要有一个结果的 `ToolResult::personal` 为真，或召回到不是群里说的话，就一样都不留。只有 `inspect_image`、`klein_web_search`、`klein_web_fetch` 给。结果里可能有别人不能知道的，就不要给。

## 4. ActionTool 适配器（ActionTool.h）

```cpp
ToolResult ActionTool::execute(args, ctx) {
    auto result = action.execute(parseToolArguments(args), {ctx.user_id, ctx.user_message_id, ctx.user_text, …});
    return {result.content, result.outbound_messages, result.context_content, result.terminal, false, false};
}
```

**工具里不接异常（#26）**：参数坏了、执行失败都让异常抛出去，由 `Application/ToolLoop` 的 `executeCall` 一处接住，把一句固定的话作为工具结果交给模型（非 terminal，循环继续）：

- `ToolFailure`（`src/Port/ToolFailure.h`）：原因是程序自己写的一句中文，原样给模型，写成“错误：<原因>。”；构造时另给的细节只进日志；
- JSON 库的“类型不符”“缺了键”：“错误：参数缺失或类型不对，工具没有完成。”；
- 其他异常：“错误：工具执行时出错。”。

异常原文只进日志，写之前经 `HealthAggregator::sanitizeDetail` 抹掉疑似密钥并截短。外面的服务报错时对人怎么说由 `Health/ServiceFailure` 的 `reasonFor(状态码)` 给，看图、生图、联网搜索共用。想告诉模型缺了哪个参数，就在工具里检查并返回说明，或抛 `ToolFailure`。`leave_topic` 自己接参数错误：参数坏了也照常离场。

## 5. ToolArgumentParser：畸形参数归一化（本卷核心算法之一）

第三方网关常把多个 JSON 对象**拼接损坏**（如 `{}{"query":"..."}` 或参数串里夹前导文本）。两层防线：

### 5.1 parseToolArguments（执行前解析）

```
空串或只有空白 → {}
先按标准 json::parse
失败 → splitConcatenatedObjects(value)：
  状态机逐字节扫：跳过空白；期待 '{'（否则抛"非对象内容"）；
  depth 计数 + inString/escaped 处理字符串内的花括号；
  每个平衡的 {...} 作为一个对象收集；depth<0 或结尾不闭合 → 抛异常
  收集 ≥2 个对象才走合并路径（<2 说明不是拼接问题，重抛原始解析异常）
  merged = {}，逐个 json::parse 后 update() 合并（后出现覆盖先出现）
任何一步失败 → 抛 ToolFailure("参数不是合法的 JSON，工具没有执行")，解析器的原话只进日志
```

### 5.2 normalizeToolArguments（回灌前归一化）

`parseToolArguments(args).dump()`；**解析失败时原样返回**——保证回灌给网关的内容"不会比收到的更差"（Anthropic 转换器对无法解析的 tool_use 参数亦有"退回空对象"的兜底，构成双重保险机制，见[卷11 §5](11-模型调用层.md#5-openaistandard-逐函数openaistandardcpp)）。

## 6. 模型工具逐个详解

### 6.1 GetTimeTool `get_time`

无参（`{"type":"object","properties":{}}`）；`strftime("%Y-%m-%d %H:%M:%S")` 本地时间，经线程安全的 `localTimeOf`（`utils/LocalDate.h`）取得。

### 6.2 GetCurrentModelAction `get_current_model`

无参；getter 是构造注入的 `function<string(uint64_t)>`（组合根绑 `USS.getModelName`，经 `resolveModelName` 给出实际会用的模型：手动选的仍在注册表就用它，否则当前默认模型；手动选的被删时回落默认，L1.a）；返回 `"当前模型：" + 名字`。

### 6.3 SendVoiceTool `send_voice`（2026-11-16 起取代 `set_voice_mode`，ADR-025）

`src/Tool/SendVoiceTool.h`（仅头文件，原生 Tool）。参数 `{text}` required——要说出口的话本身。项目规则：没有手动开关，用不用语音由她决定，对方明确要求才用语音、平时以文字为主；schema 与使用规则因此写得严格（“只在对方明确要求你用语音时调用……没有明确要求时一律用文字回复，不要调用”）。

- 开放（`available`）：管理员语音总开关 `liveSettings.globalVoice` 为真（每次列工具时取，L1.c），且组合根给的可达性 seam（`Voice::reachable`，带缓存的一次 TCP 探测，[卷11 §7](11-模型调用层.md)）为真；否则工具表与使用规则都没有它。私聊与群聊都开放。
- 执行：合成 seam（`Voice::toAudio`）成功 → 出站 `VoiceMessage{audio_path, transcript=原话}`；失败 → 出站原话 `TextMessage` 并记 WARNING。语音不能引用或 @ 人。历史与群缓冲都只存原话、不存音频：几张表都没有消息类型字段可打标签。两种都 `terminal=true`、`suppress_text_reply=true`，`model_content` 就是原话——对话路径写进历史的回复是原话。text 为空回灌错误、不终止。
- 话题会话轮：同名定案动词（[卷23](23-观察通道与话题会话.md)），由 `GroupTurn` 定案后调用这个工具的 `execute` 送达，语音入群缓冲存原话。
- 规则文本：Conversation 场景排在布局里原 `set_voice_mode` 的位置；GroupTurn 场景接在最后，带 `[系统注]` 前缀。
- 已删除：`VoiceModeAction`、`VoiceSwitchCommand`、`USS::voiceSwitch/isVoiceMode`、`Person::isOpenVoiceMode`、`Message` 的语音分支与 `textToVoice`、`Application/SpokenForm.h`（失败退回文字的规则移进本工具）。

### 6.4 AdminControlAction `admin_control`（requires_admin）

参数 `{action:enum}` required，枚举值见下表。执行内容是改语音总开关的活值或调回调：

| action | 效果 |
| --- | --- |
| refresh_config | 调 `refresh()` 回调（= `configReloader.reload()` + 日志 + `summarizeReload` 反馈，[卷04 §5](04-配置系统.md#5-配置快照规则表与重载入口configsnapshotstore--configrules--configreloader)） |
| activate/freeze_global_voice | `Live<bool>::set` 语音总开关（L1.c 起是活值；配置里 `voice.enabled` 变化时重载也会置它，后写者生效） |
| get_inet4 / get_inet6 / get_public_ip | ComputerStatus 查询（[卷18](18-支撑模块.md)） |

权限双重校验：ChatService 在调用工具前检查 `tool->requiresAdmin() && user_id != managerId`（[卷10](10-ChatService与Agent循环.md)）；CommandRegistry 同样执行校验。

### 6.5 WebSearchAction `klein_web_search`

名称前缀 `klein_` 是为了**避开部分网关抢占保留名 `web_search`** 并把结果折叠成文本。

参数校验顺序（每步失败都返回 JSON 错误文本、terminal=false）：
1. 必须对象；`query` 非空字符串（trim 后）；
2. `topic` ∈ {general,news}（默认 general）；`time_range` ∈ {day,week,month,year}；`days` ∈ [1,30] 整数；`max_results` ≥1 且被 `min(options.maxResults)` 封顶（options 是活值，每次执行开头取一份快照，L1.e）；
3. `provider.search(request)`（Tavily，[卷17](17-联网能力.md)）失败 → 抛 `ToolFailure`，由工具循环告诉模型（§4）。

成功输出 JSON：`{query, requested_at(本地ISO日期), result_count, answer?, results:[{source_id++, title, url, content(截断 max_content_chars), published_at?, score?}]}`。描述里明确要求"用户没指定年份不得自行添加年份""只引用时间上可信的结果"。

### 6.6 WebFetchAction `klein_web_fetch`

参数 `{url 必填, question 可选}`；参数不合要求返回 JSON 错误文本，抓取失败抛 `ToolFailure`（§4）。question 空时取 `context.user_text`（用户当前这句话）再兜底"这个页面的主要内容是什么"。核心流程（细节[卷17](17-联网能力.md)）：URL 公网校验（SSRF 防护）→ 缓存/下载 → HTML 提取 → 超长蒸馏（Distiller 回调，默认模型原文摘录）→ 截断兜底 → 结构化 JSON 输出 `{url,status,content_type,fetched_bytes,extracted_chars,method(direct/distilled/truncated),truncated,cached,content,title?,charset?,download_truncated?}`。

### 6.7 RecallConversationTool `recall_conversation`

参数：`queries[1..5]`（required）、`fact_queries[0..5]{subject,predicate,temporal}`、`limit[1..20]`（默认 8，最终还会被 `recallLimit` 封顶）。queries 空 → 错误文本；其余参数为 null 或类型不对当作没传（图片工具与 `admin_control` 同样处理，走各自的缺参数提示）。委托 `MemoryService.recall`（[卷14 §6](14-长期记忆系统.md#6-recall三路统一召回recallwith)），返回的事实、记忆与原始对话编号同时放进 `ToolResult::recalled`（ADR-039）。够得着哪些来源、怎么称呼它们取 `ToolContext::recall_reach`（ADR-049），由调用方给，参数里没有、模型改不了。

### 6.8 GenerateImageTool `generate_image`

`{prompt}` required。流程：prompt 空 → 错误；其余交给 `ImageGeneration::generate`（`src/Action/`，`#生成图片` 命令共用）：检查 drawing 端点是否就绪 → `dock.RequestDraw` → 已取消就停 → `code>=400` 或内容与链接都空算失败 → 入库（`shared_scope_id≠0` 存群资产库，否则个人库；只有链接时先下载）。工具只把结果说成话：没配好 → 就绪说明；失败 → "错误：图片生成失败：<固定原因>。"或"错误：图片已生成，但保存失败。"，供应商原文只进日志；cancelled 透传；成功返回：

```
ToolResult{
  model_content = "图片已生成，可以继续询问它的内容，或要求重新发送。",
  outbound = {ImageMessage{LocalPath, asset->local_path}},   // 直接发图
  context_content = "[image asset_id=… source=generated]",   // 持久化占位符
  terminal=true, cancelled=false, suppress_text_reply=true}  // 不把 model_content 发用户
```

### 6.9 InspectImageTool `inspect_image`

`{question required, asset_id?, source?}`。`resolveImageAsset`（ImageToolHelpers.h，2026-10-30 改为三级兜底）：① 有 asset_id → `find(user, id)`；② 有 source → `findLatest(user, source)`；③ `findLatest(user)` 不分来源最近一张。上一级没命中就落下一级（旧逻辑 id 没命中直接失败、无参数默认找"最近生成图"，群里常常空手而归——真机缺陷 2026-10-29）；给了 id 却兜底到别的图时 `note` 写明"指定的 asset_id 未找到，已改用最近一张（id）"，工具把它作为"注意："前缀回灌给模型。读 base64 → 空 →"图片文件不可读。"；`dock.RequestVision(vision 端点, question, base64)` → 失败"错误：看图失败：<固定原因>。"（`service_failure::reasonFor`，供应商原文只进日志）；成功 `"图片视觉分析结果：\n" + content`（非 terminal——结果回灌主模型综合）。

### 6.10 SendImageTool `send_image`

`{asset_id?, source?}`，resolve 同上；成功：`{"图片已发送。", {ImageMessage{LocalPath}}, {}, true, false, true}`——terminal + suppress，只发图不发文本，**不向用户展示内部 asset_id**。

### 6.11–6.13 提醒三 Action

**SetReminderAction `set_reminder`** 校验链（全部返回中文错误文本，terminal=false 便于模型自我纠正后重试）：
1. 参数对象；`content` 非空 trim、不超过长度上限（[卷15 §4](15-提醒系统.md#4-常量与上限)）；
2. `time` 经 `parseIsoLocal`（**往返比对**防 mktime 静默归一化 2 月 30 日，[卷15 §2](15-提醒系统.md#2-remindertimeh三个纯函数全-inline可单测)）；必须晚于当前时间；
3. `repeat` ∈ none/daily/weekly；
4. `pendingCount >= kMaxPendingPerUser` → 上限错误；
5. `reminders.add(...)` 落库+入队 → 0 → 写入失败；
6. 成功："提醒已设置：YYYY-MM-DD HH:MM[，每天/每周重复]，编号 N。请向用户复述确认这条安排。"

**ListRemindersAction `list_reminders`**：无参；空 →"当前没有待触发的提醒。"；否则逐条 `"编号 N：时间[，重复]：内容"`，多次没送到的末尾加“（没能送达，不会再自动发）”。上下文给了 `reminder_place_of` 时（会话拆分打开后的群里，ADR-052），内容前加 `[在哪设的]`。一次性提醒正在发送时不列出，也取消不了（[卷15](15-提醒系统.md)）。

**CancelReminderAction `cancel_reminder`**：`{id:int}` required；`reminders.cancel(user_id, id)` 归属校验失败 →"未找到编号 N 的提醒…"；成功 →"提醒已取消（编号 N）。"

### 6.14 LeaveTopicTool `leave_topic`（2026-11-16，ADR-024）

`src/Tool/LeaveTopicTool.h`（仅头文件，原生 Tool）。与话题会话轮的离场动词同名同义，两条群发言路径共用同一个离场动作：参数 `reason`（只进日志）、`step_back`（布尔，被请走时为 true，之后一段时间不主动接话，被 @ 仍会回答）。只在群聊开放（`offeredIn`）；组合根在 `EngagementService` 构造后 `bind` 到 `EngagementService::leaveTopic`，未接线时不可用（`available`）。非终止：结果回灌后她照常写回复（或按群聊收敛契约不回应）。私聊里被调（模型臆造）只回灌“这里是私聊……”，不动任何群。使用规则只在 Conversation 场景给出（群里被 @ 时），排在布局之外、接在最后。起因：2026-11-16 她在 @ 回复里答应“好，我退开了”，话题会话那边不知道，随后照常接话（卷23 §4.4）。

### 6.15 认识账本三工具 `remember_guidance` / `review_guidance` / `forget_guidance`（经历层 E2，ADR-028）

`src/Action/KnowledgeAction.h/.cpp`：基类 `KnowledgeAction` + 三个子类，账本见[卷13](13-持久化层.md)文末的认识账本附录。原来的五个账本命令已移除，改为这三个工具（[卷08 §2.13.1](08-命令体系.md#2131-knowledgecommand教她--查看认识--撤回认识--回滚认识--清除认识管理员经历层-e2adr-028)）。

- 开放：`managerPrivateOnly()` 为真，只在管理员私聊（`ToolVenue::ManagerPrivate`）出现；`requires_admin` 也为真，工具循环再按调用者核对一道；`affect.enabled` 当前为假时 `available()` 为假，工具表里没有它们、账本不打开。没有使用规则。
- 每次调用先打开账本（幂等）。账本没有遗忘（ADR-034），调用前不再跑任何维护。
- `remember_guidance {text, search_text?, replaces?}`：用她自己的话记一句（`origin=teaching`，经账本的代码校验）。行为模板化（ADR-035）：`text` 是一行“当<一类情况>时，我<怎么做>。”，可再接“例：<一句例子>”（长度上限见[卷13 附：认识账本](13-持久化层.md#附认识账本-affect_knowledge--affect_knowledge_history经历层-e2adr-028)），不写哪个群、哪个人，不写群号、QQ 号；新记的一律是全局的习惯（`kind=habit`，不挂群和人）；说话方式（`kind=style`，ADR-044）不由这个工具新增，但可按编号改写已有的那一种：改写按那一条自己的 kind 查，正文里仍要有用中文引号括起的词或符号，不核对群聊证据。`search_text` 是这类情况的检索词（关键词与常见说法，空格分隔），不填就用正文里“例：”之前的部分。旧的 `scope` 参数已从 schema 去掉：仍给 `global` 照常记；给了 `group:<群号>` / `user:<QQ号>`（或写不对）不记，回一句“新记的一律对哪里都算，不分群、不分人；关于某个群、某个人的事实记在群卡、人物卡上。”，不悄悄当成全局记。`replaces` 填编号即改写那一条（改写同样要写成模板，条目保留它原来的范围），同一句再记一次算再确认。记下的算教导：回想改不了、只有部署者能让她忘掉。
- `review_guidance {scope?, id?}`：不给参数列出全部范围的条目（至多 30 条，`kMaxListedEntries`），给 `scope` 只看那个范围，给 `id` 看那一条和它最近的变化（至多 10 行，`kMaxHistoryRows`）；每条有编号、范围、原文、强度、来源、最后确认时间。说话方式（`kind=style`，ADR-044）的范围一栏写“说话方式”，`scope=global` 时也列得出来。
- `forget_guidance {id | scope}`：给 `id` 撤回那一条，变化记录保留；给 `scope`（`group:<群号>` 或 `user:<QQ号>`）把那个群或那个人的全部条目连同变化记录删掉（`forgetGroup` / `forgetPerson`），不可恢复；按群删时，组合根经 `setGroupEraser` 接到 `ReflectionService::forget`：那个群的群卡连同历史（ADR-036）、等着重发的回想积压（ADR-037）也删掉，正在进行的回想作废，回复里另说“群卡 N 项也删了。”“等着重新回想的 N 份旧群聊也删了。”。没删成时不说“本来就没有”，说清没删掉的是账本里的条目、群卡还是等着重新回想的旧群聊，再说一次会接着删。两者只给一个。
- 回滚（`rollbackTo` / `rollbackBefore`）不对外。回复是给模型看的短文本（`terminal=false`），由她用自己的话说；日志里没有认识正文。

### 6.16 ReflectAction `reflect_now`（经历层 E3，ADR-030）

`src/Action/ReflectAction.h/.cpp`。参数 `{group?}`：群号；不填或 0 = 所有有待回想经历的群。开放规则与账本三工具相同（`managerPrivateOnly`、`requires_admin`、`affect.enabled` 当前为真）；另要求回想服务已由组合根 `bind`（它构造得比工具表晚），未 bind 时不可用。执行只调 `ReflectionService::requestNow` 把群排进回想队列，回想在后台线程上跑（[卷23 附：回想](23-观察通道与话题会话.md#附回想经历层-e3adr-030)），手动回想不受自动回想的间隔、批量与退避限制，但它同样记下 `last_run`，会推迟下一次自动回想；“有没有待回想的经历”与自动调度同一判据（游标同样套地板，只有更早的旧决策的群不安排）。同一个群已在队列里或正在回想时（已排队集合在 `runNow` 跑完后才清）不重复入队（还在队列里的那一次升级为手动），`requestNow` 返回的 `ReflectionRequest` 把它们分别计数，回复据此如实区分：

- 指定了群号：排上时“安排了 1 个群的回想，在后台进行。”；正在回想时“这个群正在回想，不用再安排；结果之后用 review_guidance 翻看。”；已在排队时“这个群的回想已经排上了，正在后台等着，不用再安排。”；都不是时“这个群眼下没有待回想的经历（最近 24 小时里在那的开口、沉默、离场都回想过了，或最近一次还不到 20 分钟）。”；
- 没指定：“安排了 N 个群的回想，在后台进行。”，有群已在回想或排队时接一句“另有 M 个群已经在回想或排着队，不用再安排。”（一个也没新排上时开头是“没有新安排的群。”）；什么都没有时“眼下没有待回想的经历。”；
- affect 关着、账本打不开或回想服务已停止：“回想眼下用不了，这次没安排。”。

**ConsolidateAction `tidy_guidance`（经历层 S5，ADR-041）**：`src/Action/ConsolidateAction.h/.cpp`。参数 `{step?}` ∈ propose / show / apply / discard / undo，不填 = propose；别的值回“step 只能是 propose / show / apply / discard / undo。”。开放规则、`bind` 的要求与 `reflect_now` 相同。整理没有自动调度，这个工具是唯一的入口；各步对应 `ReflectionService` 的一个方法（[卷23 附：整理](23-观察通道与话题会话.md#附整理经历层-s5adr-041)）。

- `propose`（`requestConsolidation`）：排上时“安排了一次整理，正在后台出方案，账本没有动；出来之后用 show 给部署者看。”；已经有一次在出时“已经有一次整理在出方案，不用再安排；出来之后用 show 给部署者看。”；affect 关着、账本打不开、工作线程没起或服务已停止时“整理眼下用不了，这次没安排。”。
- `show`（`showProposal(这一轮用户消息的编号)`）：有方案时把排好版的方案作为这一轮的回复**原样发出**（`terminal=true`，这是本工具唯一结束工具轮的一步），并记下是在哪一轮给部署者看的；还在出时“方案还在出，等一会儿再看。”；上一次没出成时“上一次没出成方案：<原因>。可以再出一次。”；没有时“现在没有整理方案。”。
- `apply`（`applyProposal(这一轮用户消息的编号)`）：成了回“执行了：合并或改写出 N 条，放下旧的 M 条，没收 K 处。”；没有方案、方案没给部署者看过、或就是给他看的那一轮时不执行并说明原因。
- `discard`（`discardProposal`）：“方案作废了，账本没有动。”或“现在没有整理方案。”。
- `undo`（`undoLastConsolidation`）：“上一次整理撤回了，N 条恢复成整理之前的样子。”或“没有可以撤回的整理。”。

`terminal=false`，回复由她自己说；结果之后用 `review_guidance` 翻看。没有使用规则。

### 6.17 UpdatePersonCardAction `update_person_card`（ADR-032）

`src/Action/PersonCardAction.h/.cpp`，名字常量 `KleinUpdatePersonCardToolName`。参数 `{slot, value, user?, index?}`，`slot`、`value` 必填：`slot` ∈ `wanted_name` / `my_name` / `name_for_me` / `note`；`value` 一行，留空 = 清掉；`user` 是那个人的 QQ 号，不填就是正在跟她说话的人（私聊对象 / @ 她的人；话题会话轮里没有这个人，必须填）；`index` 只对 note 有意义（1–5，不填就放进空位）。QQ 号、昵称、是不是部署者、建卡日期由程序给出，不在可写范围里——没有人能靠说一句话变成部署者。

- 开放：私聊与群聊都开放、不要求管理员（`requires_admin=false`）；组合根也把它放进话题会话轮的注册表工具名单。`available()` = `PersonCards::enabled()`（记忆库可用且 `memory.enabled` 为真）。
- 执行：`PersonCards::write` 当场写库并清掉这个人的缓存，下一次请求里的卡片就是新的；来源号：写的是说话人自己的卡时取这一轮的 `user_message_id`（删掉这一轮时一起撤回），写别人的卡时为 0（那个人删自己的对话不撤它），这一轮没有自己的会话行时取借来的 `borrowed_source_id`（ADR-050），来源会话取 `context.conversation_id`（ADR-049），见[卷14 附](14-长期记忆系统.md#附人物卡确定性加载的对方卡片adr-032)；成功回“改好了，卡片现在是——<这个人在群聊里的那一行>”（按 `context.card_notes` 摆，ADR-050；`echo_whole_cards` 为真时，`whole_cards` 里的人不受它限制、备注也全念，ADR-052），失败回“没改：<原因>。”；`terminal=false`。护栏与上限见[卷14 附](14-长期记忆系统.md#附人物卡确定性加载的对方卡片adr-032)。
- 会话拆分打开时（构造参数 `asksOthersMayKnow`，ADR-052）：多一个必填的真假参数 `others_may_know`，说这一条别人能不能知道；漏填或不是真假按“不能”存，内容照记。描述也换成符合事实的说法。关着时描述与参数逐字不变，写了这个参数也不理。
- 这一轮看不见的备注换不掉、清不掉，只回“第 N 条已经记着别的，这里看不到它，所以换不掉也清不掉”；放满时只列换得掉的几条。`whole_cards` 里的人不受限，换掉备注时返回里另起一行带上原文。称呼没有这个保护。
- 没有使用规则：记不记、怎么叫由她定，描述只讲机制。

### 6.18 UpdateGroupCardTool `update_group_card`（ADR-036）

`src/Tool/UpdateGroupCardTool.h`（仅头文件，原生 Tool），名字常量 `KleinUpdateGroupCardToolName`。参数 `{attribute, value}` 都必填：`attribute` 是哪一项（几个字，至多 12 字）；`value` 是这一项现在的情况（一行，至多 40 字），留空 = 清掉这一项。描述只讲机制：群卡是关于这个群的几项事实，她在这个群里说话时都会看到；同一项写新的值就取代旧的；说的是已有的某一项就沿用它的名字；至多 8 项；只写群里多数人都知道的事，不写群号、QQ 号，不写针对某一个人的事（那些记在人物卡上）。

工具描述里的“至多 12 字”“至多 8 项”说的是群卡的事实项。ADR-044 起代码对 `attribute` 的实际上限更宽（`GroupCardRules::kMaxAttributeCodepoints`），另有“说话形态（<场合>）”类的项，另算项数、不占事实项的名额（`src/Memory/GroupCardShape.h`，上限见[卷14 附](14-长期记忆系统.md#附群卡关于一个群的事实adr-036)）。工具描述没有跟着改：它是工具表的一部分，改了会让每一轮群聊请求都与之前不再逐字节相同；描述里的数字对事实项仍然成立，更宽的属性名上限只是给说话形态留的余量。

- 接线：工具层不认识群卡模块，组合根在 `GroupCards` 构造后调 `bind(write, enabled)`（同 `leave_topic` 的接法）：`write` 调 `GroupCards::write`，成功时把改完之后的整张卡渲染成每项一行，失败时给一句原因；`enabled` 是 `GroupCards::enabled()`。
- 开放：只在群聊开放（`offeredIn` 只认 `ToolVenue::Group`），不要求管理员；`available()` = 已 `bind` 且群卡可用（记忆库可用且 `memory.enabled` 为真），否则工具表里没有它。组合根也把它放进话题会话轮的注册表工具名单。
- 执行：写的是当前这个群——群号取 `ToolContext.shared_scope_id`，不由模型填；私聊里被调（模型臆造）回“这里是私聊，没有群卡。”。成功回“改好了，群卡现在是——<整张卡>”（清空后回“改好了，群卡现在是空的。”），失败回“没改：<原因>。”；参数解析失败回“错误：参数无效：…”。`terminal=false`：结果回灌后她照常写回复。护栏与上限见[卷14 附](14-长期记忆系统.md#附群卡关于一个群的事实adr-036)。
- 没有使用规则（`usageGuidance` 为空）：记不记由她判断。

### 6.19 ReadPersonCardTool `read_person_card`（ADR-050）

`src/Tool/ReadPersonCardTool.h`（仅头文件，原生 Tool），名字常量 `KleinReadPersonCardToolName`。看一个人卡片上她记下的称呼与备注。参数只有 `user`（那个人的号码），不填就是说话人。

- 注册：会话拆分打开时组合根才注册，关着时工具表里没有它。只在群聊开放（`offeredIn` 只认 `ToolVenue::Group`）；`available()` = `PersonCards::enabled()`。不在话题会话轮的注册表工具名单里。
- 看得到谁：只认 `ToolContext::readable_cards`，由 `Message` 填成这一轮在场的人。不在里面的、`user` 写得不像号码的，都回“看不到这个人的卡片。”；写错时不拿说话人顶替，免得把一个人的事当成另一个人的。
- 给多少（ADR-052）：在 `ToolContext::whole_cards` 里的给整张，群里是说话人；其他在场的人只给 `ToolContext::card_notes` 说能给别人看的，有没给的最后加一句事实。
- 返回：“这张卡片上你记下的：”，之后每条一行：称呼写 `[在哪记的] 对方希望你叫：…`，备注写 `第几条. [在哪记的] 备注`。第几条是它在卡上的原编号，也就是 `update_person_card` 的 `index`。什么都没有时回“这张卡片上没有你记下的内容。”。看到了就把这个人记进 `ToolResult::recalled.personCards`（ADR-039）。`terminal=false`。
- 没有使用规则：要不要看由她定。

### 6.20 ModelUsageAction `query_model_usage`（#62）

`src/Action/ModelUsageAction.h/.cpp`，名字常量 `KleinQueryModelUsageToolName`。部署者在自己的私聊里问用了多少 token、缓存命中率多少时用。参数只有可选的 `range` ∈ `today` / `last_7_days` / `last_30_days`，都含今天，不填 = `today`；别的值回“错误：range 只能是……”。

- 开放：只在管理员私聊（`managerPrivateOnly`），`requires_admin` 也为真。组合根没给统计库时 `available()` 为假；给了但库打不开时仍然开放，结果里说读不出来。没有使用规则。
- 看得到什么由代码定：当前会话取 `ActionContext::conversation_id`，参数里没有会话标识和号码，多写的不看。
- 当前这段私聊：从 `UserSessionService::contextStartTime`（[卷12 §7](12-用户会话与上下文.md#7-其余方法一览)）到现在，`range` 不影响它。起点早于明细的保留期（`ModelUsageStore::kCallKeepSeconds`）时只算保留期内的，并在结果里写明。起点不知道时说没法统计。
- 全部会话：`range` 内私聊、群聊各自的合计，由 `src/Action/ChatUsage` 的 `recentChatUsage` 算，面板的“用量”页也用它，所以两边的数一致。
- 只算 `Port/UsageLabels.h` 里对话的标签，不算后台工作，结果末尾写明这一点。
- 每部分给请求次数、输入 token、其中命中缓存的、输出 token、命中率（命中 / 输入）。没有记录写“没有记录”，没读出来写“读不出来”；有请求但没有输入量（调用失败、供应商没给用量）时命中率写“没有记录”，不写 0%。
- 用量在每次模型请求结束时才记：决定调用它的那次请求已经算在内，之后写回答的那次还没有。
- `terminal=false`，由她用自己的话转述。

## 7. 工具 Schema 汇总表（发给模型的能力清单）

| 工具名 | 参数要点 | terminal 默认 | 权限 |
| --- | --- | --- | --- |
| get_time | 无 | false | 所有人 |
| get_current_model | 无 | true(Action) | 所有人 |
| send_voice | text | true（ToolResult 显式） | 所有人；总开关开且语音服务可达时开放 |
| admin_control | action:enum | true | 仅管理员 |
| klein_web_search | query + topic/time_range/days/max_results | false | 所有人 |
| klein_web_fetch | url + question | false | 所有人 |
| recall_conversation | queries + fact_queries + limit | false | 所有人 |
| generate_image | prompt | true | 所有人 |
| inspect_image | question + asset_id/source | false | 所有人 |
| send_image | asset_id/source | true | 所有人 |
| set_reminder | content + time + repeat | false→成功文本 | 所有人 |
| list_reminders | 无 | false | 所有人 |
| cancel_reminder | id | false | 所有人 |
| leave_topic | reason + step_back:bool | false | 所有人；只在群聊开放（ADR-024） |
| remember_guidance | text + search_text + replaces | false | 仅管理员；只在管理员私聊开放、affect 开着时（ADR-028）；新记的一律全局（ADR-035） |
| review_guidance | scope / id | false | 同上 |
| forget_guidance | id / scope | false | 同上 |
| reflect_now | group | false | 同上（ADR-030）；回想服务已接线 |
| tidy_guidance | step | 只有 show 出方案时为 true | 同上（ADR-041）；回想服务已接线 |
| update_person_card | slot + value + user + index（会话拆分打开时加 others_may_know） | false | 所有人；长期记忆开着时开放，会话轮也开放（ADR-032） |
| query_model_usage | range:enum | false | 仅管理员；只在管理员私聊开放、接上统计库时（#62） |
| read_person_card | user | false | 所有人；会话拆分打开时才有、只在群聊开放、长期记忆开着时；只看得到在场的人，不是说话人的只给别人能知道的（ADR-050、ADR-052） |
| update_group_card | attribute + value | false | 所有人；只在群聊开放、长期记忆开着时，会话轮也开放（ADR-036） |

## 附：ToolContext.shared_scope_id（ADR-019，2026-10-28）

`ToolContext` 新增 `uint64_t shared_scope_id`（群聊=群号，私聊/无=0），由 `ChatService::reply` 从 `ConversationScope::sharedScopeId` 原样放入，`ChatService` 不解释其含义（仍不碰群/私聊概念）。图片三工具据此选择资产库（卷16 附）；其他工具忽略。

`ToolContext::conversation_id`（ADR-047）是这次对话的会话标识，不透明文字，由调用工具循环的一方填；工具自己调模型时原样带给用量统计；`update_person_card` 用它记下卡片是在哪个会话里写的（ADR-049）。`ActionTool` 把它转进 `ActionContext::conversation_id`。

`ToolContext::has_source_rows` 与 `borrowed_source_id`（ADR-050）：写进长期记忆时怎么记来源。为真时 `user_message_id` 就是说话人自己的行；为假时用借来的行号，它只排先后，不能拿去取原文或关联图片。`ActionTool` 一起转进 `ActionContext`。

另有两个（ADR-050）：`model_name` 是这次回复实际用的模型，`get_current_model` 报它，命令里没有“这次回复”时报发令人选的；`user_images_by_id_only` 为真时图片工具只按编号去 `user_id` 的个人库里找。

人物卡用的四个（ADR-050、ADR-052）：`readable_cards` 是看得到谁的卡片，空 = 谁的都看不到；`whole_cards` 是谁的可以整张看，空 = 都不行；`card_notes`（`src/Port/CardNoteReach.h`）是哪些给别人看、来源怎么称呼。`echo_whole_cards` 是改完卡片念回来时，`whole_cards` 里的人要不要整张念。`ActionTool` 把后三个转进 `ActionContext`，另有 `reminder_place_of`：列提醒时每条在哪设的怎么说，不给 = 不说。都只由调用方给，工具参数里没有。

## 8. 本章文件清单

| 文件 | 内容 |
| --- | --- |
| `src/Action/Action.h` | 三结构接口 |
| `src/Action/GetCurrentModelAction.h` / `AdminControlAction.h` | 两个简单 Action（头文件内联实现） |
| `src/Tool/SendVoiceTool.h` | `send_voice`：用语音说一句话（ADR-025） |
| `src/Action/WebSearchAction.h/.cpp` | 搜索参数校验与结果组装 |
| `src/Action/WebFetchAction.h/.cpp` | 抓取全流程（[卷17](17-联网能力.md) 展开） |
| `src/Action/SetReminderAction.*` / `ListRemindersAction.*` / `CancelReminderAction.*` | 提醒三件套 |
| `src/Tool/Tool.h` / `ToolRegistry.h` / `ToolContext.h` | 工具接口（含 usageGuidance、`offeredIn`）与注册表（含 `namesIn`）；`ToolVenue` |
| `src/Tool/LeaveTopicTool.h` | `leave_topic`：@ 回复路径的离场（只在群聊开放，ADR-024） |
| `src/Action/KnowledgeAction.h/.cpp` | 认识账本三工具（ADR-028） |
| `src/Action/ReflectAction.h/.cpp` | `reflect_now`：手动回想（ADR-030） |
| `src/Action/ConsolidateAction.h/.cpp` | `tidy_guidance`：手动整理（ADR-041） |
| `src/Action/PersonCardAction.h/.cpp` | `update_person_card`：写人物卡（ADR-032） |
| `src/Action/ModelUsageAction.h/.cpp` | `query_model_usage`：在管理员私聊里查模型用量（#62） |
| `src/Action/ChatUsage.h/.cpp` | 最近几天私聊、群聊每天的用量，工具与面板共用 |
| `src/Tool/ReadPersonCardTool.h` | `read_person_card`：看一个人的卡片，不是说话人的只给别人能知道的（ADR-050、ADR-052） |
| `src/Tool/UpdateGroupCardTool.h` | `update_group_card`：写群卡（只在群聊开放，ADR-036） |
| `src/Port/UsageGuidance.h` | GuidanceScene / GuidanceContext / GuidancePlace / GuidanceGroup |
| `src/Action/GuidanceOrder.h` | 各工具使用规则的先后，两种场景各一份 |
| `src/Tool/ImageToolGuidance.h` / `src/Action/WebToolGuidance.h` | 图片三工具、联网两工具的规则文本与位置；联网那组的开头和结尾 |
| `src/Application/ToolGuidance.h/.cpp` | composeToolGuidance（按工具声明的位置组装） |
| `src/Application/InboundCoalescer.h/.cpp` | 私聊入站连发合并 + `burstFollowUpNote`（非工具；编排小件，见[卷07 §4](07-消息调度与路由.md#4-与主循环的配合回顾卷03-8)） |
| `src/Application/ContextDigest.h/.cpp` | mergeDigest 滚动摘要合并（非工具；Application 层与 ToolLoop 同属编排小件，见[卷12 §4](12-用户会话与上下文.md#4-buildchatrequesttoken-水位裁切与滚动摘要)） |
| `src/Tool/ActionTool.h` | Action→Tool 通用适配 |
| `src/Tool/ToolArgumentParser.h/.cpp` | 拼接对象解析 + 归一化 |
| `src/Port/ToolFailure.h` | 工具没办成时抛的异常：一句给模型的原因 + 只进日志的细节 |
| `src/Health/ServiceFailure.h/.cpp` | 外面的服务报错时对人怎么说（`reasonFor`）、日志里怎么记（`forLog`） |
| `src/Action/ImageGeneration.h/.cpp` | 生成一张图并入库，命令与工具共用 |
| `src/Tool/GetTimeTool.h` / `RecallConversationTool.h` | 两个直接工具 |
| `src/Tool/GenerateImageTool.h` / `InspectImageTool.h` / `SendImageTool.h` + `ImageToolHelpers.h` | 图片三件套 |
