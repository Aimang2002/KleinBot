#!/usr/bin/env python3
"""每天 5 到 10 分钟的人工标注（WP1.3）：部署者是唯一说了算的裁判。

终端交互，不走机器人。列出当天她开口的每一句（连同之前之后各 10 条群聊现场），
再随机抽 5 个她没有开口的时刻。现场只显示在屏幕上：不落盘、不进 eval.sqlite、
不进任何日志；``labels`` 表里只有决策编号与一个字母。

按键
----
开口（kind = spoke）：``g`` 接住 / ``a`` 没人接 / ``b`` 被怼或被纠正 / ``u`` 看不出
沉默（kind = silent）：``y`` 该说 / ``n`` 不该说 / ``u`` 看不出

回车跳过（已有标签则保留），``q`` 退出。超过 24 小时的现场已经滚出群缓冲，跳过并计数。
"""

import argparse
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib

PRODUCTION_TABLES = ("affect_decisions", "affect_executions", "group_messages")
SPEAK_KEYS = ("g", "a", "b", "u")
SILENT_KEYS = ("y", "n", "u")
CONTEXT_MESSAGES = 10
DEFAULT_SILENT_SAMPLE = 5
SPEAK_EXCLUDED_STATUS = ("skipped", "failed")

KEY_HELP_SPOKE = "g=接住  a=没人接  b=被怼或被纠正  u=看不出  回车跳过  q=退出"
KEY_HELP_SILENT = "y=该说  n=不该说  u=看不出  回车跳过  q=退出"


def load_messages(connection, group_id):
    return [{
        "seq": int(row["seq"]),
        "ts": int(row["ts"]),
        "nickname": row["nickname"] or "",
        "text": row["text"] or "",
        "is_self": int(row["is_self"]),
        "message_id": row["message_id"] or "",
    } for row in connection.execute(
        "SELECT seq, ts, nickname, text, is_self, message_id FROM group_messages"
        " WHERE group_id = ? ORDER BY seq", (group_id,))]


def spoken_items(connection, day_start, day_end):
    """当天她真正说出口的话。"""
    items = []
    for row in connection.execute(
            "SELECT d.decision_id, d.group_id, e.execution_id, e.created_at,"
            " e.actual_text, e.outbound_message_id"
            " FROM affect_executions e JOIN affect_decisions d ON d.decision_id = e.decision_id"
            " WHERE d.group_id <> 0 AND e.actual_text <> ''"
            " AND e.status NOT IN ('skipped', 'failed')"
            " AND e.created_at >= ? AND e.created_at < ?"
            " ORDER BY e.created_at, e.execution_id", (day_start, day_end)):
        items.append({
            "decision_id": row["decision_id"],
            "execution_id": row["execution_id"],
            "group_id": int(row["group_id"]),
            "ts": int(row["created_at"]),
            "text": row["actual_text"],
            "outbound_ids": {part for part in (row["outbound_message_id"] or "").split(",") if part},
        })
    return items


def silent_items(connection, day_start, day_end):
    """当天她没有开口的决策（同一个决策有多条执行时，只要有一条说出口就不算沉默）。"""
    spoken = set()
    for row in connection.execute(
            "SELECT d.decision_id FROM affect_executions e"
            " JOIN affect_decisions d ON d.decision_id = e.decision_id"
            " WHERE d.group_id <> 0 AND e.actual_text <> ''"
            " AND e.status NOT IN ('skipped', 'failed')"
            " AND d.created_at >= ? AND d.created_at < ?", (day_start, day_end)):
        spoken.add(row["decision_id"])
    items = []
    for row in connection.execute(
            "SELECT decision_id, group_id, created_at FROM affect_decisions"
            " WHERE group_id <> 0 AND created_at >= ? AND created_at < ?"
            " ORDER BY created_at, decision_id", (day_start, day_end)):
        if row["decision_id"] in spoken:
            continue
        items.append({
            "decision_id": row["decision_id"],
            "group_id": int(row["group_id"]),
            "ts": int(row["created_at"]),
        })
    return items


def focus_index(messages, outbound_ids):
    """她这一句在缓冲里的位置；不在（已滚出 24 小时）返回 None。"""
    found = None
    for index, message in enumerate(messages):
        if message["is_self"] and message["message_id"] in outbound_ids:
            found = index
    return found


def index_at_time(messages, moment):
    for index, message in enumerate(messages):
        if message["ts"] >= moment:
            return index
    return len(messages)


def slice_context(messages, index, before=CONTEXT_MESSAGES, after=CONTEXT_MESSAGES):
    start = max(0, index - before)
    end = min(len(messages), index + after + 1)
    return list(range(start, end))


def clock(timestamp):
    return time.strftime("%m-%d %H:%M", time.localtime(timestamp))


def show_context(messages, indexes, index):
    for position in indexes:
        message = messages[position]
        marker = ">>" if position == index else "  "
        who = "你" if message["is_self"] else (message["nickname"] or "群友")
        text = message["text"].replace("\n", " ⏎ ")
        print("  {} [{}] {}：{}".format(marker, clock(message["ts"]), who, text))


def ask(prompt, allowed):
    while True:
        try:
            answer = input(prompt).strip().lower()
        except EOFError:
            return "q"
        if not answer:
            return ""
        if answer in allowed or answer == "q":
            return answer
        print("  只认这些键：" + "、".join(allowed) + "，回车跳过，q 退出")


def record_label(eval_connection, decision_id, kind, label, now):
    eval_connection.execute(
        "INSERT OR REPLACE INTO labels (decision_id, kind, label, labeled_at) VALUES (?,?,?,?)",
        (decision_id, kind, label, now))


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="每日人工标注：她是接住了、没人接，还是被怼（只读生产库，写库外 eval.sqlite）")
    parser.add_argument("--db", required=True, help="生产库路径，只读打开")
    parser.add_argument("--out", required=True, help="eval.sqlite 路径（放仓库外）")
    parser.add_argument("--day", help="标哪一天，YYYY-MM-DD；默认今天（本地时区）")
    parser.add_argument("--silent", type=int, default=DEFAULT_SILENT_SAMPLE,
                        help="沉默抽样几条，默认 5")
    args = parser.parse_args(argv)

    now = int(time.time())
    day_text = args.day or evallib.local_date(now)
    day_start, day_end = evallib.local_day_bounds(day_text)
    production = evallib.open_readonly(args.db)
    try:
        evallib.require_tables(production, PRODUCTION_TABLES)
        spoken = spoken_items(production, day_start, day_end)
        silent = silent_items(production, day_start, day_end)
        sampled = random.Random(day_text).sample(
            silent, min(args.silent, len(silent))) if args.silent > 0 else []
        eval_connection = evallib.open_eval(args.out)
        try:
            salt = evallib.ensure_salt(eval_connection)
            existing = {(row["decision_id"], row["kind"]): row["label"] for row in
                        eval_connection.execute("SELECT decision_id, kind, label FROM labels")}
            labeled = skipped = stale = 0
            print("== {}（本地）==".format(day_text))
            print("开口 {} 条，没开口 {} 条（抽 {} 条）。现场只显示在这里，不落盘。"
                  .format(len(spoken), len(silent), len(sampled)))

            for number, item in enumerate(spoken, 1):
                messages = load_messages(production, item["group_id"])
                index = focus_index(messages, item["outbound_ids"])
                if index is None:
                    stale += 1
                    print("\n[开口 {}/{}] {} 群 {}：现场已不在（超过 24 小时），跳过"
                          .format(number, len(spoken), clock(item["ts"]),
                                  evallib.group_hash(salt, item["group_id"])[:8]))
                    continue
                current = existing.get((item["decision_id"], "spoke"))
                print("\n[开口 {}/{}] {} 群 {}{}".format(
                    number, len(spoken), clock(item["ts"]),
                    evallib.group_hash(salt, item["group_id"])[:8],
                    "（已标：{}，回车保留）".format(current) if current else ""))
                print("  她说：{}".format(item["text"]))
                show_context(messages, slice_context(messages, index), index)
                answer = ask("  标：" + KEY_HELP_SPOKE + " > ", SPEAK_KEYS)
                if answer == "q":
                    break
                if not answer:
                    skipped += 1
                    continue
                record_label(eval_connection, item["decision_id"], "spoke", answer, now)
                labeled += 1

            for number, item in enumerate(sampled, 1):
                messages = load_messages(production, item["group_id"])
                if not messages or messages[0]["ts"] > item["ts"]:
                    stale += 1
                    print("\n[沉默 {}/{}] {} 群 {}：现场已不在（超过 24 小时），跳过"
                          .format(number, len(sampled), clock(item["ts"]),
                                  evallib.group_hash(salt, item["group_id"])[:8]))
                    continue
                index = index_at_time(messages, item["ts"])
                current = existing.get((item["decision_id"], "silent"))
                print("\n[沉默 {}/{}] {} 群 {}{}".format(
                    number, len(sampled), clock(item["ts"]),
                    evallib.group_hash(salt, item["group_id"])[:8],
                    "（已标：{}，回车保留）".format(current) if current else ""))
                print("  她当时没有开口。")
                show_context(messages, slice_context(messages, index), index)
                answer = ask("  标：" + KEY_HELP_SILENT + " > ", SILENT_KEYS)
                if answer == "q":
                    break
                if not answer:
                    skipped += 1
                    continue
                record_label(eval_connection, item["decision_id"], "silent", answer, now)
                labeled += 1

            eval_connection.commit()
        finally:
            eval_connection.close()
    finally:
        production.close()

    print("\n本次标了 {} 条，跳过 {} 条，现场过期 {} 条。".format(labeled, skipped, stale))
    return 0


if __name__ == "__main__":
    sys.exit(main())
