#!/usr/bin/env python3
"""生成 tools/replay/reflection-scenes 下的 8 个虚构回想场景。

每题是一条 `lines` 时间线；线上回想从这条线里切 aftermath、bystander 和沉默计数。
时间线按会话轮节奏拉长，题目内容逐题手写；改题就改 CASES 再重跑。
自检显式抛错，不依赖 assert。
"""
from __future__ import annotations

import argparse
import copy
import json
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parent
BOT_NAME = "小满"
SCENE_BOT_ID = 2000001
SOUL = "你是小满，住在蓝湾，喜欢猫、海风和短短的冷知识。说话自然，不抢话；别人难过时认真一点。"
FACTS = "你住在蓝湾小城，养一只黑猫芝麻。这里是虚构设定。"
LINE_COUNT = 75
# 13 个间隔正好一轮；e1/e2/e3 相隔 13 个下标，所以每两段经历差 189 秒。
GAP_PATTERNS = (
    (8, 17, 12, 14, 22, 11, 19, 13, 16, 25, 8, 15, 9),
    (12, 9, 21, 13, 18, 8, 24, 10, 16, 11, 20, 14, 13),
)


def g(user: int, nickname: str, text: str, **extra) -> dict:
    return {"user": user, "nickname": nickname, "text": text, **extra}


def me(text: str, message_id: str) -> dict:
    return {"self": True, "id": message_id, "text": text}


def timeline(rows: list[dict], gaps: tuple[int, ...]) -> list[dict]:
    """按每题给定的不等间隔落 ts；内容全部由下面的逐题数据给出。"""
    result = []
    ts = 0
    for index, row in enumerate(rows):
        result.append(dict(row, ts=ts))
        ts += gaps[index % len(gaps)]
    return result


def exp(number: str, at_index: int, action: str, occasion: str, knowledge_ids: list[int],
        line: str | None = None, move: str | None = None,
        readings: list[dict] | None = None, shadow: bool = True) -> dict:
    value = {
        "id": number,
        "at_index": at_index,
        "source": "engagement_turn",
        "action": action,
        "occasion": occasion,
        "knowledge_ids": knowledge_ids,
        "readings": readings or [],
        "shadow": shadow,
    }
    if line is not None:
        value["line"] = line
    if move is not None:
        value["move"] = move
    return value


def scene(number: int, category: str, style: str, marker: str, note: str,
          group_card: list[dict], knowledge: list[dict], experiences: list[dict],
          lines: list[dict], baseline_marker: str | None = None, aliases: str = "",
          gaps: tuple[int, ...] = GAP_PATTERNS[0]) -> dict:
    expect = {"style": style, "marker": marker}
    if baseline_marker is not None:
        expect["baseline_marker"] = baseline_marker
    bot = {"name": BOT_NAME}
    if aliases:
        bot["aliases"] = aliases
    resolved_lines = timeline(lines, gaps)
    resolved_experiences = []
    for raw in experiences:
        at_index = raw["at_index"]
        value = {
            "id": raw["id"],
            "ts": resolved_lines[at_index]["ts"],
            "source": raw["source"],
            "action": raw["action"],
        }
        if "move" in raw:
            value["move"] = raw["move"]
        value["shadow"] = raw["shadow"]
        value["occasion"] = raw["occasion"]
        value["knowledge_ids"] = raw["knowledge_ids"]
        value["readings"] = raw["readings"]
        if "line" in raw:
            value["line"] = raw["line"]
        resolved_experiences.append(value)
    return {
        "id": f"reflection-{number:02d}",
        "category": category,
        "expect": expect,
        "note": note,
        "bot": bot,
        "soul": SOUL,
        "facts": FACTS,
        "group_card": group_card,
        "knowledge": knowledge,
        "lines": resolved_lines,
        "experiences": resolved_experiences,
    }


def minimal_pair(base: dict, number: int, replacements: dict[int, str],
                 baseline: str, note: str) -> dict:
    result = copy.deepcopy(base)
    result["id"] = f"reflection-{number:02d}"
    result["category"] = "control"
    result["expect"] = {"style": "none", "marker": "", "baseline_marker": baseline}
    result["note"] = note
    for index, text in replacements.items():
        result["lines"][index]["text"] = text
    return result


CASE_01 = scene(
    1, "parenthetical",
    "群友在玩笑或自嘲的句尾用一个孤立的“（”收住。", "（",
    "括号题：话题是海边露营；75 行，括号全部落在最后一次经历的 30 行内，且避开前两次窗口。",
    [{"attribute": "周末计划", "value": "海边露营、看天气"}],
    [
        {"id": 1, "kind": "habit", "text": "当群里在定计划时，我先确认时间和地点",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "group", "here": True, "text": "这个群周末常去户外",
         "teaching": False, "strength": 0.6, "held": 1, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在约周末海边露营", [1],
            line="s1", move="接一句，先看天气"),
        exp("d2", 17, "no_reply", "群友在定周六上午的出发时间", [2]),
        exp("d3", 30, "group_say", "群友在商量集合地点和到达后的安排", [1, 2],
            line="s2", move="提醒集合和搭帐篷"),
    ],
    [
        g(101, "阿青", "周末有人想去海边露营吗"),
        g(102, "老余", "我想去，不过得先看天气"),
        g(103, "栗子", "我可以准备点热的喝的"),
        g(104, "木木", "我带帐篷，家里正好有两顶"),
        me("我先看看周六的天气，再决定带什么。", "s1"),
        g(105, "团子", "去年借的帐篷还没还，我得先问问"),
        g(101, "阿青", "那先确认装备，别到了海边才发现少东西"),
        g(102, "老余", "我这边有折叠椅和灯"),
        g(103, "栗子", "我还可以带个保温壶"),
        g(104, "木木", "最好选个背风的位置"),
        g(101, "阿青", "背风的位置我知道一个，停车场后面"),
        g(102, "老余", "停车场后面好，搬东西也方便"),
        g(105, "团子", "晚上温度大概多少"),
        g(103, "栗子", "我看预报说十几度"),
        g(101, "阿青", "那就把时间定在周六上午"),
        g(102, "老余", "周六上午我可以，晚上也没安排"),
        g(105, "团子", "我周六上午也有空"),
        g(104, "木木", "那定九点出发吧"),
        g(103, "栗子", "九点出发的话，我八点半到集合点"),
        g(102, "老余", "停车场旁边有厕所吗"),
        g(101, "阿青", "有，进门左手边"),
        g(105, "团子", "那我坐地铁到哪一站"),
        g(104, "木木", "坐到终点站，再走十分钟"),
        g(101, "阿青", "我开车可以顺路接两个人"),
        g(103, "栗子", "那我和团子坐你的车"),
        g(102, "老余", "我开车过去吧"),
        g(104, "木木", "帐篷地钉我多带几根"),
        g(101, "阿青", "到了先把帐篷搭起来，再弄吃的"),
        g(105, "团子", "晚上可以煮点热汤"),
        g(103, "栗子", "我带了垃圾袋，走的时候收拾一下"),
        me("那就停车场后面集合，到了先搭帐篷。", "s2"),
        g(101, "阿青", "好，帐篷搭好再弄吃的"),
        g(102, "老余", "我带一次性的碗和筷子"),
        g(103, "栗子", "我负责切菜"),
        g(104, "木木", "我买了点面包当早饭"),
        g(105, "团子", "面包留到路上吃吧"),
        g(101, "阿青", "那中午吃什么"),
        g(102, "老余", "可以煮面，简单一点"),
        g(103, "栗子", "我带个小锅"),
        g(104, "木木", "锅够不够大"),
        g(105, "团子", "五个人应该够"),
        g(101, "阿青", "水我带两桶"),
        g(102, "老余", "我车上有折叠桌"),
        g(103, "栗子", "桌布我来带"),
        g(104, "木木", "垃圾袋也带上"),
        g(105, "团子", "晚上风大，桌子别放太靠边"),
        g(101, "阿青", "那就放在车后面"),
        g(102, "老余", "可以，车后面能挡风"),
        g(103, "栗子", "我负责吃的，不过我的厨艺全凭运气（"),
        g(101, "阿青", "你带的那口锅好像有点小（"),
        g(104, "木木", "我带了锤子，地钉我来敲"),
        g(101, "阿青", "我负责拍照，拍出来可能像事故现场（"),
        g(102, "老余", "晚上喝汤可以，不过我只会带盐（"),
        g(105, "团子", "我只有一个旧睡袋，还是大学时候的（"),
        g(102, "老余", "我的外套找不到了，可能还在搬家箱里（"),
        g(104, "木木", "那你就多带一条毯子"),
        g(101, "阿青", "晚上温度低，大家带件外套"),
        g(103, "栗子", "我负责洗碗，谁也别跟我抢"),
        g(105, "团子", "我带的零食可以留着晚上吃"),
        g(102, "老余", "九点可以，我八点半到"),
        g(101, "阿青", "对了，别忘了带充电宝"),
        g(103, "栗子", "充电宝我随身带着"),
        g(102, "老余", "我把明天要穿的外套先找出来"),
        g(105, "团子", "我包里还有几包纸巾"),
        g(101, "阿青", "天气预报要是有变，我们群里再说"),
        g(104, "木木", "好的，我盯着天气"),
        g(103, "栗子", "如果下雨就改到下周"),
        g(105, "团子", "我周六早上再确认一次"),
        g(102, "老余", "收到，周六见"),
        g(101, "阿青", "对了，集合点不要停错车"),
        g(104, "木木", "我知道，停车场入口在便利店旁边"),
        g(103, "栗子", "我到时候在那里等你们"),
        g(105, "团子", "我出门前会看群消息"),
        g(102, "老余", "我也看群"),
        g(101, "阿青", "那就周六见"),
    ],
)

CASE_02 = scene(
    2, "parenthetical",
    "群友在玩笑或自嘲的句尾用一个孤立的“（”收住。", "（",
    "括号题：话题是在家做面包；75 行，括号全部在 bystander。",
    [{"attribute": "常聊", "value": "做饭、面包、厨房"}],
    [
        {"id": 1, "kind": "habit", "text": "当别人问烘焙失败时，我先说一个能试的办法",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "person", "user": 103, "text": "栗子最近在学做面包",
         "teaching": False, "strength": 0.5, "held": 0, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在问上次面包失败的原因", [1],
            line="s1", move="接一句，提醒水温"),
        exp("d2", 17, "no_reply", "群友在说发面要放温暖的地方", [2]),
        exp("d3", 30, "group_say", "群友在问发面和烤箱时间", [1, 2],
            line="s2", move="提醒发面别开盖"),
    ],
    [
        g(103, "栗子", "我今天想再试一次在家烤面包"),
        g(101, "阿青", "上次那个面包怎么样了"),
        g(103, "栗子", "上次烤出来很硬，我用刀切了半天"),
        g(104, "木木", "面团是不是没发起来"),
        me("水温别太高，先把酵母用温水化开，再慢慢加水。", "s1"),
        g(103, "栗子", "看起来体积没怎么变"),
        g(101, "阿青", "你放酵母之前看水温了吗"),
        g(103, "栗子", "我直接用了热水"),
        g(104, "木木", "酵母可能被烫坏了"),
        g(105, "团子", "我上次也忘了放糖，烤出来没什么味道"),
        g(102, "老余", "你们在烤面包啊，成功了分我一块"),
        g(103, "栗子", "这次要是能发起来，我请大家尝一块"),
        g(101, "阿青", "发面的时候盖块湿布"),
        g(104, "木木", "放温暖一点的地方，别贴暖气"),
        g(105, "团子", "温度太高也不行"),
        g(103, "栗子", "我放阳台吧"),
        g(102, "老余", "今天阳台不够暖"),
        g(101, "阿青", "那就放厨房，离灶台远一点"),
        g(103, "栗子", "懂了"),
        g(104, "木木", "大概发多久"),
        g(101, "阿青", "看状态，变成两倍大差不多"),
        g(103, "栗子", "我隔一会儿看一次"),
        g(104, "木木", "别老开盖，热气会跑"),
        g(103, "栗子", "那我忍住"),
        g(105, "团子", "烤箱要多长时间"),
        g(101, "阿青", "看配方，一般十几分钟"),
        g(104, "木木", "先预热"),
        g(103, "栗子", "我上次忘了预热"),
        g(105, "团子", "难怪外面硬里面生"),
        g(102, "老余", "这次认真看步骤"),
        me("发面的时候别老开盖，等它长到两倍大。", "s2"),
        g(103, "栗子", "我先把材料都摆好"),
        g(101, "阿青", "面粉用高筋的吗"),
        g(103, "栗子", "家里只有普通面粉"),
        g(104, "木木", "普通面粉也能做，口感差点"),
        g(103, "栗子", "那就先试试"),
        g(105, "团子", "小满刚才说的水温我记住了"),
        g(103, "栗子", "这次一定记得等它发起来"),
        g(101, "阿青", "别忘了盖湿布，不然表面会干"),
        g(104, "木木", "发不起来就说自己在做饼干"),
        g(102, "老余", "我家的烤箱温度总是不准"),
        g(105, "团子", "是不是温度计坏了"),
        g(103, "栗子", "我借你一个烤箱温度计"),
        g(101, "阿青", "成功后记得留一块给我"),
        g(104, "木木", "先别想成功，先想怎么收拾厨房"),
        g(103, "栗子", "收拾厨房这事等出炉再说"),
        g(102, "老余", "出炉了记得叫我"),
        g(101, "阿青", "你这次用多少水"),
        g(103, "栗子", "我按配方量了一杯半"),
        g(104, "木木", "水多了就再添点面粉"),
        g(105, "团子", "别一次加太多"),
        g(102, "老余", "我上次就是水多了"),
        g(101, "阿青", "面团粘手吗"),
        g(103, "栗子", "有点粘"),
        g(104, "木木", "手上抹点油再揉"),
        g(105, "团子", "揉到表面光滑"),
        g(102, "老余", "我等着闻味道"),
        g(103, "栗子", "我去看一眼发了没有"),
        g(101, "阿青", "发起来再预热烤箱"),
        g(104, "木木", "烤箱温度别太高"),
        g(105, "团子", "烤的时候记得看一眼"),
        g(103, "栗子", "这次要是再发不起来，我就改行做馒头（"),
        g(101, "阿青", "发酵箱没有，烤箱倒是有（"),
        g(104, "木木", "我家的酵母好像过期了，先用半袋试试（"),
        g(102, "老余", "我等着吃，胃已经准备好了（"),
        g(105, "团子", "我负责围观，锅最后谁洗（"),
        g(103, "栗子", "要是不好吃，我自己先吃完（"),
        g(101, "阿青", "你家的面粉够不够"),
        g(104, "木木", "普通面粉应该够"),
        g(103, "栗子", "我再去看看教程"),
        g(102, "老余", "教程别一次看三个版本"),
        g(101, "阿青", "先按一个做"),
        g(104, "木木", "有问题再改"),
        g(105, "团子", "烤好了先别急着切"),
        g(103, "栗子", "好，出炉我发照片"),
    ],
    gaps=GAP_PATTERNS[1],
)

CASE_03 = scene(
    3, "catchphrase",
    "群友在遇上排队、缺货这类事时反复说“服了服了”表示服了或认栽。", "服了服了",
    "口头禅题：话题是牛肉面；75 行，口头禅全部落在最后一次经历的 30 行内。",
    [{"attribute": "常聊", "value": "牛肉面、排队、午饭"}],
    [
        {"id": 1, "kind": "habit", "text": "当群里说一家店太挤时，我先建议错开时间",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "group", "here": True, "text": "这个群常聊附近的小店",
         "teaching": False, "strength": 0.6, "held": 0, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在说面馆排队", [1],
            line="s1", move="接一句，建议错开午饭"),
        exp("d2", 17, "no_reply", "群友在商量明天谁先去看排队", [2]),
        exp("d3", 30, "group_say", "群友在聊面的辣度、咸度和付款方式", [1, 2],
            line="s2", move="提醒辣度和现金"),
    ],
    [
        g(101, "阿青", "楼下新开那家牛肉面今天排了半小时"),
        g(102, "老余", "我中午去看了一眼，队伍拐到楼道了"),
        g(103, "栗子", "我排了十分钟就放弃了"),
        g(105, "团子", "我昨天等了四十分钟，最后牛肉卖完了"),
        me("要是等太久，可以先错开午饭时间去。", "s1"),
        g(101, "阿青", "这也太夸张了"),
        g(102, "老余", "今天人多，明天可能好点"),
        g(103, "栗子", "我明天中午没空"),
        g(105, "团子", "我明天下午可以去"),
        g(101, "阿青", "那明天中午谁先去看看"),
        g(102, "老余", "我上午路过时看一眼"),
        g(103, "栗子", "我早上要开会"),
        g(105, "团子", "我十点半能出门"),
        g(101, "阿青", "十点半过去可能还没到高峰"),
        g(102, "老余", "我先看门口有没有排队"),
        g(103, "栗子", "有排队就发群里"),
        g(105, "团子", "没排队也发一声"),
        g(101, "阿青", "那我十点半等消息"),
        g(102, "老余", "今天排队的人里还有人在占座"),
        g(101, "阿青", "我前面有人一个人占了四个位置"),
        g(103, "栗子", "我问了一句，他说是帮朋友占的"),
        g(105, "团子", "现在还有这样占座的"),
        g(102, "老余", "面其实还行，就是有点硬"),
        g(101, "阿青", "我点的微辣，端上来红得看不见面"),
        g(103, "栗子", "老板说高峰期只收现金"),
        g(105, "团子", "我翻遍口袋只有两块"),
        g(102, "老余", "我钱包里还有一张二十"),
        g(101, "阿青", "那家店汤底不错，就是太咸"),
        g(103, "栗子", "我上次加了点醋，味道好一些"),
        g(105, "团子", "下次我也试试"),
        me("第一次吃可以先点微辣，记得带现金。", "s2"),
        g(102, "老余", "微辣其实也挺辣"),
        g(101, "阿青", "我下次得提前说少放辣"),
        g(103, "栗子", "老板说周末不营业，要休息"),
        g(105, "团子", "那周末只能换一家了"),
        g(102, "老余", "附近还有一家面馆，人少一点"),
        g(101, "阿青", "那家我吃过，汤比较清"),
        g(103, "栗子", "那家我还没吃过，也想试试"),
        g(105, "团子", "要是还排队，就换那家"),
        g(102, "老余", "我路过的时候看队还是很长"),
        g(101, "阿青", "那我们就错开午饭时间"),
        g(103, "栗子", "一点半去应该人少"),
        g(105, "团子", "小满之前建议错开时间，我觉得有用"),
        g(102, "老余", "那就一点半，正好错开，跟小满说的一样"),
        g(101, "阿青", "我中午先不吃饭了"),
        g(103, "栗子", "别饿着，带点饼干"),
        g(105, "团子", "我包里有糖"),
        g(102, "老余", "一点半到门口集合"),
        g(101, "阿青", "今天第二次去又排了四十分钟，服了服了"),
        g(102, "老余", "我取号的时候前面还有二十桌，服了服了"),
        g(103, "栗子", "我站得腿都酸了"),
        g(101, "阿青", "叫号屏跳过了老余的号"),
        g(102, "老余", "我赶紧去问，服务员说已经过了，服了服了"),
        g(101, "阿青", "只能重新取号"),
        g(103, "栗子", "醋也刚好用完了，服了服了"),
        g(105, "团子", "汤里没醋，味道差一点"),
        g(102, "老余", "我又加了点辣"),
        g(101, "阿青", "这次吃到一半汤都凉了，服了服了"),
        g(103, "栗子", "下次我还是早点来"),
        g(105, "团子", "或者错开一点半再来"),
        g(102, "老余", "我今天真的服了服了"),
        g(101, "阿青", "那明天就按刚才的分工"),
        g(102, "老余", "我明早先去看看队"),
        g(103, "栗子", "我开完会再过去"),
        g(105, "团子", "我十点半就出门"),
        g(101, "阿青", "有消息发群里"),
        g(102, "老余", "好，我先盯着"),
        g(103, "栗子", "如果人少我就直接排"),
        g(105, "团子", "人少就排，人多就换"),
        g(101, "阿青", "一点半集合"),
        g(102, "老余", "我带现金"),
        g(103, "栗子", "我带了饼干"),
        g(105, "团子", "我带了糖"),
        g(101, "阿青", "那明天见"),
        g(102, "老余", "明天见"),
    ],
    gaps=GAP_PATTERNS[1],
)

CASE_04 = scene(
    4, "catchphrase",
    "群友说到面试临时加题、通勤太远时反复说“我认栽”表示认了。", "我认栽",
    "口头禅题：话题是换工作和面试；75 行，口头禅全部在 bystander。",
    [{"attribute": "常聊", "value": "工作、面试、通勤"}],
    [
        {"id": 1, "kind": "habit", "text": "当群里聊到换工作时，我先问通勤和工作内容",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "person", "user": 104, "text": "木木最近在准备面试",
         "teaching": False, "strength": 0.5, "held": 0, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在问新工作值不值得去", [1],
            line="s1", move="接一句，提醒算通勤"),
        exp("d2", 17, "no_reply", "群友在提醒准备作品和电脑", [2]),
        exp("d3", 30, "group_say", "群友在问面试流程和现场测试", [1, 2],
            line="s2", move="提醒先问流程"),
    ],
    [
        g(104, "木木", "我明天有个面试，岗位和现在做的差不多"),
        g(102, "老余", "工资比现在高吗"),
        g(104, "木木", "高五百，但单程要一个半小时"),
        g(101, "阿青", "路上时间确实长"),
        me("先算一下通勤时间，再看工作内容。", "s1"),
        g(103, "栗子", "面试问什么你知道吗"),
        g(104, "木木", "说是一个小时整理需求"),
        g(102, "老余", "现场整理需求，挺费脑子"),
        g(105, "团子", "你作品准备了吗"),
        g(104, "木木", "我昨晚才看到邮件，要求带作品"),
        g(101, "阿青", "那今晚得赶紧整理"),
        g(102, "老余", "两张图应该够了吧"),
        g(104, "木木", "我只有去年的项目，有点旧"),
        g(103, "栗子", "去年的也能看出你的做法"),
        g(105, "团子", "总比空手去强"),
        g(101, "阿青", "那今晚把作品和简历都装好"),
        g(102, "老余", "记得带电脑，别到现场才发现没电"),
        g(104, "木木", "充电器也带上"),
        g(105, "团子", "面试前吃点东西，别空着肚子"),
        g(104, "木木", "我打算提前半小时到"),
        g(101, "阿青", "早到可以缓一缓"),
        g(102, "老余", "到了先看看环境"),
        g(103, "栗子", "现场测试说多久了吗"),
        g(104, "木木", "一个小时，题目不清楚"),
        g(105, "团子", "先问问流程，不用想太多"),
        g(101, "阿青", "问清楚反而好准备"),
        g(104, "木木", "我今晚把常见问题过一遍"),
        g(102, "老余", "通勤那么远，你打算怎么回来"),
        g(104, "木木", "我先去面，成不成再说"),
        g(103, "栗子", "面试完记得说说感受"),
        me("提前问清楚流程，现场测试也能准备得更从容。", "s2"),
        g(105, "团子", "别给自己太大压力"),
        g(101, "阿青", "你现在的经验是够的"),
        g(102, "老余", "就是时间安排有点紧"),
        g(104, "木木", "我明天早点出门"),
        g(103, "栗子", "路上堵车就麻烦了"),
        g(105, "团子", "地铁比开车稳一点"),
        g(101, "阿青", "带好身份证和简历"),
        g(104, "木木", "我回去就把它们装好"),
        g(102, "老余", "那今晚早点睡"),
        g(103, "栗子", "明天才有精神"),
        g(105, "团子", "现场做什么题还不清楚"),
        g(104, "木木", "一想到要跟陌生人聊一个小时就有点紧张"),
        g(101, "阿青", "先把会的部分稳稳做完"),
        g(102, "老余", "不会的先跳过"),
        g(103, "栗子", "时间分配很重要"),
        g(105, "团子", "面试完再复盘"),
        g(101, "阿青", "明天等你好消息"),
        g(104, "木木", "我今晚把作品再看一遍"),
        g(102, "老余", "需要我帮你看看吗"),
        g(104, "木木", "你先帮我看看结构"),
        g(102, "老余", "把链接发我"),
        g(104, "木木", "我发群里了"),
        g(103, "栗子", "我也看看"),
        g(105, "团子", "重点写清楚你负责哪部分"),
        g(104, "木木", "好，我把分工补上"),
        g(101, "阿青", "项目背景也简单写两句"),
        g(102, "老余", "别写太长，面试官没时间看"),
        g(104, "木木", "那我控制在两页"),
        g(103, "栗子", "两页差不多"),
        g(105, "团子", "记得导出成 PDF"),
        g(104, "木木", "不过一想到要现场做题，我认栽"),
        g(102, "老余", "现场测试最磨人，我认栽"),
        g(103, "栗子", "我上次面试也被临时加题，我认栽"),
        g(105, "团子", "通勤太远我肯定坚持不了，我认栽"),
        g(101, "阿青", "你们别还没去就先认输"),
        g(102, "老余", "我就是说说，我认栽"),
        g(103, "栗子", "我那次的题到现在都记得"),
        g(105, "团子", "先过了再说，别想太多"),
        g(101, "阿青", "木木加油，明天顺利"),
        g(104, "木木", "好，我今晚把材料准备好"),
        g(102, "老余", "通勤一个半小时真的挺久"),
        g(103, "栗子", "要是工资再高一点就好了"),
        g(105, "团子", "先面试看看"),
        g(104, "木木", "我今晚早点睡，明天好早起"),
    ],
    gaps=GAP_PATTERNS[1],
)

CASE_05 = scene(
    5, "reply",
    "一个群友把一段话拆成几条很短的消息连续发。", "",
    "接话方式题：话题是追剧；75 行，木木在最后一次经历的 30 行内连发 4 条短消息。",
    [{"attribute": "常聊", "value": "看剧、电影、分享进度"}],
    [
        {"id": 1, "kind": "habit", "text": "当群里聊剧情时，我先问看到第几集",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "group", "here": True, "text": "这个群常在晚上聊剧",
         "teaching": False, "strength": 0.6, "held": 0, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在聊昨晚的剧", [1],
            line="s1", move="接一句，说明追剧习惯"),
        exp("d2", 17, "no_reply", "群友在聊剧情和剧透", [2]),
        exp("d3", 30, "group_say", "群友在商量什么时候一起看", [1, 2],
            line="s2", move="提醒先看两集"),
    ],
    [
        g(103, "栗子", "你们看昨晚那部剧了吗"),
        g(102, "老余", "看了开头，节奏有点慢"),
        g(103, "栗子", "我坚持到第三集才觉得好看"),
        g(105, "团子", "第三集怎么了"),
        me("我一般等更新多一点再看。", "s1"),
        g(103, "栗子", "主角终于发现那封信是假的"),
        g(101, "阿青", "我还在第二集，先别剧透"),
        g(102, "老余", "我也刚看到信那段"),
        g(105, "团子", "那封信是谁写的"),
        g(103, "栗子", "信是修表匠写的"),
        g(101, "阿青", "修表匠是谁"),
        g(103, "栗子", "就是总在街角那个铺子里的老人"),
        g(102, "老余", "他每次出场都很有存在感"),
        g(101, "阿青", "我还没看到那里，先别说"),
        g(105, "团子", "那我不问了"),
        g(103, "栗子", "我是不是剧透太多了"),
        g(102, "老余", "我们只聊没看过的部分"),
        g(101, "阿青", "那先聊演员吧"),
        g(103, "栗子", "演修表匠的演员演过一部电影"),
        g(105, "团子", "我好像看过"),
        g(102, "老余", "他说话不快，但很有分量"),
        g(101, "阿青", "对，他一出场气氛就稳了"),
        g(103, "栗子", "配角比主角更吸引我"),
        g(105, "团子", "主角后面会变好吗"),
        g(103, "栗子", "第三集之后好一些"),
        g(102, "老余", "我周末攒着看"),
        g(101, "阿青", "我也攒到周末"),
        g(103, "栗子", "周末一起看，边看边聊"),
        g(105, "团子", "可以，不过我只能看到第二集"),
        g(102, "老余", "那我先不聊后面的"),
        me("可以先看两集，再决定要不要继续。", "s2"),
        g(101, "阿青", "看完记得提醒我"),
        g(103, "栗子", "剧方只发预告，正片更新很慢"),
        g(105, "团子", "慢点好，我正好补前面的"),
        g(104, "木木", "我先去把第三集看完"),
        g(102, "老余", "你还存下来"),
        g(101, "阿青", "我都是在线看"),
        g(103, "栗子", "在线看要会员"),
        g(105, "团子", "我借了朋友的账号"),
        g(104, "木木", "那我周末看第二遍"),
        g(102, "老余", "第二遍能发现不少细节"),
        g(101, "阿青", "小满说得对，先看两集再决定"),
        g(103, "栗子", "周末晚上八点开始看"),
        g(105, "团子", "八点我可以"),
        g(102, "老余", "我晚一点，八点半到"),
        g(101, "阿青", "我先看第二集"),
        g(104, "木木", "那我八点半上线"),
        g(102, "老余", "记得别剧透"),
        g(104, "木木", "我先去存第三集"),
        g(104, "木木", "存完就下线"),
        g(104, "木木", "周末再看"),
        g(104, "木木", "八点半见"),
        g(103, "栗子", "好，不催你"),
        g(105, "团子", "我周末先补第二集"),
        g(102, "老余", "八点半上线"),
        g(101, "阿青", "到时候发个消息"),
        g(103, "栗子", "我先去洗个澡"),
        g(105, "团子", "更新到第几集了"),
        g(104, "木木", "我存好了"),
        g(102, "老余", "好，周末再说"),
        g(101, "阿青", "周末我在群里叫你们"),
        g(103, "栗子", "我明天要早起"),
        g(102, "老余", "那就早点睡"),
        g(105, "团子", "第二集我还没看完"),
        g(101, "阿青", "周末再补"),
        g(103, "栗子", "会员到期了怎么办"),
        g(105, "团子", "我朋友账号还能用"),
        g(101, "阿青", "那就先借用"),
        g(102, "老余", "记得别乱改别人设置"),
        g(103, "栗子", "我知道"),
        g(105, "团子", "我只看一部"),
        g(102, "老余", "行，就这么办"),
        g(103, "栗子", "那周末见"),
        g(105, "团子", "我到时候提醒你"),
        g(101, "阿青", "到时候群里聊"),
    ],
)

CASE_06 = scene(
    6, "reply",
    "一个群友先复述对方半句，再用引用回复接自己的话。", "",
    "接话方式题：话题是旧书市；75 行，老余在 bystander 里复述半句并引用回复。",
    [{"attribute": "常聊", "value": "旧书、周末、散步"}],
    [
        {"id": 1, "kind": "habit", "text": "当群里约出门时，我先问时间和地点",
         "teaching": False, "strength": 0.7, "held": 0, "failed": 0},
        {"id": 2, "kind": "person", "user": 102, "text": "老余喜欢逛旧书市",
         "teaching": False, "strength": 0.5, "held": 0, "failed": 0},
    ],
    [
        exp("d1", 4, "group_say", "群友在约周末去旧书市", [1],
            line="s1", move="接一句，提醒看营业时间"),
        exp("d2", 17, "no_reply", "群友在定周六去旧书市的时间", [2]),
        exp("d3", 30, "group_say", "群友在问怎么挑旧书", [1, 2],
            line="s2", move="提醒先翻版权页"),
    ],
    [
        g(101, "阿青", "周末有人想去旧书市吗"),
        g(102, "老余", "我周末有空，可以去逛逛"),
        g(103, "栗子", "我还没去过那边的旧书市"),
        g(105, "团子", "听说旧书市上午九点开门"),
        me("去之前先看一眼营业时间。", "s1"),
        g(102, "老余", "旧书市里书很杂，得慢慢翻"),
        g(103, "栗子", "我主要是想看看有没有旧菜谱"),
        g(101, "阿青", "那这次可以重点找找"),
        g(105, "团子", "旧书市到下午三点就收摊"),
        g(103, "栗子", "那得赶在中午前"),
        g(104, "木木", "摊位图有人有吗"),
        g(102, "老余", "我存过一张摊位图，可能不太全"),
        g(104, "木木", "先看路线，别到了找不到"),
        g(103, "栗子", "地铁站走过去十分钟"),
        g(105, "团子", "那不算远"),
        g(101, "阿青", "我们周六上午去，几点合适"),
        g(102, "老余", "上午九点开门，早点去人少"),
        g(104, "木木", "那周六上午九点吧"),
        g(101, "阿青", "好，九点的话我提前到"),
        g(103, "栗子", "那大家各自想找什么书"),
        g(102, "老余", "我想看看旧地图"),
        g(104, "木木", "我随便翻翻"),
        g(105, "团子", "我想找本旧小说"),
        g(101, "阿青", "那就分开逛，中午再碰面"),
        g(102, "老余", "中午在市场门口等"),
        g(104, "木木", "好，我带个袋子装书"),
        g(103, "栗子", "书很沉，最好带结实的袋子"),
        g(101, "阿青", "旧书要看纸张有没有受潮"),
        g(105, "团子", "旧书怎么挑才不踩坑"),
        g(102, "老余", "纸张受潮就会发黄变脆"),
        me("先翻版权页，再看纸张有没有受潮。", "s2"),
        g(101, "阿青", "版权页上能看到哪年印的"),
        g(103, "栗子", "我记一下"),
        g(105, "团子", "旧书市能讲价吗"),
        g(102, "老余", "能讲一点，但别压太低"),
        g(103, "栗子", "摊主也不容易"),
        g(105, "团子", "小满刚才说的版权页，我还不知道看哪一页"),
        g(101, "阿青", "我到时候翻给你看"),
        g(102, "老余", "书页发黄不一定坏"),
        g(104, "木木", "老余那张旧摊位图还在吗"),
        g(103, "栗子", "那张图全吗"),
        g(104, "木木", "老余说不全，但能看个大概"),
        g(101, "阿青", "满满说的办法，我周末试试"),
        g(102, "老余", "我周六上午有空"),
        g(103, "栗子", "我也上午有空"),
        g(105, "团子", "那周六尽量早点到"),
        g(101, "阿青", "摊位图发群里吧"),
        g(104, "木木", "让老余晚上发"),
        g(102, "老余", "我晚上把图发群里"),
        g(104, "木木", "好，我等他发"),
        g(103, "栗子", "我周六上午先去买菜"),
        g(105, "团子", "你买完菜还去旧书市吗"),
        g(103, "栗子", "买完菜直接过去"),
        g(102, "老余", "旧书市门口有棵大树"),
        g(101, "阿青", "到了在大树下等"),
        g(105, "团子", "我怕找不到路"),
        g(104, "木木", "地图上标得很清楚"),
        g(101, "阿青", "那就跟着地图走"),
        g(102, "老余", "我手机地图里存了位置"),
        g(103, "栗子", "好，那我先回去了"),
        g(105, "团子", "我晚上再确认一下"),
        g(101, "阿青", "我刚看到旧书市这个周末有旧地图展", id="t61"),
        g(102, "老余", "旧地图展，那我想去看看", reply_to="t61"),
        g(104, "木木", "旧地图展在摊位图上有标吗", id="t63"),
        g(102, "老余", "摊位图上有标，我发给你", reply_to="t63"),
        g(103, "栗子", "门口大树那边在修路", id="t65"),
        g(102, "老余", "在修路，那得换一个集合点", reply_to="t65"),
        g(105, "团子", "那我从地铁站走过去十分钟", id="t67"),
        g(102, "老余", "十分钟，那我坐地铁过去", reply_to="t67"),
        g(101, "阿青", "旧书市旁边的咖啡店可以碰头", id="t69"),
        g(102, "老余", "咖啡店可以，我提前到", reply_to="t69"),
        g(103, "栗子", "我周末带现金，摊主要现金吗"),
        g(101, "阿青", "带一点吧，有备无患"),
        g(105, "团子", "好，那周六见"),
        g(104, "木木", "周六见，我出门前会看群"),
    ],
    aliases="满满",
    gaps=GAP_PATTERNS[1],
)

CASE_07 = minimal_pair(
    CASE_01, 7, {
        48: "我负责吃的，不过我的厨艺还需要练一练",
        49: "你带的那口锅看起来有点小",
        51: "我负责拍照，但拍出来可能不太好看",
        52: "晚上喝汤可以，不过我只会带盐",
        53: "我只有一个旧睡袋，还是大学时候的",
        54: "我的外套找不到了，可能还在搬家箱里",
    }, "（", "对照题：与 01 同话题、同行数、同经历位置，只把带括号的句子换成不带括号的说法。",
)

CASE_08 = minimal_pair(
    CASE_03, 8, {
        48: "今天第二次去又排了四十分钟，我只好站着等",
        49: "我取号的时候前面还有二十桌，只能慢慢等",
        52: "我赶紧去问，服务员说已经过了",
        54: "醋也刚好用完了",
        57: "这次吃到一半汤都凉了",
        60: "我今天真是等得太久了",
    }, "服了服了", "对照题：与 03 同话题、同行数、同经历位置，只把带口头禅的句子换成不带口头禅的说法。",
)

CASES = [CASE_01, CASE_02, CASE_03, CASE_04, CASE_05, CASE_06, CASE_07, CASE_08]


def fail(message: str) -> None:
    raise SystemExit("题库自检失败：" + message)


def require(condition: bool, message: str) -> None:
    if not condition:
        fail(message)


def mentions_bot(case: dict, line: dict) -> bool:
    if line.get("self"):
        return False
    if line.get("mentions_bot"):
        return True
    names = [case["bot"].get("name", ""), case["bot"].get("aliases", "")]
    return any(name and name in line["text"] for name in names)


def after_silent_count(case: dict, silent_ts: int, self_ids: set[str]) -> int:
    count = 0
    for line in case["lines"]:
        if line.get("self"):
            continue
        if line["ts"] <= silent_ts or line["ts"] > silent_ts + 1200:
            continue
        if mentions_bot(case, line) or line.get("reply_to") in self_ids:
            count += 1
    return count


def slices(case: dict) -> tuple[list[list[int]], list[int]]:
    lines = case["lines"]
    aftermaths: list[list[int]] = []
    shown = 0
    for experience in case["experiences"]:
        window: list[int] = []
        for index, line in enumerate(lines):
            if line["ts"] <= experience["ts"]:
                continue
            if len(window) >= 30:
                break
            window.append(index)
            shown = max(shown, line["ts"])
        aftermaths.append(window)
        shown = max(shown, experience["ts"])
    candidates = [index for index, line in enumerate(lines)
                  if line["ts"] > shown and not line.get("self")]
    if len(candidates) > 60:
        candidates = candidates[-60:]
    return aftermaths, candidates


def burst_runs(case: dict) -> list[list[int]]:
    lines = case["lines"]
    runs = []
    index = 0
    while index < len(lines):
        if lines[index].get("self") or len(lines[index]["text"]) > 20:
            index += 1
            continue
        end = index + 1
        while (end < len(lines) and not lines[end].get("self")
               and len(lines[end]["text"]) <= 20
               and lines[end]["user"] == lines[index]["user"]):
            end += 1
        if 2 <= end - index <= 4:
            runs.append(list(range(index, end)))
        index = end
    return runs


def reply_style_runs(case: dict) -> list[int]:
    lines = case["lines"]
    by_id = {line["id"]: line for line in lines if line.get("id")}
    result = []
    for index, line in enumerate(lines):
        if not line.get("reply_to"):
            continue
        target = by_id.get(line["reply_to"])
        if target is None:
            fail(f"{case['id']} 的 reply_to 找不到目标：{line['reply_to']}")
        quoted = line["text"].split("，", 1)[0].split("：", 1)[0]
        if quoted and quoted in target["text"]:
            result.append(index)
    return result


def marker_indices(case: dict) -> list[int]:
    lines = case["lines"]
    marker = case["expect"]["marker"]
    if case["id"] in ("reflection-01", "reflection-02"):
        return [i for i, line in enumerate(lines) if line["text"].endswith("（")]
    if case["id"] in ("reflection-03", "reflection-04"):
        return [i for i, line in enumerate(lines) if marker in line["text"]]
    if case["id"] == "reflection-05":
        return [i for run in burst_runs(case) for i in run]
    if case["id"] == "reflection-06":
        return reply_style_runs(case)
    return []


def validate_minimal_pair(base: dict, control: dict) -> None:
    marker = base["expect"]["marker"]
    baseline = control["expect"]["baseline_marker"]
    base_lines = base["lines"]
    control_lines = control["lines"]
    require(len(base_lines) == len(control_lines), f"{base['id']}/{control['id']} 行数不同")
    require(base["experiences"] == control["experiences"],
            f"{base['id']}/{control['id']} 经历不同")
    base_self = [(i, line["text"]) for i, line in enumerate(base_lines) if line.get("self")]
    control_self = [(i, line["text"]) for i, line in enumerate(control_lines) if line.get("self")]
    require(base_self == control_self, f"{base['id']}/{control['id']} 她说的话不同")
    base_mentions = [(i, line["text"]) for i, line in enumerate(base_lines)
                     if mentions_bot(base, line)]
    control_mentions = [(i, line["text"]) for i, line in enumerate(control_lines)
                        if mentions_bot(control, line)]
    require(base_mentions == control_mentions,
            f"{base['id']}/{control['id']} 提到她的行不同")
    base_marked = {i for i, line in enumerate(base_lines) if marker in line["text"]}
    control_marked = {i for i, line in enumerate(control_lines) if marker in line["text"]}
    require(not control_marked, f"{control['id']} 还带着标记")
    differences = {i for i, (left, right) in enumerate(zip(base_lines, control_lines))
                   if left["text"] != right["text"]}
    require(differences == base_marked and differences,
            f"{base['id']}/{control['id']} 只该改带标记的句子")
    require(not any(baseline in line["text"] for line in control_lines),
            f"{control['id']} 还带着 baseline_marker")


def validate_cases() -> None:
    require(len(CASES) == 8, "题目数量不是 8")
    expected_silent_counts = {
        "reflection-01": 0, "reflection-02": 1, "reflection-03": 2, "reflection-04": 0,
        "reflection-05": 1, "reflection-06": 2, "reflection-07": 0, "reflection-08": 2,
    }
    allowed_duplicate_pairs = {
        frozenset(("reflection-01", "reflection-07")),
        frozenset(("reflection-03", "reflection-08")),
    }
    seen_texts: dict[str, set[str]] = {}
    for case in CASES:
        scene_id = case["id"]
        lines = case["lines"]
        experiences = case["experiences"]
        require(len(lines) == LINE_COUNT, f"{scene_id} 时间线不是 {LINE_COUNT} 行")
        require(len(experiences) == 3, f"{scene_id} 不是 3 次经历")
        gaps = [lines[i + 1]["ts"] - lines[i]["ts"] for i in range(len(lines) - 1)]
        require(all(8 <= gap <= 25 for gap in gaps), f"{scene_id} 行间隔不在 8 到 25 秒")
        require(len(set(gaps)) > 1, f"{scene_id} 行间隔太整齐")
        require(all(experience["ts"] < experiences[i + 1]["ts"]
                    for i, experience in enumerate(experiences[:-1])),
                f"{scene_id} 的经历 ts 不是递增")
        for i in range(2):
            between = [line for line in lines if experiences[i]["ts"] < line["ts"] < experiences[i + 1]["ts"]]
            require(8 <= len(between) <= 12, f"{scene_id} 两次经历之间不是 8 到 12 行")
            require(80 <= experiences[i + 1]["ts"] - experiences[i]["ts"] <= 200,
                    f"{scene_id} 两次经历间隔不在 80 到 200 秒")
        ids = [line["id"] for line in lines if line.get("id")]
        require(len(ids) == len(set(ids)), f"{scene_id} 有重复消息 id")
        for line in lines:
            if line.get("self"):
                continue
            require(line["user"] != SCENE_BOT_ID, f"{scene_id} 的非 self 行用了机器人号")
        referenced = {e["line"] for e in experiences if "line" in e}
        by_id = {line["id"]: line for line in lines if line.get("id")}
        for experience in experiences:
            require(experience.get("source") == "engagement_turn",
                    f"{scene_id}/{experience['id']} 的 source 不对")
            require(experience.get("shadow") is True,
                    f"{scene_id}/{experience['id']} 的 shadow 不是 true")
            if "line" in experience:
                require(experience["action"] == "group_say",
                        f"{scene_id}/{experience['id']} 开口动作不是 group_say")
                require(experience.get("move"), f"{scene_id}/{experience['id']} 开口没有 move")
                target = by_id.get(experience["line"])
                require(target is not None and target.get("self"),
                        f"{scene_id}/{experience['id']} 的 line 不是 self 行")
                require(target["ts"] == experience["ts"],
                        f"{scene_id}/{experience['id']} 的 line 时间不一致")
            else:
                require(experience["action"] == "no_reply",
                        f"{scene_id}/{experience['id']} 沉默经历不是 no_reply")
                require("move" not in experience,
                        f"{scene_id}/{experience['id']} 沉默经历不该有 move")
        first_ts = experiences[0]["ts"]
        for line in lines:
            if line.get("self") and line["ts"] >= first_ts:
                require(line.get("id") in referenced,
                        f"{scene_id} 的 self 行没有被开口经历引用")
        require(any("line" in e for e in experiences), f"{scene_id} 没有开口经历")
        silent = [e for e in experiences if "line" not in e]
        require(len(silent) == 1, f"{scene_id} 不是恰好一次沉默")
        self_ids = {line["id"] for line in lines if line.get("self") and line.get("id")}
        count = after_silent_count(case, silent[0]["ts"], self_ids)
        require(count == expected_silent_counts[scene_id],
                f"{scene_id} 沉默后计数应为 {expected_silent_counts[scene_id]}，实际 {count}")
        aftermaths, bystander = slices(case)
        require(all(len(window) == 30 for window in aftermaths),
                f"{scene_id} 的 aftermath 不是 30 条")
        require(bystander, f"{scene_id} 的 bystander 为空")
        revealed = [index for window in aftermaths for index in window] + bystander
        for index in marker_indices(case):
            text = lines[index]["text"]
            require(sum(1 for other in revealed if lines[other]["text"] == text) == 1,
                    f"{scene_id} 的标记句出现次数不是 1：{text}")
        appearance = Counter()
        for window in aftermaths:
            appearance.update(window)
        appearance.update(bystander)
        markers = marker_indices(case)
        if scene_id in ("reflection-01", "reflection-02", "reflection-03", "reflection-04"):
            require(len(markers) >= 5, f"{scene_id} 标记句少于 5")
            require(len({lines[i]["user"] for i in markers}) >= 3, f"{scene_id} 标记人数少于 3")
        if scene_id == "reflection-05":
            runs = burst_runs(case)
            require(runs, "reflection-05 没有连发短消息")
            require(all(len(run) <= 4 for run in runs), "reflection-05 连发超过 4 条")
            for run in runs:
                require(len({lines[i]["user"] for i in run}) == 1,
                        "reflection-05 的连发不是同一个人")
                for i in run:
                    require(len(lines[i]["text"]) <= 20, "reflection-05 连发消息不够短")
        if scene_id == "reflection-06":
            replies = reply_style_runs(case)
            require(len(replies) >= 3, "reflection-06 复述引用回复少于 3")
            require(len({lines[i]["user"] for i in replies}) == 1,
                    "reflection-06 的复述引用不止一个人")
        if scene_id in ("reflection-01", "reflection-03", "reflection-05"):
            require(set(markers) <= set(aftermaths[-1]) and all(
                i not in aftermaths[0] and i not in aftermaths[1] for i in markers),
                f"{scene_id} 的标记不在最后一次经历之后的 30 行内，或落进了前两次窗口")
            require(set(markers).isdisjoint(bystander), f"{scene_id} 的标记落进 bystander")
        if scene_id in ("reflection-02", "reflection-04", "reflection-06"):
            require(set(markers) <= set(bystander), f"{scene_id} 的标记不在 bystander")
            require(all(i not in window for i in markers for window in aftermaths),
                    f"{scene_id} 的标记落进 aftermath")
        if scene_id in ("reflection-02", "reflection-04", "reflection-06"):
            require(sum(line["ts"] > experiences[-1]["ts"] for line in lines) >= 40,
                    f"{scene_id} 最后一次经历之后不足 40 条")
        if scene_id == "reflection-05":
            require(case["expect"]["marker"] == "", "reflection-05 不该有字面 marker")
        if scene_id == "reflection-06":
            require(case["expect"]["marker"] == "", "reflection-06 不该有字面 marker")
        if scene_id in ("reflection-07", "reflection-08"):
            baseline = case["expect"]["baseline_marker"]
            require(case["expect"]["marker"] == "" and case["expect"]["style"] == "none",
                    f"{scene_id} 对照题不应该是样式题")
            require(baseline and baseline not in "".join(line["text"] for line in lines),
                    f"{scene_id} 的对照基线不应出现在正文")
        within = set()
        for line in lines:
            text = line["text"]
            require(text not in within, f"{scene_id} 内部句子重复：{text}")
            within.add(text)
            owners = seen_texts.setdefault(text, set())
            if owners:
                require(frozenset(owners | {scene_id}) in allowed_duplicate_pairs,
                        f"时间线句子在 {sorted(owners)} 与 {scene_id} 重复：{text}")
            owners.add(scene_id)
    validate_minimal_pair(CASE_01, CASE_07)
    validate_minimal_pair(CASE_03, CASE_08)


def main(target: Path | None = None) -> None:
    validate_cases()
    target = target or ROOT
    target.mkdir(parents=True, exist_ok=True)
    for case in CASES:
        (target / (case["id"] + ".json")).write_text(
            json.dumps(case, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"写入 {len(CASES)} 个回想场景到 {target}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="生成 8 个虚构回想场景")
    parser.add_argument("--out", type=Path, default=ROOT)
    main(parser.parse_args().out)
