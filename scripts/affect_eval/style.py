#!/usr/bin/env python3
"""句式指标（WP1.2）：她每周说出去的话长什么样。

只读 ``affect_executions.actual_text``（她自己的话），按周出一张表，可以回算到有数据的最早一周。
与回想模型无关：同一份数据、同一条命令，重跑得到的数一样。

范围默认只算群里的发言（``--scope group``）：句式收敛这个问题、12-05 的对照数字与之后
“一句点评式”的目标都是群聊口径。私聊的应答长度和语境都不同，混在一起会把比例稀释掉；
要算全部或只看私聊用 ``--scope all`` / ``--scope private``。

“一句点评式”的判定规则（改规则要同时改这里、README.md 与 tests/affect_eval_style_test.py）：

1. 去掉首尾空白后只有一行（不含换行）；
2. 恰好一个逗号（``，`` 或 ``,``）；
3. 不超过 40 个码点；
4. 不含问号（``？`` 或 ``?``）；
5. 把结尾连续的句末标点（``。！？~～…``）整段剥掉后，剩下的正文里不得再出现句末标点；
   整句只有标点不算。
"""

import argparse
import gzip
import json
import os
import sys
from collections import deque

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib

SENTENCE_END = "。！？~～…"
COMMA = "，,"
QUESTION = "？?"
OPENER_CHARS = 2
OPENER_TOP = 5
NGRAM = 4
PRIOR_SENTENCES = 50
ONE_LINER_MAX_CHARS = 40
GZIP_SAMPLE_CHARS = 1500  # 每周固定取这么多个码点来压，周与周才可比


def one_liner(text):
    """“一句话、中间一个逗号、把对方说的带个转折再说一遍”这一类句式。"""
    line = text.strip()
    if not line:
        return False
    if "\n" in line or "\r" in line:
        return False
    if any(char in line for char in QUESTION):
        return False
    if sum(1 for char in line if char in COMMA) != 1:
        return False
    if len(line) > ONE_LINER_MAX_CHARS:
        return False
    body = line.rstrip(SENTENCE_END)  # 结尾连续的一串（…… ~~ 之类）算一处，整段剥掉
    if not body:
        return False
    if any(char in body for char in SENTENCE_END):
        return False
    return True


def is_question(text):
    return any(char in text for char in QUESTION)


def four_grams(text):
    line = text.strip()
    return {line[index:index + NGRAM] for index in range(0, len(line) - NGRAM + 1)}


def ngram_repeat_series(entries):
    """每句：它的 4 字片段里，有多少在她之前 50 句里出现过（按片段算）。返回与 entries 等长的列表。

    没有 4 字片段的句子（不足 4 个字）返回 None，不计入平均，但仍算进“之前 50 句”。
    """
    history = deque()
    series = []
    for entry in entries:
        grams = four_grams(entry["text"])
        if not grams:
            series.append(None)
        else:
            seen = set()
            for earlier in history:
                seen |= earlier
            series.append(sum(1 for gram in grams if gram in seen) / len(grams))
        history.append(grams)
        if len(history) > PRIOR_SENTENCES:
            history.popleft()
    return series


def gzip_ratio(texts):
    """固定取前 GZIP_SAMPLE_CHARS 个码点，压缩后 ÷ 压缩前（UTF-8 字节）。越低越重复。

    不能把一周的话全部拿来压：压缩率随样本长度变化，同一种风格 10 句约 0.46、640 句约 0.18，
    句数多的周会显得更重复，周与周就不可比。固定长度取样后不足的周返回 None（n/a），不硬算。
    """
    joined = "\n".join(texts)
    if len(joined) < GZIP_SAMPLE_CHARS:
        return None
    sample = joined[:GZIP_SAMPLE_CHARS]
    raw = sample.encode("utf-8")
    if not raw:
        return None
    return len(gzip.compress(raw, 9)) / len(raw)


def opener_top(texts):
    """开头两个字出现最多的 5 种，返回 ([(字, 条数)], 合计占比所用的总数)。"""
    counter = {}
    total = 0
    for text in texts:
        line = text.strip()
        if len(line) < OPENER_CHARS:
            continue
        token = line[:OPENER_CHARS]
        counter[token] = counter.get(token, 0) + 1
        total += 1
    ordered = sorted(counter.items(), key=lambda item: (-item[1], item[0]))
    return ordered[:OPENER_TOP], total


def week_metrics(texts, ngram_values):
    """一周的指标。texts 是该周的全部话，ngram_values 是这些句子各自的 4 字重复率。"""
    lengths = [len(text.strip()) for text in texts]
    repeats = [value for value in ngram_values if value is not None]
    top, opener_total = opener_top(texts)
    metrics = {
        "n": len(texts),
        "chars_p10": evallib.percentile(lengths, 0.1),
        "chars_p50": evallib.percentile(lengths, 0.5),
        "chars_p90": evallib.percentile(lengths, 0.9),
        "one_liner": (sum(one_liner(text) for text in texts) / len(texts)) if texts else None,
        "opener_top": top,
        "opener_total": opener_total,
        "gzip_ratio": gzip_ratio(texts),
        "ngram_repeat": (sum(repeats) / len(repeats)) if repeats else None,
        "question": (sum(is_question(text) for text in texts) / len(texts)) if texts else None,
    }
    return metrics


def weekly_rows(entries, events=None):
    """entries: [{"ts": unix, "text": str}]，按时间升序。→ 每周一行。"""
    ordered = sorted(entries, key=lambda entry: entry["ts"])
    repeats = ngram_repeat_series(ordered)
    grouped = {}
    for index, entry in enumerate(ordered):
        key, monday = evallib.iso_week(entry["ts"])
        bucket = grouped.setdefault(key, {"week": key, "monday": monday,
                                          "texts": [], "ngram": []})
        bucket["texts"].append(entry["text"])
        bucket["ngram"].append(repeats[index])
    event_weeks = event_notes_by_week(events or [])
    rows = []
    for key in sorted(grouped):
        bucket = grouped[key]
        row = week_metrics(bucket["texts"], bucket["ngram"])
        row["week"] = key
        row["monday"] = bucket["monday"]
        row["events"] = event_weeks.get(key, [])
        rows.append(row)
    return rows


def event_notes_by_week(events):
    """events: [{"date": "YYYY-MM-DD", "note": "..."}] → 周键 → 说明列表。"""
    result = {}
    for event in events:
        day_start, _ = evallib.local_day_bounds(event.get("date", ""))
        key, _ = evallib.iso_week(day_start + 12 * 3600)
        note = str(event.get("note", "")).strip()
        if note:
            result.setdefault(key, []).append(note)
    return result


def format_percent(value):
    return "n/a" if value is None else "{:.1f}%".format(100.0 * value)


def format_number(value):
    return "n/a" if value is None else "{:.2f}".format(value)


def render_markdown(rows, title="她的句式（按周）", heading_level="###"):
    lines = [heading_level + " " + title, ""]
    if not rows:
        lines.append("（还没有她说出去的话）")
        return "\n".join(lines)
    lines.append("| 周（周一起） | n | 字数 p10/p50/p90 | 一句点评式 | 开头前二 top5 | gzip 比 | 4 字重复 | 含问号 | 事件 |")
    lines.append("| --- | ---: | ---: | ---: | --- | ---: | ---: | ---: | --- |")
    for row in rows:
        top = "、".join("「{}」{}".format(token, count) for token, count in row["opener_top"])
        if top:
            covered = sum(count for _, count in row["opener_top"])
            top += "（合计 {}）".format(evallib.ratio_text(covered, row["opener_total"]))
        else:
            top = "n/a"
        events = "；".join(row["events"]) if row["events"] else ""
        lines.append("| {}（{}） | {} | {} / {} / {} | {} | {} | {} | {} | {} | {} |".format(
            row["week"], row["monday"], row["n"],
            row["chars_p10"] if row["chars_p10"] is not None else "n/a",
            row["chars_p50"] if row["chars_p50"] is not None else "n/a",
            row["chars_p90"] if row["chars_p90"] is not None else "n/a",
            format_percent(row["one_liner"]), top,
            format_number(row["gzip_ratio"]), format_percent(row["ngram_repeat"]),
            format_percent(row["question"]), events))
    lines.append("")
    lines.append("口径：n 是她这周说出去的句数；一句点评式、含问号的占比以 n 为分母；"
                 "4 字重复是每句 4 字片段里有多少在她之前 50 句出现过，取平均；"
                 "gzip 比是固定取这一周前 1500 个码点压缩后 ÷ 压缩前（越低越重复；不足 1500 个码点的周不计算）。")
    return "\n".join(lines)


def load_entries(connection, since=None, scope="group"):
    """她真正说出去的话（与 outcomes.py 的 spokenExecution 同口径），按 scope 收范围。"""
    sql = ("SELECT e.created_at, e.actual_text, d.group_id"
           " FROM affect_executions e JOIN affect_decisions d ON d.decision_id = e.decision_id"
           " WHERE e.actual_text <> '' AND e.status NOT IN ('skipped', 'failed')")
    params = []
    if since is not None:
        sql += " AND e.created_at >= ?"
        params.append(since)
    sql += " ORDER BY e.created_at, e.execution_id"
    entries = [{"ts": int(row["created_at"]), "text": row["actual_text"],
                "group_id": int(row["group_id"])}
               for row in connection.execute(sql, params) if row["actual_text"].strip()]
    if scope == "private":
        return [entry for entry in entries if not entry["group_id"]]
    if scope == "all":
        return entries
    return [entry for entry in entries if entry["group_id"]]


def load_events(path):
    if not path:
        return []
    try:
        with open(path, encoding="utf-8") as handle:
            value = json.load(handle)
    except (OSError, ValueError) as error:
        raise SystemExit("--events 读不了：{}".format(error))
    if not isinstance(value, list):
        raise SystemExit("--events 要一个数组：[{\"date\": \"YYYY-MM-DD\", \"note\": \"...\"}]")
    return value


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="句式指标：她每周说出去的话长什么样（只读生产库，不写任何库）")
    parser.add_argument("--db", required=True, help="生产库路径，只读打开")
    parser.add_argument("--events", help="事件清单 JSON（日期 + 一句说明），标在对应的周旁边")
    parser.add_argument("--since", help="只看这个时间之后（ISO 日期/时间或 unix 秒）")
    parser.add_argument("--scope", choices=("group", "all", "private"), default="group",
                        help="统计范围：group 只管群聊（默认），all 全部，private 只管私聊")
    args = parser.parse_args(argv)

    since = evallib.parse_time_argument(args.since)
    connection = evallib.open_readonly(args.db)
    try:
        entries = load_entries(connection, since, args.scope)
    finally:
        connection.close()
    rows = weekly_rows(entries, load_events(args.events))
    print(render_markdown(rows))
    print()
    print("范围：{}".format({"group": "群聊（默认）", "all": "全部（群聊 + 私聊）",
                            "private": "私聊"}[args.scope]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
