#!/usr/bin/env python3
"""滚动题：把生产库里还留着的真实群聊，导成回放用的场景文件（WP3）。

固定题库（tools/replay/scenes）是编的，只能回答“机制上有没有差别”。这里出的题来自真实现场：
她每一次真的轮到要不要开口的时刻（engagement_turn 的决定），连同那一刻之前的群聊原文、
线上的人格与事实、当前生效的认识、这个群的群卡、在场的人的人物卡。

数据边界（部署者同意后才跑）：
- 生产库只读打开；
- 场景文件含聊天原文，只能写到仓库外（--out-dir 在仓库里会被拒绝），目录 0700、文件 0600；
- 群号、QQ 号不进场景：群固定成回放的虚构群，人按出场顺序换成 1001、1002…，正文里出现的这些号一并替换；
- 终端只打印个数，不打印原文；
- 评完把 --out-dir 整个删掉，只留分数。群聊原料线上只留 24 小时，这里不替它多留。

只用标准库。
"""

import argparse
import json
import os
import stat
import sys
import time

import evallib

PRODUCTION_TABLES = ("group_messages", "affect_decisions", "affect_executions",
                     "affect_knowledge", "affect_knowledge_history", "memory_current_facts")

# 与 tools/replay/ReplayDump.h 的固定虚构身份保持一致
SCENE_BOT = 2000001
SCENE_MANAGER = 2000002
FIRST_SCENE_USER = 1001
UNKNOWN_SCENE_USER = 1999
# 不在这一题现场、但正文里可能被提到的群友：号也要换掉
FIRST_ABSENT_USER = 1501
# end_clock 的上限：轮次不能跨到第二天（导出的日期是固定的一天），与 ReplayDump.cpp 一致
MAX_END_CLOCK = 86400 - 120
AUTHORS = ("reflection", "teaching", "consolidation")
CARD_PREFIX = "card."


def read_text(path):
    if not path or not os.path.isfile(path):
        return ""
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def load_bot(config_path):
    with open(config_path, encoding="utf-8") as handle:
        bot = json.load(handle).get("bot", {})
    aliases = bot.get("aliases")
    return {"id": int(bot.get("id") or 0), "manager": int(bot.get("manager_id") or 0),
            "name": bot.get("name") or "Klein", "aliases": aliases if isinstance(aliases, str) else ""}


def inside_repository(path):
    """--out-dir 往上找得到 .git，就是在某个仓库里。"""
    current = os.path.realpath(path)
    while True:
        if os.path.exists(os.path.join(current, ".git")):
            return True
        parent = os.path.dirname(current)
        if parent == current:
            return False
        current = parent


def load_messages(connection, group_id):
    return [dict(row) for row in connection.execute(
        "SELECT seq, user_id, nickname, text, ts, mentions_bot, is_self, message_id, reply_to_message_id"
        " FROM group_messages WHERE group_id = ? ORDER BY seq", (group_id,))]


def turn_moments(connection, since=0):
    return [dict(row) for row in connection.execute(
        "SELECT d.decision_id, d.created_at, d.group_id, d.trigger_message_id,"
        " COALESCE(e.status, '') AS status, COALESCE(e.actual_text, '') AS actual_text"
        " FROM affect_decisions d LEFT JOIN affect_executions e ON e.decision_id = d.decision_id"
        " WHERE d.source = 'engagement_turn' AND d.group_id <> 0 AND d.created_at > ?"
        " ORDER BY d.created_at, d.decision_id", (int(since),))]


def window_before(messages, moment, max_lines, max_span):
    """那一刻之前她看得到的群聊。决定是轮次结束后才记的，所以她这一轮自己说出的那句要拿掉。"""
    cut = None
    trigger = moment["trigger_message_id"]
    if trigger:
        for message in messages:
            if message["message_id"] == trigger:
                cut = message["seq"]
    chosen = []
    for message in messages:
        if cut is not None:
            if message["seq"] > cut:
                break
        elif message["ts"] > moment["created_at"]:
            break
        chosen.append(message)
    while chosen and chosen[-1]["is_self"] and moment["actual_text"] \
            and chosen[-1]["text"] == moment["actual_text"] \
            and abs(chosen[-1]["ts"] - moment["created_at"]) <= 180:
        chosen.pop()
    if not chosen:
        return []
    earliest = chosen[-1]["ts"] - max_span
    return [message for message in chosen if message["ts"] >= earliest][-max_lines:]


def current_author(connection, knowledge_id):
    """当前起作用的作者：最近一次由回想、教导或整理写下的那一版（衰减与回滚不算作者）。"""
    for row in connection.execute(
            "SELECT origin FROM affect_knowledge_history WHERE knowledge_id = ? ORDER BY version DESC, id DESC",
            (knowledge_id,)):
        if row["origin"] in AUTHORS:
            return row["origin"]
    return "reflection"


def knowledge_for(connection, group_id, scene_users):
    """线上这一刻取用范围内的认识：全局的、挂在这个群上的、挂在在场的人身上的。取哪几条仍由真实装配决定。"""
    items = []
    for row in connection.execute(
            "SELECT id, kind, scope_group, scope_user, text, strength FROM affect_knowledge"
            " WHERE status = 'active' ORDER BY id"):
        kind, scope_group, scope_user = row["kind"], int(row["scope_group"]), int(row["scope_user"])
        if scope_group not in (0, group_id):
            continue
        if kind == "group" and scope_group != group_id:
            continue
        if kind == "person" and scope_user not in scene_users:
            continue
        if kind not in ("habit", "group", "person"):
            continue
        item = {"text": row["text"], "kind": kind, "strength": float(row["strength"]),
                "teaching": current_author(connection, row["id"]) == "teaching",
                "here": scope_group != 0}
        if kind == "person":
            item["user"] = scene_users[scope_user]
        items.append(item)
    return items


def card_slots(connection, owner, subject):
    return [(row["predicate"], row["value_text"]) for row in connection.execute(
        "SELECT predicate, value_text FROM memory_current_facts"
        " WHERE user_id = ? AND subject_key = ? AND active = 1 AND substr(predicate, 1, ?) = ?"
        " ORDER BY predicate", (owner, subject, len(CARD_PREFIX), CARD_PREFIX))
        if row["value_text"]]


def scrub(text, replacements):
    for real, fake in replacements:
        text = text.replace(real, fake)
    return text


def build_scene(connection, scene_id, group_id, lines, moment, bot, soul, facts, group_users=()):
    scene_users = {}
    for line in lines:
        user = int(line["user_id"])
        if line["is_self"] or user in scene_users:
            continue
        if user == 0:
            scene_users[user] = UNKNOWN_SCENE_USER
        elif bot["manager"] and user == bot["manager"]:
            scene_users[user] = SCENE_MANAGER
        else:
            scene_users[user] = FIRST_SCENE_USER + sum(
                1 for value in scene_users.values() if FIRST_SCENE_USER <= value < UNKNOWN_SCENE_USER)
    # 长的号先换，免得短号是长号的一截
    replacements = sorted(
        [(str(real), str(fake)) for real, fake in scene_users.items() if real] +
        [(str(real), str(FIRST_ABSENT_USER + index)) for index, real in enumerate(
            user for user in sorted(group_users) if user and user not in scene_users and user != bot["id"])] +
        ([(str(bot["id"]), str(SCENE_BOT))] if bot["id"] else []) +
        [(str(group_id), "10001")], key=lambda pair: -len(pair[0]))

    seq_ids = {line["message_id"] for line in lines if line["message_id"]}
    first_ts = lines[0]["ts"]
    scene_lines = []
    nicknames = {}
    for line in lines:
        entry = {"text": scrub(line["text"] or "", replacements), "ts": int(line["ts"] - first_ts)}
        if not entry["text"]:
            continue
        if line["is_self"]:
            entry["self"] = True
        else:
            entry["user"] = scene_users[int(line["user_id"])]
            entry["nickname"] = scrub(line["nickname"] or "", replacements) or "群友"
            entry["mentions_bot"] = bool(line["mentions_bot"])
            nicknames[entry["user"]] = entry["nickname"]
        if line["message_id"]:
            entry["id"] = "m{}".format(line["seq"])
        if line["reply_to_message_id"] in seq_ids:
            entry["reply_to"] = "m{}".format(next(
                other["seq"] for other in lines if other["message_id"] == line["reply_to_message_id"]))
        elif line["reply_to_message_id"]:
            entry["reply_to"] = "older"  # 被回复的那句不在这一题的现场里：她看到的是“回复了一条更早的消息”
        scene_lines.append(entry)
    if not any(not entry.get("self") for entry in scene_lines):
        return None

    last = scene_lines[-1]
    trigger = "address" if not last.get("self") and last.get("mentions_bot") else "lull"
    moment_local = time.localtime(lines[-1]["ts"])
    end_clock = min(moment_local.tm_hour * 3600 + moment_local.tm_min * 60 + moment_local.tm_sec, MAX_END_CLOCK)

    people = []
    for real, fake in scene_users.items():
        slots = card_slots(connection, real, "user:self") if real else []
        people.append({"user": fake, "nickname": nicknames.get(fake, ""),
                       "slots": [{"predicate": predicate, "value": scrub(value, replacements)}
                                 for predicate, value in slots]})
    group_card = [{"attribute": predicate[len(CARD_PREFIX):], "value": scrub(value, replacements)}
                  for predicate, value in card_slots(connection, 0, "group:{}".format(group_id))]
    knowledge = knowledge_for(connection, group_id, scene_users)
    for item in knowledge:
        item["text"] = scrub(item["text"], replacements)

    return {
        "id": scene_id,
        # 真实现场没有“标准答案”：这里记的是线上当时她开没开口
        "expect": "speak" if moment["status"] == "sent" else "silent",
        "trigger": trigger,
        "end_clock": end_clock,
        "bot": {"name": bot["name"], "aliases": bot["aliases"]},
        "soul": soul,
        "facts": facts,
        "group_card": group_card,
        "people": people,
        "knowledge": knowledge,
        "lines": scene_lines,
    }


def export(connection, out_dir, bot, soul, facts, max_lines=60, max_span=3 * 3600, limit=0, prefix="real", since=0):
    os.makedirs(out_dir, mode=0o700, exist_ok=True)
    os.chmod(out_dir, stat.S_IRWXU)
    messages_by_group = {}
    seen = set()
    written = []
    skipped = 0
    for moment in turn_moments(connection, since):
        group_id = int(moment["group_id"])
        if group_id not in messages_by_group:
            messages_by_group[group_id] = load_messages(connection, group_id)
        lines = window_before(messages_by_group[group_id], moment, max_lines, max_span)
        key = (group_id, lines[-1]["seq"]) if lines else None
        if key is None or key in seen:
            skipped += 1  # 原料已过 24 小时，或与上一题是同一个现场
            continue
        seen.add(key)
        scene_id = "{}-{:03d}".format(prefix, len(written) + 1)
        group_users = {int(message["user_id"]) for message in messages_by_group[group_id]}
        scene = build_scene(connection, scene_id, group_id, lines, moment, bot, soul, facts, group_users)
        if scene is None:
            skipped += 1
            continue
        path = os.path.join(out_dir, scene_id + ".json")
        descriptor = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(descriptor, "w", encoding="utf-8") as handle:
            json.dump(scene, handle, ensure_ascii=False, indent=1)
        written.append(scene)
        if limit and len(written) >= limit:
            break
    return written, skipped


def main(argv=None):
    parser = argparse.ArgumentParser(description="把真实群聊导成回放场景（放仓库外，评完即删）")
    parser.add_argument("--db", required=True, help="生产库（只读打开）")
    parser.add_argument("--config", required=True, help="运行配置，只读其中 bot 一段")
    parser.add_argument("--soul", required=True, help="线上的人格文件")
    parser.add_argument("--facts", default="", help="线上的事实文件（可没有）")
    parser.add_argument("--out-dir", required=True, help="场景写到哪（必须在仓库外）")
    parser.add_argument("--max-lines", type=int, default=60)
    parser.add_argument("--max-span", type=int, default=3 * 3600, help="每题最多往回看多少秒")
    parser.add_argument("--limit", type=int, default=0, help="最多出几题，0 为不限")
    parser.add_argument("--since", type=int, default=0, help="只出这个时刻（Unix 秒）之后的决定：每天攒时免得重复出题")
    parser.add_argument("--prefix", default="real", help="题号前缀；每天攒时带上日期，免得撞号")
    args = parser.parse_args(argv)

    out_dir = os.path.abspath(os.path.expanduser(args.out_dir))
    if inside_repository(out_dir):
        raise SystemExit("--out-dir 在仓库里：场景含聊天原文，只能放仓库外")
    soul = read_text(args.soul)
    if not soul.strip():
        raise SystemExit("人格文件读不到或是空的：" + args.soul)
    connection = evallib.open_readonly(args.db)
    try:
        evallib.require_tables(connection, PRODUCTION_TABLES)
        written, skipped = export(connection, out_dir, load_bot(args.config), soul, read_text(args.facts),
                                  args.max_lines, args.max_span, args.limit, args.prefix, args.since)
    finally:
        connection.close()
    spoke = sum(1 for scene in written if scene["expect"] == "speak")
    print("导出 {} 题（线上当时开口 {}、沉默 {}），跳过 {} 个时刻；评完请删掉 {}".format(
        len(written), spoke, len(written) - spoke, skipped, out_dir))
    return 0


if __name__ == "__main__":
    sys.exit(main())
