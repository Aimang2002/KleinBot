# 离线回放

线上流量小，做不了线上对比。这里的办法是：**同一段群聊，两个版本各接一句，部署者盲评哪一句更像会有人接。**

它是手动的评测工具，不随发布包，只在开着测试的构建（`linux-debug`）里编。

## 评测工具

| 东西 | 在哪 | 做什么 |
| --- | --- | --- |
| `kleinbot_replay_dump` | 本目录，C++ | 给一个场景，导出“本来要发给主模型的那一份请求” |
| 固定题库 | `scenes/`，30 个 | 虚构的群聊现场，开口与沉默各 15 个 |
| `replay.py` / `judge.py` | `scripts/affect_eval/` | 生成两个版本的候选、盲评、出结果 |
| `probe.py` | `scripts/affect_eval/` | 同一场景多次采样，只统计第一步动作，不执行工具 |

## 导出为什么可信

`kleinbot_replay_dump` 不自己拼提示词。它把场景喂给真实的 `EngagementService::runTurn`（材料、认识、人物卡、群卡、事实卡），再经真实的 `ChatService::requestInCharacter` 接上人格与服务契约，最后落到一个只记录、不发出的模型出口上。`tests/ReplayDumpTests.cpp` 另起一套最小装配直接跑会话轮，断言两边逐字相同。

与线上的已知差别，读结果时要记得：

- 默认只带会话轮自己的动词（`group_say`、`leave_topic`、`recall_context`，召回以本轮预算为准）。加 `--web-tools` 时，注册表里只接真实的 `WebSearchAction` 与 `WebFetchAction`，同时导出 `klein_web_search`、`klein_web_fetch` 的定义与线上群会话轮的使用说明；搜索提供方与抓取 HTTP 回调都是离线假件，不会真的执行。看图、写卡等其余注册表工具没有接。
- 判定器没有接。线上是影子期，判定器的计划本来就不生效。
- 采样参数是代码默认值，线上的以配置为准，跑的时候用 `--temperature` 对齐。
- 时钟、群号、QQ 号是固定的虚构值。日期选在对照分组为“照常”的一天，认识照常带。
- 触发方式支持 `lull`（会话已在跟、话头停下来）、`mention`（没有会话、有人提到她的名字）、`address`（会话已在跟、有人叫她）。冷启动（`cold_start`）还没有支持。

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

题库里的人格、认识都是为了出题编的，不是线上的。要问“线上现在这些认识有没有用”，用下面的滚动题。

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

真实场景比固定题库多用三个可选字段：`end_clock`（最后一行落在当天第几秒，保住“几点钟说的”；日期仍是固定的那一天）、`knowledge[].kind / here / user`（线上还留着挂在群上、人上的旧认识）、`people[].slots`（整张人物卡按库里的样子放进去）。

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

候选、评分与探针样本只写库外的 `replay.sqlite`（文件权限 `0600`）；探针单独建 `probes` 表，保留第一步动作、调用的工具名与说出口的话。**不要写进生产库**：候选一旦进了 `affect_executions`，会被回想当成她真说过的话。
