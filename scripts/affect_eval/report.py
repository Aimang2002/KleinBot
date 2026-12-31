#!/usr/bin/env python3
"""周报（WP1.4）：一条命令输出一页 Markdown。

把 style.py 的周表、outcomes.py 的接话信号、label.py 的人工标注拼到一起，并把她的
被引用回复率与群友的放在同一行比较。

时间范围：``--since`` / ``--until``（含起点、不含终点；``--until`` 只给日期时含那一天）。
不给就统计全部已有数据。范围对句式、接话信号、人工标注同时生效。

WP2 上线之后，传 ``--holdout-start``（那一天，YYYY-MM-DD）就会把同一批数字按对照组
（只带教导）与实验组（照常）分开列：接话信号、人工标注、句式各一份。分组算法与
``evallib.holdout_day`` 相同，按决策记录的时刻所属的（群，本地日期）重算，不往库里加字段。
"""

import argparse
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib
import style

SPOKE_LABELS = (("g", "接住"), ("a", "没人接"), ("b", "被怼或被纠正"), ("u", "看不出"))
SILENT_LABELS = (("y", "该说"), ("n", "不该说"), ("u", "看不出"))

# “有人接着说”与群友比时，两边各至少要这么多样本才给差值。
# 100 条时单是抽样误差就有约 ±10 个百分点，再少就分不清是差别还是运气
MIN_FOLLOW_SAMPLES = 100


def parse_until(text):
    """直到某时刻（不含）。只给日期时含那一天：取次日零点。"""
    if text is None:
        return None
    stripped = text.strip()
    if len(stripped) == 10 and stripped.count("-") == 2:
        return evallib.local_day_bounds(stripped)[1]
    return evallib.parse_time_argument(stripped)


def in_range(moment, since, until):
    if since is not None and moment < since:
        return False
    if until is not None and moment >= until:
        return False
    return True


def load_outcomes(eval_connection, since=None, until=None):
    rows = [{
        "decision_id": row["decision_id"],
        "group_hash": row["group_hash"],
        "ts": int(row["ts"]),
        "chars": int(row["chars"]),
        "quoted": row["quoted"],
        "called": row["called"],
        "window_msgs": row["window_msgs"],
        "complete": int(row["complete"]),
        "next_gap": row["next_gap"],
        "busy": row["busy"],
    } for row in eval_connection.execute(
        "SELECT decision_id, group_hash, ts, chars, quoted, called, window_msgs, complete,"
        " next_gap, busy FROM outcomes ORDER BY ts")]
    return [row for row in rows if in_range(row["ts"], since, until)]


def load_labels(eval_connection):
    return {(row["decision_id"], row["kind"]): row["label"] for row in
            eval_connection.execute("SELECT decision_id, kind, label FROM labels")}


def filter_labels(labels, meta, since, until):
    """标注没有自己的时刻：按它对应决策的时刻过滤。生产库里查不到这条决策的标注保留。"""
    if since is None and until is None:
        return labels
    kept = {}
    for key, label in labels.items():
        entry = meta.get(key[0])
        if entry is None or in_range(entry["ts"], since, until):
            kept[key] = label
    return kept


def load_baseline(eval_connection):
    return [{"n_msgs": int(row["n_msgs"]), "n_quoted": int(row["n_quoted"])}
            for row in eval_connection.execute(
                "SELECT n_msgs, n_quoted FROM human_baseline")]


def load_follow_baseline(eval_connection):
    """（群，busy 档）→ (轮数, 有人接着说的轮数)，各小时加在一起。"""
    return {(row["group_hash"], row["busy_band"]): (row["turns"], row["followed"])
            for row in eval_connection.execute(
                "SELECT group_hash, busy_band, SUM(n_turns) AS turns, SUM(n_followed) AS followed"
                " FROM follow_baseline GROUP BY group_hash, busy_band")}


def load_style_entries(connection, since=None, until=None):
    """她真正说出去的群聊发言，带上决策号（分组要按决策所在的群算）。

    周报的句式只看群聊：与 style.py 的默认范围一致，私聊会把比例稀释掉。
    """
    entries = [{
        "decision_id": row["decision_id"],
        "ts": int(row["created_at"]),
        "text": row["actual_text"],
    } for row in connection.execute(
        "SELECT e.created_at, e.actual_text, d.decision_id"
        " FROM affect_executions e JOIN affect_decisions d ON d.decision_id = e.decision_id"
        " WHERE e.actual_text <> '' AND e.status NOT IN ('skipped', 'failed')"
        " AND d.group_id <> 0"
        " ORDER BY e.created_at, e.execution_id") if row["actual_text"].strip()]
    return [entry for entry in entries if in_range(entry["ts"], since, until)]


def decision_meta(connection):
    """决策号 → 群号与决策时刻。分组按决策时刻算，标注也靠它落进哪一组。"""
    return {row["decision_id"]: {"group_id": int(row["group_id"]), "ts": int(row["created_at"])}
            for row in connection.execute(
                "SELECT decision_id, group_id, created_at FROM affect_decisions")}


def holdout_for(decision_id, meta, start_date):
    """None = 不分组（对照开始之前，或没有群）。True = 对照组（只带教导）。"""
    if not start_date or not decision_id:
        return None
    entry = meta.get(decision_id)
    if entry is None or not entry["group_id"]:
        return None
    date_text = evallib.local_date(entry["ts"])
    if date_text < start_date:
        return None
    return evallib.holdout_day(entry["group_id"], date_text)


def spoke_signal(rows):
    """她开口的经历。被引用回复率的分母只数“有消息编号可比”的行。"""
    settled = [row for row in rows if row["complete"] == 1 and row["chars"] > 0]
    known = [row for row in settled if row["quoted"] is not None]
    return {
        "n": len(settled),
        "quoted_known": len(known),
        "quoted": sum(1 for row in known if (row["quoted"] or 0) > 0),
        "called": sum(1 for row in settled if (row["called"] or 0) > 0),
        "windows": [row["window_msgs"] for row in settled if row["window_msgs"] is not None],
    }


def silent_signal(rows):
    settled = [row for row in rows if row["complete"] == 1 and row["chars"] == 0]
    return {
        "n": len(settled),
        "called": sum(1 for row in settled if (row["called"] or 0) > 0),
    }


def baseline_signal(rows):
    return {
        "n": sum(row["n_msgs"] for row in rows),
        "quoted": sum(row["n_quoted"] for row in rows),
        "buckets": len(rows),
    }


def follow_signal(rows, baseline):
    """她说完 2 分钟内有人开口的比例，与同群同档群友的预期。

    她的每一条都换成所在（群，busy 档）的群友比例再取平均，所以预期按她自己的分布加权。
    """
    spoken = [row for row in rows if row["complete"] == 1 and row["chars"] > 0]
    measured = [row for row in spoken if row["busy"] is not None]
    followed = 0
    expected = 0.0
    compared = 0
    used = set()
    for row in measured:
        key = (row["group_hash"], evallib.busy_band(row["busy"]))
        if key not in baseline:
            continue
        human_turns, human_followed = baseline[key]
        compared += 1
        expected += human_followed / human_turns
        used.add(key)
        if row["next_gap"] is not None and row["next_gap"] <= evallib.FOLLOW_SECONDS:
            followed += 1
    human_turns = sum(baseline[key][0] for key in used)
    return {
        "n": compared,
        "followed": followed,
        "expected": expected / compared if compared else None,
        "human_turns": human_turns,
        "no_baseline": len(measured) - compared,
        "unmeasured": len(spoken) - len(measured),
        "enough": min(compared, human_turns) >= MIN_FOLLOW_SAMPLES,
    }


def follow_difference_text(signal):
    if not signal["enough"]:
        return "样本不够"
    difference = signal["followed"] / signal["n"] - signal["expected"]
    return "{:+.1f} 个百分点".format(100.0 * difference)


def render_follow(signal):
    expected = "n/a" if signal["expected"] is None else "{:.1f}%".format(100.0 * signal["expected"])
    lines = ["| 说完 2 分钟内有群友开口 | 比例 | 样本 |", "| --- | ---: | ---: |",
             "| 她 | {} | {} 条 |".format(
                 evallib.ratio_text(signal["followed"], signal["n"]), signal["n"]),
             "| 预期（同群、同样热闹时的群友） | {} | {} 轮 |".format(
                 expected, signal["human_turns"]),
             "| 差 | {} | — |".format(follow_difference_text(signal)),
             ""]
    if signal["enough"]:
        lines.append("样本刚过 {} 时，单是抽样误差就有约 ±10 个百分点，差得比这小就当看不出差别。"
                     .format(MIN_FOLLOW_SAMPLES))
    else:
        lines.append("样本不够，不下结论：她的条数和群友的轮数都到 {} 才给差值。"
                     .format(MIN_FOLLOW_SAMPLES))
    lines.append("")
    if signal["no_baseline"]:
        lines.append("另有 {} 条找不到同群同档的群友基线，没有进比较。".format(signal["no_baseline"]))
        lines.append("")
    if signal["unmeasured"]:
        lines.append("另有 {} 条没算过（现场已经滚出缓冲，或窗口还没走完），没有进比较。"
                     .format(signal["unmeasured"]))
        lines.append("")
    lines.append("局限：这里只看有没有人开口，不等于在接她的话，所以单看她的比例没有意义，只看与预期的差。"
                 "预期按她开口前 2 分钟内群友发了几条（0、1–3、4 条以上）分档，"
                 "用库里全部的群友基线，不随 --since / --until 收窄。"
                 "群友说完要等“另一个群友”，她说完谁开口都算，能开口的人多一个，所以她天然略占便宜，"
                 "群里活跃的人越少越明显：差值略高于零不能当成她更受欢迎。")
    return lines


def render_signal(spoke, silent, baseline, incomplete):
    lines = ["| 信号 | 她 | 群友 |", "| --- | ---: | ---: |",
             "| 被引用回复率（之后 20 分钟里有人引用这一句） | {} | {} |".format(
                 evallib.ratio_text(spoke["quoted"], spoke["quoted_known"]),
                 evallib.ratio_text(baseline["quoted"], baseline["n"])),
             "| 被找率（之后 20 分钟里有人 @ 她或回复她的话） | {} | 程序数不出来 |".format(
                 evallib.ratio_text(spoke["called"], spoke["n"])),
             "| 之后 20 分钟的群消息数 p50 | {} | — |".format(
                 evallib.percentile(spoke["windows"], 0.5)
                 if spoke["windows"] else "n/a")]
    lines.append("")
    lines.append("开口 {} 条（窗口完整的）；她没开口的 {} 条，之后有人找她的 {}".format(
        spoke["n"], silent["n"], evallib.ratio_text(silent["called"], silent["n"])))
    lines.append("")
    missing = spoke["n"] - spoke["quoted_known"]
    if missing > 0:
        lines.append("另有 {} 条因为缺消息编号（投递回执未回），没有计入被引用回复率的分母。"
                     .format(missing))
        lines.append("")
    if incomplete:
        lines.append("另有 {} 条经历结算时现场已经滚出群缓冲（complete = 0），没有计入上面的分母。"
                     .format(incomplete))
        lines.append("")
    lines.append("口径：群友之间的“被叫名字”程序数不出来，所以这张表里她与群友可比的只有“被引用回复率”一项；"
                 "她的被找率不能拿去和群友比。群友基线覆盖 {} 个（群，小时）桶、{} 条消息。"
                 .format(baseline["buckets"], baseline["n"]))
    return lines


def render_weekly_signal(outcomes, follow_baseline):
    """接话信号按周：周、开口数、被引用回复率、被找率、有人开口与预期的差。"""
    grouped = {}
    for row in outcomes:
        if row["complete"] != 1 or row["chars"] == 0:
            continue
        key, monday = evallib.iso_week(row["ts"])
        bucket = grouped.setdefault(key, {"week": key, "monday": monday, "rows": []})
        bucket["rows"].append(row)
    lines = ["| 周（周一起） | 开口数 | 被引用回复率 | 被找率 | 2 分钟内有人开口，与预期的差 |",
             "| --- | ---: | ---: | ---: | ---: |"]
    for key in sorted(grouped):
        rows = grouped[key]["rows"]
        signal = spoke_signal(rows)
        follow = follow_signal(rows, follow_baseline)
        lines.append("| {}（{}） | {} | {} | {} | {}（{} 条） |".format(
            key, grouped[key]["monday"], signal["n"],
            evallib.ratio_text(signal["quoted"], signal["quoted_known"]),
            evallib.ratio_text(signal["called"], signal["n"]),
            follow_difference_text(follow), follow["n"]))
    if len(lines) == 2:
        lines.append("| —— | 0 | n/a | n/a | n/a |")
    lines.append("")
    lines.append("被引用回复率的分母只数有消息编号可比的经历，与上面那一节同口径。")
    return lines


def render_labels(labels, kind, options):
    rows = [(key, name) for key, name in options]
    counts = {key: 0 for key, _ in rows}
    for (decision_id, row_kind), label in labels.items():
        if row_kind == kind and label in counts:
            counts[label] += 1
    total = sum(counts.values())
    lines = ["| 标注 | 条数 | 占比 |", "| --- | ---: | ---: |"]
    for key, name in rows:
        lines.append("| {} | {} | {} |".format(
            name, counts[key], evallib.ratio_text(counts[key], total)))
    lines.append("| 合计 | {} | — |".format(total))
    return lines


def render_weekly(entries, events, title, heading_level="###"):
    return style.render_markdown(style.weekly_rows(entries, events), title, heading_level)


def build_report(args, now):
    since = getattr(args, "since", None)
    until = getattr(args, "until", None)

    production = evallib.open_readonly(args.db)
    try:
        evallib.require_tables(production, ("affect_decisions", "affect_executions"))
        entries = load_style_entries(production, since, until)
        meta = decision_meta(production)
    finally:
        production.close()

    eval_connection = evallib.open_eval(args.out)
    try:
        outcomes = load_outcomes(eval_connection, since, until)
        labels = filter_labels(load_labels(eval_connection), meta, since, until)
        baseline = baseline_signal(load_baseline(eval_connection))
        follow_baseline = load_follow_baseline(eval_connection)
    finally:
        eval_connection.close()

    events = style.load_events(args.events)
    incomplete = sum(1 for row in outcomes if row["complete"] == 0)
    spoke, silent = spoke_signal(outcomes), silent_signal(outcomes)

    lines = ["# affect 周报", ""]
    scope = []
    if since is not None:
        scope.append("{} 起".format(time.strftime("%Y-%m-%d %H:%M", time.localtime(since))))
    if until is not None:
        scope.append("{} 止（不含）".format(time.strftime("%Y-%m-%d %H:%M", time.localtime(until))))
    lines.append("生成时间：{}；数据截止：{}；范围：{}".format(
        time.strftime("%Y-%m-%d %H:%M", time.localtime(now)),
        time.strftime("%Y-%m-%d %H:%M", time.localtime(max([row["ts"] for row in outcomes], default=now))),
        "，".join(scope) if scope else "全部"))
    lines.append("")
    lines.append("## 1. 句式")
    lines.append("")
    lines.append(render_weekly(entries, events, "全部（按周）"))
    lines.append("")
    lines.append("## 2. 接话信号")
    lines.append("")
    lines.extend(render_signal(spoke, silent, baseline, incomplete))
    lines.append("")
    lines.append("### 有没有人接着说（不依赖引用）")
    lines.append("")
    lines.extend(render_follow(follow_signal(outcomes, follow_baseline)))
    lines.append("")
    lines.append("### 按周")
    lines.append("")
    lines.extend(render_weekly_signal(outcomes, follow_baseline))
    lines.append("")
    lines.append("## 3. 人工标注")
    lines.append("")
    lines.append("### 她开口的那些")
    lines.append("")
    lines.extend(render_labels(labels, "spoke", SPOKE_LABELS))
    lines.append("")
    lines.append("### 她没开口的那些（每天抽 5 个）")
    lines.append("")
    lines.extend(render_labels(labels, "silent", SILENT_LABELS))
    lines.append("")

    if args.holdout_start:
        lines.append("## 4. 对照组与实验组（{} 起）".format(args.holdout_start))
        lines.append("")
        lines.append("分组按（群，本地日期）算：哈希为奇数是对照组（只带教导），偶数照常；"
                     "日期取决策记录的时刻。对照开始之前的决策不进任何一组。")
        lines.append("")
        split_outcomes = {True: [], False: []}
        split_entries = {True: [], False: []}
        split_labels = {True: {}, False: {}}
        for row in outcomes:
            holdout = holdout_for(row["decision_id"], meta, args.holdout_start)
            if holdout is not None:
                split_outcomes[holdout].append(row)
        for entry in entries:
            holdout = holdout_for(entry["decision_id"], meta, args.holdout_start)
            if holdout is not None:
                split_entries[holdout].append(entry)
        for key, label in labels.items():
            holdout = holdout_for(key[0], meta, args.holdout_start)
            if holdout is not None:
                split_labels[holdout][key] = label
        for holdout, name in ((False, "实验组（照常）"), (True, "对照组（只带教导）")):
            rows = split_outcomes[holdout]
            lines.append("### " + name)
            lines.append("")
            lines.extend(render_signal(spoke_signal(rows), silent_signal(rows), baseline,
                                       sum(1 for row in rows if row["complete"] == 0)))
            lines.append("")
            lines.append("**人工标注**")
            lines.append("")
            lines.append("她开口的那些：")
            lines.append("")
            lines.extend(render_labels(split_labels[holdout], "spoke", SPOKE_LABELS))
            lines.append("")
            lines.append("她没开口的那些（每天抽 5 个）：")
            lines.append("")
            lines.extend(render_labels(split_labels[holdout], "silent", SILENT_LABELS))
            lines.append("")
            lines.append(render_weekly(split_entries[holdout], events, "句式", "####"))
            lines.append("")
    else:
        lines.append("## 4. 对照组与实验组")
        lines.append("")
        lines.append("还没开始分组（WP2 之后用 --holdout-start 传入上线那天）。")
        lines.append("")

    lines.append("## 5. 口径与局限")
    lines.append("")
    lines.append("- 每句之后看 20 分钟；现场滚出群缓冲（24 小时、每群 300 条）的经历记 complete = 0，不计入分母。")
    lines.append("- 缺消息编号（投递回执未回）的经历，被引用回复率的分母里不算它。")
    lines.append("- 人工标注只有部署者一个人的判断，样本小；每组两三百句只能看出大差别。")
    lines.append("- 她与群友能比的是“被引用回复率”和“2 分钟内有人开口”（后者只看差）；“被叫名字”只对她数得出来。")
    lines.append("- 所有数都是只读算出来的，脚本不写生产库；派生数据只在 eval.sqlite 里。")
    return "\n".join(lines) + "\n"


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="affect 周报：句式、接话信号与人工标注拼成一页 Markdown（只读两个库）")
    parser.add_argument("--db", required=True, help="生产库路径，只读打开")
    parser.add_argument("--out", required=True, help="eval.sqlite 路径（outcomes.py / label.py 写的那个）")
    parser.add_argument("--events", help="事件清单 JSON（日期 + 一句说明）")
    parser.add_argument("--holdout-start", help="对照组从哪天开始（YYYY-MM-DD）；不传就不分组")
    parser.add_argument("--since", help="只看这个时间之后（ISO 日期/时间或 unix 秒，含起点）")
    parser.add_argument("--until", help="只看到这个时间之前（不含终点；只给日期时含那一天）")
    parser.add_argument("--md", help="另存一份 Markdown 到这个路径")
    parser.add_argument("--now", type=int, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)

    args.since = evallib.parse_time_argument(args.since)
    args.until = parse_until(args.until)
    now = args.now if args.now is not None else int(time.time())
    text = build_report(args, now)
    print(text)
    if args.md:
        with open(args.md, "w", encoding="utf-8") as handle:
            handle.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
