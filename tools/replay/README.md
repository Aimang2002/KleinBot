# 离线回放

线上流量小，做不了线上对比。这里的办法是：**同一段群聊，两个版本各接一句，部署者盲评哪一句更像会有人接。**

它是手动的评测工具，不随发布包，只在开着测试的构建（`linux-debug`）里编。

## 评测工具

| 东西 | 在哪 | 做什么 |
| --- | --- | --- |
| `kleinbot_replay_dump` | 本目录，C++ | 给一个场景，导出“本来要发给主模型的那一份请求” |
| `kleinbot_replay_dump --reflection` | 本目录，C++ | 给一个回想场景，导出真实的回想提示请求 |
| `kleinbot_replay_dump --at-reply` | 本目录，C++ | 给一个“群里被 @”的场景，导出这次回复本来要发给主模型的请求 |
| `kleinbot_replay_dump --private` | 本目录，C++ | 给一道私聊题，导出这次回复本来要发给主模型的请求，可以选不带认识 |
| `kleinbot_replay_dump --self-material` / `--self-request` / `--self-check` | 本目录，C++ | 离线试写“我自己的样子”：取材料、出请求、查回答 |
| 试写材料 | `self-scenes/`，3 份 | 虚构的材料，另有一份编的回答 |
| `kleinbot_replay_dump --continuous` | 本目录，C++ | 给一个多轮场景，导出连续几轮的请求 |
| 多轮场景 | `continuous-scenes/`，2 个 | 虚构的连续几轮，看后一轮是不是以前一轮开头 |
| `kleinbot_replay_dump --at-reply --split --continuous` | 本目录，C++ | 给一个多轮场景，导出被 @ 与主动接话交替的连续几轮 |
| 交替场景 | `at-continuous-scenes/`，2 个 | 虚构的几轮，看各自是不是接着自己上一次、尾巴有没有留下 |
| 固定题库 | `scenes/`，30 个 | 虚构的群聊现场，开口与沉默各 15 个 |
| 回想题库 | `reflection-scenes/`，8 个 | 虚构的回想现场，括号、口头禅、接话、对照各 2 个 |
| 被 @ 场景 | `at-scenes/`，14 个 | 虚构的被 @ 现场，只用来对照改代码前后的请求，不评好坏 |
| 私聊题 | `private-scenes/`，6 道 | 虚构的私聊，比较带不带她学到的做法 |
| `replay.py` / `judge.py` | `scripts/affect_eval/` | 生成两个版本的候选、盲评、出结果 |
| `probe.py` | `scripts/affect_eval/` | 同一场景多次采样，只统计第一步动作，不执行工具 |
| `reflect_probe.py` | `scripts/affect_eval/` | 同一回想场景多次采样，按配置记录原文、`changes`、群卡与标记统计，不执行回想落账 |

## 导出为什么可信

`kleinbot_replay_dump` 不自己拼提示词。它把场景喂给真实的 `EngagementService::runTurn`（材料、认识、人物卡、群卡、事实卡），再经真实的 `ChatService::requestInCharacter` 接上人格与服务契约，最后落到一个只记录、不发出的模型出口上。`tests/ReplayDumpTests.cpp` 另起一套最小装配直接跑会话轮，断言两边逐字相同。

与线上的已知差别，读结果时要记得：

- 默认只带会话轮自己的动词（`group_say`、`leave_topic`、`recall_context`，召回以本轮预算为准）。加 `--web-tools` 时，注册表里只接真实的 `WebSearchAction` 与 `WebFetchAction`，同时导出 `klein_web_search`、`klein_web_fetch` 的定义与线上群会话轮的使用说明；搜索提供方与抓取 HTTP 回调都是离线假件，不会真的执行。看图、写卡等其余注册表工具没有接。
- 判定器没有接。线上是影子期，判定器的计划本来就不生效。
- 采样参数是代码默认值，线上的以配置为准，跑的时候用 `--temperature` 对齐。
- 时钟、群号、QQ 号是固定的虚构值。
- 主回放的触发方式支持 `lull`（会话已在跟、话头停下来）、`mention`（没有会话、有人提到她的名字）、`address`（会话已在跟、有人叫她）。冷启动（`cold_start`）还没有支持。

单独导出带联网工具的请求（开关可放在任意位置；不带开关时导出内容保持原样）：

```bash
build/linux-debug/tools/replay/kleinbot_replay_dump --web-tools <场景.json> <输出.json>
```

## 场景

`scenes/scene-NNN.json` 由 `make_scenes.py` 生成，改题库就改那个脚本再重跑，不要手改 JSON。全部是编的：昵称、内容、编号都不对应任何真实的群和人，编号只用短数字。

```json
{
  "id": "scene-001",
  "expect": "speak | silent",
  "trigger": "lull | mention | address",
  "bot": { "name": "…", "aliases": "…" },
  "soul": "人格原文",
  "facts": "关于她的事实，可空",
  "group_card": [ { "attribute": "…", "value": "…" } ],
  "people": [ { "user": 1001, "nickname": "甲", "notes": ["…"] } ],
  "knowledge": [ { "text": "当…时，我…", "teaching": false, "strength": 0.8 } ],
  "lines": [ { "user": 1001, "nickname": "甲", "text": "…", "ts": 0 }, { "self": true, "text": "…", "ts": 30 } ]
}
```

`ts` 是相对现场起点的秒数，从小到大。`self` 为真的是她自己早先说过的话。`mention` 与 `address` 的最后一行要提到她的名字。

`knowledge` 每项还可以带 `kind`（默认 `habit`；`style` 是 ADR-044 的说话方式，只能是全局的，种法与 habit 相同）与 `here` / `user`（旧认识的挂载范围）。说话方式能不能带，由场景里的群聊决定：这一轮材料窗口里群友（不含她自己）的话有多少条用了它的标记（中文引号括起的词或符号），没人用或用得已经很密（≥ 15%）时一定不带，偶尔用时按密度成比例带（`selectStyle`）。偶尔用时具体带不带，是用这一轮的键“群号|这一轮的时刻”（固定时钟加场景最后一行的 `ts`）做的确定性判定：同一场景每次导出结果相同，把最后一行的时刻挪一挪，结果可能不同。场景里没有说话方式时，请求与以前逐字相同。

题库里的人格、认识都是为了出题编的，不是线上的。要问“线上现在这些认识有没有用”，用下面的滚动题。

## 连续几轮

`--continuous` 按连续上下文打开后的样子（ADR-056，线上开关 `kContinuousContextEnabled` 默认关）导出一个场景的连续几轮，用来看后一轮的请求是不是以前一轮开头。可以和 `--web-tools` 一起用。

```bash
build/linux-debug/tools/replay/kleinbot_replay_dump --continuous \
    tools/replay/continuous-scenes/continuous-01-keeps-appending.json /tmp/continuous-01.json
```

场景格式同上，另加 `later_turns`：第一轮之后的各轮，每一轮写 `trigger`（`lull` 或 `address`）、`lines`（`ts` 接着往后数），可选 `people`（这一轮之前她给谁多记了一条）。她说过的话写成 `"self": true` 的行。

导出是 `scene_id`、`turns`、`notes`。`turns` 的每一项是那一轮的 `trigger`、`system`、`messages`、`tools`、`sampling`，以及 `continues_previous`：system 与工具表一字不差、消息以上一轮的全部消息开头时为真。重新开头的那一轮为假，第一轮总是假。导出不调模型，所以场景长到要收摘要时按“摘要没做成”处理。

| 场景 | 看什么 |
| --- | --- |
| `continuous-01-keeps-appending` | 四轮都接着上一轮；中间一口气来了 40 条，一条都不漏 |
| `continuous-02-reopens` | 第三轮之前某人的卡片多了一条、第四轮隔了 40 分钟，这两轮重新开头 |

## 滚动题：真实现场

`scripts/affect_eval/export_today.py` 把生产库里还留着的真实群聊导成同样格式的场景：她每一次真的轮到要不要开口的时刻（`engagement_turn` 的决定）出一题，带上那一刻之前的群聊原文、线上的人格与事实、当前生效的认识、这个群的群卡、在场的人的人物卡。

```bash
python3 scripts/affect_eval/export_today.py --db <生产库> --config <运行配置> \
    --soul <人格文件> --facts <事实文件> --out-dir ~/klein-eval/real-scenes
```

规矩：

- 要部署者同意才跑。场景含聊天原文，只能写到仓库外（`--out-dir` 在仓库里会被拒绝），评完把整个目录删掉，只留分数。群聊原料线上只留 24 小时，这里不替它多留。
- 群号、QQ 号不进场景：群固定成虚构群，人按出场顺序换成 1001、1002…，正文里出现的号一并替换。昵称与原话保留。
- `expect` 记的是线上当时她开没开口，不是标准答案。
- 冷启动的时刻不出题（导出器还不支持）；同一个现场只出一题。
- 一天的量很少（原料只留 24 小时）。要攒到能下结论，每天跑一次：`--since <上次跑的时刻>` 只出新时刻，`--prefix real-<日期>` 免得撞号；已评过的场景文件随手删。

真实场景比固定题库多用三个可选字段：`end_clock`（最后一行落在当天第几秒，保住“几点钟说的”；日期仍是固定的那一天）、`knowledge[].kind / here / user`（线上还留着挂在群上、人上的旧认识；`kind=style` 也可以写）、`people[].slots`（整张人物卡按库里的样子放进去）。

## 怎么跑

```bash
# 1. 先不联网，看看请求长什么样
python3 scripts/affect_eval/replay.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/scenes --variant-b no_knowledge --model <模型名> --dry-run

# 2. 发真实请求（要部署者同意；地址与密钥只放环境变量，不写进文件）
export KLEIN_REPLAY_BASE_URL=...   KLEIN_REPLAY_API_KEY=...
python3 scripts/affect_eval/replay.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/scenes --variant-b no_knowledge --model <模型名> --out ~/klein-eval/replay.sqlite

# 3. 每天评 5 对
python3 scripts/affect_eval/judge.py --out ~/klein-eval/replay.sqlite --scenes tools/replay/scenes

# 4. 看结果
python3 scripts/affect_eval/judge.py --out ~/klein-eval/replay.sqlite --summary
```

变体（`--variant-a` 默认 `base`）：

| 变体 | 做什么 | 回答的问题 |
| --- | --- | --- |
| `no_knowledge` | 去掉 `[你的认识]` 一段 | 带着这些认识，是不是说得更好 |
| `fold_self` | 她较早的原话换成占位行，只留最近 2 句 | 看着自己的旧话，是不是越说越像 |
| `no_short_push`（这两处字 2026-12-08 已从代码里删掉，之后这个变体不再有改动） | 去掉往短推的两处字 | 这两处字是不是把她推向一句点评 |

变体只对导出的请求做文本处理，生产代码里不为回放留开关。

## 第一步动作探针

`probe.py` 总是用 `--web-tools` 导出，再复用回放脚本的变体与模型请求装配。每个场景默认采样 5 次，每次只取模型的第一份回应，不执行任何工具。同一个库同一时间只跑一个探针：补样是先数再补，两个进程同时跑会补重。

```bash
# 只导出与变换，逐场景打印工具名单；不联网、不写库，也不显示请求正文
python3 scripts/affect_eval/probe.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/scenes --model <模型名> --dry-run

# 发真实请求（要部署者同意；沿用上面的两个环境变量，结果放仓库外）
python3 scripts/affect_eval/probe.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/scenes --out ~/klein-eval/replay.sqlite --model <模型名> \
    --variant base --samples 5

# 只读汇总，不发请求、不需要模型地址与密钥
python3 scripts/affect_eval/probe.py --out ~/klein-eval/replay.sqlite --summary
```

`--variant` 默认 `base`，其余取值与上面的回放变体相同；`--temperature` 可覆盖代码默认温度，`--limit` 只取前几个场景。对同一个 `(scene_id, variant, model)` 重跑时，只补到 `--samples` 指定的总条数，编号从已有最大值接着排；每条立即提交，中途失败后重跑能接上。要比较不同温度，应分别用不同的结果库。

四种动作按优先级互斥计数：第一份回应只要含搜索或抓取调用，就记 `lookup`（先去查）；否则有 `group_say.text` 或离场的 `final_text` 就记 `say`（直接开口）；否则含 `recall_context` 就记 `recall`（召回）；其余记 `silent`（沉默）。同一份回应既开口又查资料，仍记为 `lookup`；直接输出的普通文字不算说出口的话。所有工具调用的名字按原顺序存成 `tools_called`，不存工具参数。

汇总先按 `(variant, model)` 列场景数、样本数、各动作条数与“先去查的占比”（`lookup` 条数 ÷ 样本总数），再逐场景列动作计数；没有样本时占比为 `n/a`。终端只显示工具名或统计，不显示任何请求、回应正文。**占比只表示第一份回应选择了搜索或抓取，不代表已查到可靠资料；探针不执行工具，所以看不到查完之后说了什么。**

## 回想回放

回想请求可直接导出，使用真实的 `reflectionSystemPrompt()`、`reflectionUserPrompt()`
及线上同一条群聊行格式，但不会调用模型：

```bash
build/linux-debug/tools/replay/kleinbot_replay_dump --reflection \
    tools/replay/reflection-scenes/reflection-01.json /tmp/reflection-01.json
```

`--reflection` 不能和 `--web-tools` 同时使用。导出只装配请求，不调用模型、不写账本；
`KnowledgeGuard`、读法校验和账本写入都没有运行。导出的 `scene_id`、`kind`、`system`、
`messages`、`decision_ids` 与 `notes` 中，`notes` 写明离线边界：

```json
{
  "id": "reflection-01",
  "category": "parenthetical",
  "expect": {"style": "群友在玩笑或自嘲的句尾用一个孤立的“（”收住。", "marker": "（"},
  "note": "题目备注，不进入请求",
  "bot": {"name": "小满", "aliases": "满满"},
  "soul": "人格原文",
  "facts": "关于她的事实，可空",
  "group_card": [{"attribute": "常聊", "value": "书"}],
  "group_card_names_elsewhere": ["活动", "群规"],
  "knowledge": [
    {"id": 1, "kind": "group", "here": true, "text": "这个群周末常去爬山",
     "teaching": false, "strength": 0.7, "held": 0, "failed": 0},
    {"id": 2, "kind": "habit", "here": true, "text": "当…时，我…。",
     "teaching": false, "strength": 0.6, "held": 0, "failed": 2},
    {"id": 3, "kind": "person", "user": 101, "text": "阿青周末通常有空",
     "teaching": false, "strength": 0.5, "held": 0, "failed": 0}
  ],
  "lines": [
    {"user": 101, "nickname": "阿青", "text": "更早的现场", "ts": 0, "id": "old-1"},
    {"self": true, "id": "s1", "text": "她自己说的一句", "ts": 10},
    {"user": 102, "nickname": "老余", "text": "回复她", "ts": 20, "id": "m2",
     "reply_to": "old-1"}
  ],
  "experiences": [
    {"id": "d1", "ts": 10, "source": "engagement_turn", "action": "group_say",
     "move": "接一句", "shadow": true,
     "occasion": "当时的场合", "knowledge_ids": [1, 2],
     "readings": [{"feedback_id": "f1", "reading": "已有的读法"}], "line": "s1"},
    {"id": "d2", "ts": 30, "source": "engagement_turn", "action": "no_reply",
     "shadow": true, "occasion": "群友继续聊", "knowledge_ids": [2], "readings": []}
  ]
}
```

`ts` 是相对固定现场基准时刻的秒数。**scene 现在只支持这些字段**：

- 顶层：`id`（必需）、`bot`、`soul`、`facts`、`group_card`、
  `group_card_names_elsewhere`、`knowledge`、`lines`、`experiences`，以及只给脚本/人工看的
  `category`、`expect`、`note`。旧的 `people`、`before`、`aftermath`、`bystander` 会直接报错。
  `soul` / `facts` 是可空字符串，`group_card_names_elsewhere` 是可选字符串数组。
- `bot`：`name` 必需；`aliases` 是可选字符串，和主回放 `ReplayDump.cpp` 一样按字符串读；
  正文点到名字或别名都算提到她。
- `group_card`：可选数组，每项 `attribute`（非空、不重复）和 `value`；`value` 可空。`attribute` 以
  “说话形态”开头的项在回想提示里只出名字、不出值（ADR-044，与线上同一个 `reflectionUserPrompt`）。
- `knowledge`：可选数组；每项 `id`（正整数、不重复；省略时补下一个空号）、`kind`
  （`habit` / `style` / `group` / `person`，默认 `habit`；`style` 只能是全局的，不能写 `here`）、`here`（布尔，默认 `kind == "group"`）、
  `user`（仅 `person` 需要，正整数）、`text`（必需）、`teaching`（默认假）、`strength`
  （默认 0.6）、`held` / `failed`（默认 0）。`scope_group` / `scope_user` 不接受。
- `lines`：必需、至少一行。每行支持 `user`、`nickname`、`text`、`ts`，以及可选的
  `self`、`id`、`reply_to`、`mentions_bot`。`ts` 必须非递减，同一秒内保持数组顺序；
  非空 `id` 不得重复。`self: true` 的行用机器人的名字和号，`id` 是给经历引用的消息号；
  非 self 行的 `user` 必须是不等于机器人号的正整数，`nickname` 和 `text` 不能为空。
  `mentions_bot` 可以显式标出 @，正文里的名字/别名也会算。
- `experiences`：必需，1 到 `ReflectionRules::kExperiencesPerRun`（10）次。每项支持
  `id`（非空、不重复）、`ts`、`source`、`action`（都非空）、`move`、`shadow`、
  `occasion`、`knowledge_ids`、`readings` 和 `line`。经历 `ts` 必须严格递增；`source`
  不进入提示词，`action`、`move`、`shadow` 和 `occasion` 会显示在经历段。
  `move` 是她这次开口的做法，`shadow` 是布尔（默认假），按线上的她的打算一起渲染；
  本题库的 8 道题都把 `shadow` 写成 `true`，开口动作是 `group_say` 并带 `move`，沉默动作
  是 `no_reply`。`knowledge_ids` 去重、
  升序，只保留 `knowledge` 里仍列出的编号。`occasion`、`knowledge_ids`、`readings`
  可省略；`readings` 每项是 `{feedback_id, reading}`。
  旧的 `spoken`、`spoke`、`aftermath`、`after_known`、`called_after` 不接受。
- `line`：开口经历必须给，且必须是时间线里一条 `self` 行的 `id`，该行 `ts` 必须与经历
  `ts` 相同；`spoken` 取自这行的 `text`。沉默经历不给 `line`。第一次经历之前
  的 self 行可以不引用；第一次经历及其之后的每条 self 行都必须被某次开口经历引用。
- `expect`：`style` 是评测期望，`marker` 是要统计的字面标记；对照题另给
  `baseline_marker`（例如 07 为 `（`，08 为 `服了服了`）。这些字段都不进入 system/user。

线上 `ReflectionService.cpp` 的装配是私有实现；导出器照同一规则从时间线切：

1. 每次经历的 `aftermath` 是时间线中 `ts` 大于该经历 `ts` 的前
   `ReflectionRules::kAftermathMessages`（30）条记录，**包括 self 行和后面的经历**。
2. 沉默经历若时间线最早一行不晚于经历 `ts`，`afterKnown = true`；`calledAfter` 统计整条
   时间线里 `ts` 在 `(经历 ts, 经历 ts + kAftermathSeconds]` 内、非 self、且带
   `mentions_bot`/名字/别名或 `reply_to` 指向任意 self 消息的行数。
3. `shownUpTo` 取所有已展示 aftermath 的最大 `ts` 和各经历 `ts` 的最大值；`bystander`
   是 `ts > shownUpTo` 的非 self 行中最近至多 `ReflectionRules::kBystanderMessages`（60）条。
4. `people` 从已展示的 aftermath + bystander 的非 self 行按用户号排序推导；部署者昵称从
   整条时间线里 `user == kSceneManager` 的非 self 行走；self 消息号从整条时间线的 self 行取。
5. “此刻”取时间线最晚一行和最后一次经历中较晚的 `ts`，加 `kAftermathSeconds`，不是导出时的本机时间。

改线上 `ReflectionService.cpp` 这段装配时，要同步改 `ReflectionDump.cpp`；代码注释写明
了是照线上规则另算。`notes` 逐条写了离线差别。场景不合法时，命令行以一句中文原因失败。

本题库的 8 道题由 `python3 tools/replay/reflection-scenes/make_reflection_scenes.py
[--out 目录]` 重生成。每题是一条 75 行的时间线，内容逐题手写；脚本自检用显式判断并在
失败时以非零状态退出，不依赖 `assert`（`python -O` 下仍会检查）。

8 题的三次经历都在时间线下标 4、17、30，间隔 12 行、189 秒；行间隔在 8–25 秒之间且不等。
01/03/05 的标记句只出现在最后一次经历之后的 30 行内，且不进入前两次的 30 行窗口；
02/04/06 的标记句只出现在 bystander。脚本会按线上切分规则重算每句标记在请求里出现的次数，
要求全为 1；07 与 01、08 与 03 是最小对，除带标记的句子外完全相同。

线上回想的模型调用经 `ChatService::buildOnceInOrder()` 的 `onceRequest` 发出：
`temperature = 0.3`，`frequency_penalty = 0.0`，`presence_penalty = 0.0`，不带工具。探针
默认温度取 `0.3`，显式带两个 `0.0` penalty，不带工具；不读部署者的 `chat.temperature`。

回想探针调用导出器的 `--reflection`，沿用回放的模型请求装配（`KLEIN_REPLAY_BASE_URL`、
`KLEIN_REPLAY_API_KEY`），不调用线上回想服务，也不把认识或群卡写回生产库。它记录模型原文、
按线上规则解析出的 `changes` 与 `group_card`。`--samples` 默认 5，`--limit`、`--temperature`
参数同回放探针。`--extra-body` 是 JSON 对象，合并进请求体；不能覆盖 `model`、`messages`、
`tools`、`stream`，否则中文报错退出；其余同名键以附加体为准。`config` 是
`{"temperature": …, "extra_body": …}` 的规范化 JSON（键排序、无多余空白）。样本按
`(scene_id, model, config)` 已有数量补足；只有 sample 的 UNIQUE 冲突才会重查最大号重试，
其他 `IntegrityError` 直接报错。旧 `reflections` 表缺少 `config` 列时，探针和 `--summary`
都会给中文提示并退出，要求换一个 `--out`，不打印栈。数据库列为
`reflection_id, scene_id, model, config, sample, raw, parse_ok, changes_json,
group_card_json, created_at`；`raw` 保存模型原文。

```bash
# 只检查导出与请求装配，不联网、不写库
python3 scripts/affect_eval/reflect_probe.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/reflection-scenes --model <模型名> --dry-run

# 发真实请求（要部署者同意；结果放仓库外）
python3 scripts/affect_eval/reflect_probe.py --dump-bin build/linux-debug/tools/replay/kleinbot_replay_dump \
    --scenes tools/replay/reflection-scenes --out ~/klein-eval/replay.sqlite --model <模型名> \
    --samples 5

# 只读汇总（给 --scenes 时按题统计 marker/baseline_marker）
python3 scripts/affect_eval/reflect_probe.py --out ~/klein-eval/replay.sqlite \
    --scenes tools/replay/reflection-scenes --model <模型名> --summary
```

### 回想输出格式

线上模型出口先做两步预处理：`OpenAIStandard` 只在 `content` 开头正好是 `<think>` 且能
找到 `</think>` 时，剥掉开头到 `</think>` 的内容并去掉前导换行；`ChatService` 随后 trim
前后空白。`json_read::objectText()` 再取第一个 `{` 到最后一个 `}`，按 JSON 解析。
探针 `parse_reflection()` 照这一顺序处理，但 `raw` 仍保存模型原文。`content` 为空时不会
退回去读 `tool_calls` 的参数（线上没有这一步）。

根对象里 `readings`、`checks`、`changes`、`group_card` 四个键一个都没有时，`parse_ok=0`；
根不是对象或 JSON 解析失败也为 0。有这四个键之一且能解析成对象时为 1，即使没有 `changes`
键（这时 `changes_json='[]'`）。`changes` 跳过非对象项并截到 `MAX_CHANGES = 8`（出处
`KnowledgeRules::kMaxChangesPerRun`，`src/Affect/KnowledgeLedger.h`）；`op == "withdraw"`
读成 `"retire"`。`group_card` 跳过非对象项；事实截到 `MAX_GROUP_CARD_WRITES = 4`（出处
`ReflectionRules::kMaxGroupCardWrites`，`src/Affect/Reflection.h`），说话形态（`attribute` 以
“说话形态”开头）另截到 `MAX_SPEECH_SHAPE_ITEMS = 6`、`value` 为空的不收（出处
`src/Memory/GroupCardShape.h`）。对象的形状如下：

```json
{
  "changes": [
    {
      "op": "add | modify | retire",
      "id": 0,
      "text": "当…时，我…。",
      "search_text": "关键词 口语说法",
      "evidence": ["decision:…"],
      "why": "一句理由"
    }
  ],
  "group_card": [{"attribute": "…", "value": "…"}]
}
```

探针不校验 `add` / `modify` / `retire` 的业务约束，也不校验 `readings` / `checks`，只保存
解析出来的对象；`changes_json` 与 `group_card_json` 用紧凑 JSON 写入 `reflections` 表。
`--summary` 按 `model + config` 分组，再按场景列样本数、`parse_ok` 成功数、解析失败数、只对
`parse_ok=1` 样本计算的平均 `changes` 条数，以及“写了 kind=style 的样本数 / 解析成功样本数”；
逐条列出每条 `op=add` 的 `text`（去重计数）。群卡的说话形态（ADR-044，`attribute` 以“说话形态”开头
的项）另有一张表：按 `model + config` 报“写了说话形态项的样本数 / 解析成功样本数”，并在每个场景下
列出各项的 `attribute：value`（去重计数）。解析与线上一致：群卡的事实至多 4 项，说话形态另算、至多
6 项，说话形态的 `value` 为空的不收。探针不做多人证据与材料量的核对（线上由 `speechShapeHeard` 做，
ADR-044），所以用它看说话形态时，会看到线上会被挡掉的项。
给 `--scenes` 时，对 `expect.marker` 非空的题另报“kind=style 的 add 正文含 marker 的样本数 / parse 成功
样本数”，并另列“写了 kind=style 的样本数 / 解析成功样本数”；`expect.baseline_marker` 非空的对照题
用同样的统计，并与对应题并排输出。对照优先
按“只差带标记的句子、经历和其余行相同”识别，认不出再退回时间线行数/经历位置，最后才用
唯一 marker。

marker 命中只看每条 `kind=style` 的 add 的完整 `text`（包含“例：”后面的部分）；对照题同样。**口径变了**：2026-12-18（ADR-044）之前，命中数的是所有 `op=add` 的正文（不管 kind），之后只数 `kind=style` 的 add；两种口径下的数字不能直接比，要比旧数字，拿旧的 `changes_json` 按旧口径重算。
`（` 这个标记不用简单的
子串匹配：正文里出现被引号括起的“（”（如 `“（”`）、正文里“（”的个数多于“）”的个数
（如直接引了没闭合的 `例：我的厨艺全凭运气（`），或者正文含“括号”且含“句尾 / 句末 /
结尾 / 收尾 / 半个 / 单个 / 左括号 / 孤立 / 不闭合 / 没闭合 / 开括号”之一，才算命中；
后一种不要求出现字面“（”。成对括号加“括号”二字本身不算命中。其他 marker 仍按完整
`text` 子串匹配。

### 与线上回想的已知差别

- 导出器直接拿场景里的认识、群卡、读法和时间线，不读线上账本/群卡库；线上回想读取当时账本里仍有效的认识和群卡。读法校验、检验、群卡写入和 `KnowledgeGuard` 都不运行。
- 切分规则与线上一致，但固定题库的 `lines` 是人工截取的片段，不是线上完整的群聊缓冲区；线上用真实缓冲区判断 `windowIntact` 和全部窗口消息，离线只用这条时间线。`people`、部署者昵称和 self 消息号也由这条时间线推导。
- 线上她在决策之后才把话写进群聊缓冲区，可能跨秒、经过语音或分条发送；这时她自己的话会出现在自己 aftermath 的开头。场景格式要求 `line` 行 `ts` 与经历 `ts` 相同，一律按“自己的话不出现在自己 aftermath”处理。
- 一次开口分成多条消息的情况场景不能表达。
- “此刻”按时间线最晚一行和最后一次经历中较晚者加 20 分钟；线上是运行时的当前时间。
- 探针只发 OpenAI 兼容请求；线上还有后台模型回退、不同供应商适配和模型注册表解析。探针不运行回想服务，也不做结构校验、`KnowledgeLedger` 写入或群卡写入；其结果只代表模型按这批固定提示词选择输出的倾向。

## 被 @ 回复

群里有人 @ 她之后，回复走的是另一条路：`Message::handleMessage` → `ChatService::reply`。`--at-reply` 把一个场景喂给这条路的真实代码，导出第一次发给主模型的请求。改这条路之前和之后各导一遍，逐字节比较，就知道请求变没变。

```bash
build/linux-debug/tools/replay/kleinbot_replay_dump --at-reply \
    tools/replay/at-scenes/at-01-private-only.json /tmp/at-01.json
```

`--at-reply` 不能和 `--reflection`、`--web-tools` 同时使用；和 `--continuous` 一起用时要加 `--split`。

加 `--split` 按会话拆分打开后的样子装配（ADR-050，线上开关 `kConversationSplitEnabled` 默认关）：群里不读提问者的个人会话，召回按来源限定，在场的人只带别人能知道的称呼与备注（ADR-052），工具表多一个 `read_person_card`；`history`、由它整理出的 `memories` 与人物卡的称呼、备注按 `venue` 记来源。同一个场景加与不加各导一份，就是打开前后的差别；场景里写了 `context_digest` 也不会用到。

### 被 @ 与主动接话交替

`--at-reply --split --continuous` 按会话拆分与连续上下文都打开后的样子（ADR-056）导出连续几轮：

```bash
build/linux-debug/tools/replay/kleinbot_replay_dump --at-reply --split --continuous \
    tools/replay/at-continuous-scenes/at-continuous-01-takes-turns.json /tmp/at-continuous-01.json
```

场景格式同下面的被 @ 场景，那是第一轮；另加 `later_turns`，每一轮写：

- `trigger`：`at`（被 @，另写 `asker` 与 `at`）或 `join`（她主动接话）；
- `after`：离上一轮多少秒；
- `lines`：这中间群里说的话，`ts` 是相对这一轮的负秒数。她说过的话写成 `"self": true` 的行，因为导出不调模型。

导出的 `turns` 每一项多一个 `continues_same_kind`：是不是原样接着上一次同一种轮次。两种轮次的 system 与工具表不同，只能和同一种比。

| 场景 | 看什么 |
| --- | --- |
| `at-continuous-01-takes-turns` | 交替五轮，都没有尾巴：两种各自接着自己上一次 |
| `at-continuous-02-tail-is-dropped` | 第一轮带召回到的旧话，第三轮带更早的群消息：只在那一轮，后面一个字也没有 |

### 它钉住的现状

群里被 @ 时，读写的是**提问者个人的会话**，不分话是在私聊说的还是在群里说的。所以群聊的请求里会带上提问者的私聊原话，滚动摘要和自动召回也是按人查的。这是已知的问题，会话拆分打开时会改掉（`--split`）。下面写的是不加 `--split` 时的样子。

| 场景 | 钉住什么 |
| --- | --- |
| `at-01-private-only` | 只有私聊历史：私聊原话作为历史进请求 |
| `at-02-this-group-only` | 只有本群的历史：以前 @ 她的几轮进请求 |
| `at-03-private-and-groups` | 私聊、本群、另一个群都有：按时间混在一起进请求；另带群卡与人物卡 |
| `at-04-rolling-digest` | 历史长到触发滚动摘要：私聊与群聊原文一起合并，摘要进请求 |
| `at-05-automatic-recall` | 问以前说过的事：过了存活时间的私聊原话经召回进请求 |
| `at-06-no-history` | 没有任何历史：只有这一句和群背景 |
| `at-07-custom-persona` | 提问者设了人格、选了模型：群里也用这个人自己的 |
| `at-08-unmonitored-group` | 群没有开观察：没有群背景，个人历史照样进请求 |
| `at-09-bare-at` | 只发一个 @：群里刚说的话一句都不进请求，只剩一行热词，靠个人历史接话 |
| `at-10-short-reply` | 只回一个“嗯”：群背景还在，但只有最近几条，更早的不带 |
| `at-11-private-matter-in-group` | 突然说起只在私聊里提过的事：私聊原文自动进请求，普通的和不想让人知道的都在 |
| `at-12-notes-about-someone-present` | 群友问起另一个在场的人：那个人卡片上的备注，群里记的和私聊里记的都自动进请求 |
| `at-13-asking-about-someone-marked` | 群友打听在场的人：卡片上标了能的、标了不能的、没标的都有。加 `--split` 才看得出差别 |
| `at-14-asking-about-oneself` | 本人问她记得自己什么：自动摆的仍只有别人能知道的，整张要她用 `read_person_card` 去看 |

### 场景格式

```json
{
  "id": "at-example",
  "pins": "这个场景钉住的是什么，一句话",
  "bot": {"name": "小满"},
  "soul": "人格原文",
  "asker": {"user": 1001, "nickname": "阿青"},
  "history": [
    {"role": "user", "text": "私聊里说的话", "ts": -1800, "venue": "private"},
    {"role": "assistant", "text": "她在群里的回答", "ts": -1200, "venue": "group", "group": 10001}
  ],
  "lines": [{"user": 1002, "nickname": "老余", "text": "群里先前的一句", "ts": -60, "id": "m1"}],
  "at": {"text": "@ 她时说的这一句", "id": "m2"}
}
```

所有 `ts` 都是相对“她被 @ 那一刻”的秒数，不大于 0，同一个数组里从早到晚排。

- `id`、`pins`：必需。`pins` 写明这个场景钉住的是什么，不进请求。
- `end_clock`：被 @ 那一刻是当天第几秒，默认 72000（20:00）。日期固定为 2026-12-08。
- `bot`（`name`、`aliases`）、`soul`、`facts`：与主回放相同。
- `group_monitored`：这个群开没开观察，默认开。没开时 `lines` 不会入库，也就没有群背景。
- `asker`：必需，@ 她的人。`persona` 是这个人自己设的人格，`model` 是自己选的模型，都可以不写。
- `history`：提问者以前的会话行，按时间写进会话库。`role` 是 `user` 或 `assistant`。`repeat` 把这一行的内容重复若干遍，用来凑出很长的历史。
  - `venue` 是这一行的场合，每行必需：`private` 是私聊；`group` 是群里，要再写 `group`（群号）。本群的群号是 10001。它随行存进库当来源。**不加 `--split` 时导出不会因它而变**；加了就按它分哪些该进、哪些不该进。
  - 早于存活时间（代码默认 3600 秒）的行不直接进请求，只能被召回。
- `context_digest`：历史长到触发滚动摘要时必需，是杂务模型合并后的回答（导出不调模型）。没触发却写了会报错。
- `memories`：提问者的长期记忆。`text` 必需；`type`、`search_text` 可选；`source_line` 指明是从 `history` 第几行（从 1 数）整理出来的。`fact` 把它写成结构化事实：`subject_key`、`subject_type`、`subject_name`、`predicate`、`value`，`aliases` 可选。
- `group_card`、`people`（`user`、`names`、`notes`）：群卡与人物卡。`notes` 与主回放相同；`names` 是称呼，每条写 `{"slot": "wanted_name", "text": "…"}`，`slot` 是 `wanted_name`、`my_name`、`name_for_me` 之一。
  - `notes` 的一条可以写成一句话，也可以写成 `{"text": "…", "venue": "private"}`，标明是在哪记的。`venue` 的写法同 `history`，`private` 指和卡片上那个人的私聊；不标算来源不明。同样只在加 `--split` 时起作用。`names` 的写法一样。
  - `names` 与 `notes` 的一条还可以写 `"others_may_know": true` 或 `false`，就是她记的时候标的“别人能不能知道”；不写算会话拆分打开之前记的。也只在加 `--split` 时起作用。
- `lines`：群里先前说过的话。别人的行要有 `user`、`nickname`、`text`、`ts`，可带 `id`、`reply_to`、`mentions_bot`；她自己的行是 `"self": true`、`text`、`ts`。它和 `history` 互不影响：提问者以前在本群 @ 过她，两边都要写。
- `at`：必需，触发的这一句，`text` 不带 @ 本身，只发一个 @ 时写空串；可带 `id`、`reply_to`。

### 导出的内容

`scene_id`、`kind`（`at_reply`）、`system`、`messages`、`tools`、`sampling`、`notes` 与其他导出相同，另有两项：

- `model`：用的是哪个模型名。
- `digest_requests`：这一次交给杂务模型合并摘要的材料，没有触发时是空数组。

### 导出为什么可信，差在哪里

`tests/ReplayDumpTests.cpp` 另起一套最小装配直接调 `Message::handleMessage`，断言两边逐字相同。

这条路上用到“现在”的各个类都收一个可注入的时钟（`src/utils/WallClock.h`，不给就是系统时间）。导出时给的是场景时刻，所以同一个场景每次导出都一样。

与线上的已知差别：

- 注册表里的工具只接了 `recall_conversation`（加 `--split` 时另有 `read_person_card`），其余工具的定义与使用说明没有接。
- 认识账本没有接，她学来的认识不在请求里（私聊的导出接了）。
- 判定器没有接（线上是影子期，不影响请求）；话题会话没有接（它不改这条路的请求）。
- 图片、语音、`#命令` 没有支持。群聊材料长到要先压成摘要时会报错，请把 `lines` 写短。
- 历史存活时间与采样参数是代码默认值，线上的以配置为准。

## 私聊回复

有人私聊她一句时的请求，走的也是 `Message::handleMessage` → `ChatService::reply`。认识由真实的账本与 `affect::knowledgeCardFor` 挑，和线上同一条路（ADR-029）。

```bash
DUMP=build/linux-debug/tools/replay/kleinbot_replay_dump
SCENE=tools/replay/private-scenes/private-03-asking-for-help.json
$DUMP --private $SCENE /tmp/with.json
$DUMP --private --no-knowledge $SCENE /tmp/without.json
```

两份只差 system 里人物卡之后的 `[你的认识]` 一段（带了说话方式时，最后一条 user 消息尾部也多一段），别的逐字相同，拿去各采样几次就能比带不带认识的差别。加 `--split` 按会话拆分打开后的样子装配，两份都要加。`--private` 不能和 `--at-reply`、`--reflection`、`--web-tools`、`--continuous` 同时使用。

| 题 | 看什么 |
| --- | --- |
| `private-01-small-talk` | 普通闲聊：会不会把做法用得太重 |
| `private-02-asking` | 问一件具体的事：有“先给结论”的教导，旧话靠召回 |
| `private-03-asking-for-help` | 求助：“先体谅”与“先给结论”两条都在 |
| `private-04-one-word` | 只发一个词：会不会因为带了认识就说多 |
| `private-05-catchphrase` | 对方偶尔用一个口癖，账本里有对应的说话方式，这一轮正好带上 |
| `private-06-group-knowledge-in-ledger` | 账本里混着某个群的、关于别人的认识：都不该出现在请求里 |

场景格式同被 @ 场景，不同的是：

- `say`：必需，代替 `at`。对方这一句，`text` 不能为空，可带 `id`。
- `knowledge`：账本里的认识，写法同主回放的 `knowledge`（`text`、`kind`、`here`、`user`、`teaching`、`strength`）。`here` 与 `kind: group` 挂在群 10001 上，私聊里取不到，用来出混着群认识的题。
- `ts` 相对对方说这一句的那一刻。没有 `lines`、`group_card`、`group_monitored`；`facts` 写了也不进私聊的请求。

说话方式（`kind: style`）带不带，看 `history` 里对方在私聊说的话有多少句用了它的标记，偶尔用时按比例带。具体到一道题是确定的：由对方的号码、`say` 的 `id` 和时刻算出来，想换一个结果就改 `id`。

导出的内容同被 @ 回复，`kind` 是 `private_reply`。与线上的差别也相同，只是认识账本接上了；图片、语音、`#命令` 没有支持。

## 离线试写“我自己的样子”

把她的人格、各处的说话形态、她学来的做法放在一起，由她写出几条“我自己的样子”（#7）。这里只离线试，没有接进她平时的运行，也不调用模型。提示词与检查都是 `src/Affect/SelfPortrait` 的。

```bash
DUMP=build/linux-debug/tools/replay/kleinbot_replay_dump
$DUMP --self-material <数据库> <人格文件> /tmp/material.json               # 取材料，只读打开数据库
$DUMP --self-material --places 1,3 <数据库> <人格文件> /tmp/half.json      # 只取其中几处，试“换一半材料”
$DUMP --self-request /tmp/material.json /tmp/request.json                  # 出请求：system + 一条 user
$DUMP --self-check /tmp/material.json /tmp/answer.txt /tmp/result.json     # 查模型的回答
```

没有真实材料时用 `self-scenes/` 里编的三份：`self-01-far-apart` 几处差别很大、还没有自己的样子；`self-02-one-place` 只有一处；`self-03-already-has-self` 已经有几条，配一份回答 `answer-03.txt`，两条收、两条不收。

材料里有什么：

| 字段 | 内容 |
| --- | --- |
| `soul` | 人格原文 |
| `self` | 她现在自己的样子：`id`、`text`、`age_days`（写下几天了）、`from`（取自哪几处）。库里还没有，导出时是空的；要试第二次，把上一次结果里的 `self` 抄进来 |
| `places` | 各处：`place` 是序号，`speech` 是群卡里的“说话形态”各项，`said` / `days` 是她在那里说过多少句、待了多少天，`null` 是数不出来 |
| `practices` | 她自己学来的、对哪里都算的做法，带成立、不成立的次数（与回想时给她看的同一个算法） |
| `taught` | 部署者教的做法与说话方式，只供对照 |
| `notes` | 导出时的说明，不进请求 |

- **说过多少句**只算发出去了的回应，一次回应算一句；**待了多少天**是那一处从第一条决策记录到最后一条。开始记录之前的不在里面。
- **处的序号**只由库里有哪些处决定，用 `--places` 只取一部分时不重新编号，几次结果里的“第 N 处”是同一处。同一份数据库才对得上：多了或少了一处，序号会变。
- **没有群号、号码和昵称**：有像号码的长数字，或有库里认得出的名字（群友昵称、群名、人物卡上的称呼）的文字，整条不导出，人格是整行不导出；去掉了几段写在 `notes` 里，也打到标准错误。早就不在库里的昵称认不出来，**导出之后先看一眼再用**。昵称恰好是常用词时，会多去掉几条。
- 数据库是 WAL 模式时，SQLite 可能在旁边建 `-shm`、`-wal` 文件。用备份出来的副本，别直接指向正在用的库。

结果里 `accepted` 是收下的改动，`refused` 是没收的与原因，`self` 是改完之后的全部几条，每条带着取自哪几处。回答读不出来时报错、不写结果文件：那不等于“什么都不改”。

## 怎么读结果

盲评只问一句：**这两句里，哪一句放在群里更像会有人接？** 左右顺序随机，不显示哪句是哪个版本。两边都没开口的自动记平局。

符号检验，平局不计：

| 非平局的对数 | 一方至少赢几对才算数 |
| --- | --- |
| 30 | 21 |
| 50 | 33 |

达不到就是“分不出”，按没有差别处理。**不要追加样本直到显著。**

护栏：该沉默的场景另外统计开口率。任何版本让它明显上升，就不能上线。

每个问题开跑之前，先在迭代日志里写下：什么结果算“有用”，什么结果算“我错了”。

## 数据放哪

候选、评分与探针样本只写库外的 `replay.sqlite`（文件权限 `0600`）；会话探针单独建 `probes` 表，保留第一步动作、调用的工具名与说出口的话；回想探针单独建 `reflections` 表。**不要写进生产库**：候选一旦进了 `affect_executions`，会被回想当成她真说过的话。
