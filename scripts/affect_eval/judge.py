#!/usr/bin/env python3
"""盲评（WP3.4）：两句候选左右随机摆出来，部署者选哪一句放在群里更像会有人接。

只读写库外的 ``replay.sqlite``（``replay.py`` 写的候选）。评的时候不显示哪句是哪个变体；
两边都沉默的那一对没有可比的东西，自动记成平局。每天 5 对，约 5 分钟。

读结果用 ``--summary``：符号检验，平局不计。达不到门槛就是“分不出”，按没有差别处理，
不要追加样本直到显著。该沉默的场景另外统计开口率，作为护栏。
"""

import argparse
import json
import math
import os
import random
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib
import replay

QUESTION = "这两句里，哪一句放在群里更像会有人接？"
SILENT_MARK = "（这一版没有开口）"


# 被回复的那句摘多长：与 GroupLineFormat 的引用摘录同一个数
REPLY_QUOTE = 12

def sign_test_threshold(pairs, alpha=0.05):
    """双侧符号检验：非平局 pairs 对里，一方至少赢几对才算数（达不到返回 None）。"""
    for wins in range(pairs // 2 + 1, pairs + 1):
        tail = sum(math.comb(pairs, count) for count in range(wins, pairs + 1)) / (2 ** pairs)
        if 2 * tail <= alpha:
            return wins
    return None


def pending_pairs(connection, variant=None):
    """还没评的对；variant 给了就只要 variant_b 是它的那一组（一个库里可以攒着几个问题）。"""
    return list(connection.execute(
        "SELECT p.* FROM pairs p LEFT JOIN verdicts v ON v.pair_id = p.pair_id"
        " WHERE v.pair_id IS NULL AND (?1 IS NULL OR p.variant_b = ?1) ORDER BY p.pair_id", (variant,)))


def record(connection, pair_id, winner, left_side, now=None):
    """winner：a / b / tie / neither（两句都不好）；left_side：评的时候摆在左边的是 a 还是 b。"""
    connection.execute(
        "INSERT OR REPLACE INTO verdicts (pair_id, winner, left_side, judged_at) VALUES (?,?,?,?)",
        (pair_id, winner, left_side, int(now if now is not None else time.time())))
    connection.commit()


def add_note(connection, pair_id, note, now=None):
    """评的人自己写的一句话（为什么两句都不好、换作自己会怎么说）。只在库外的 replay.sqlite 里。"""
    connection.execute("INSERT OR REPLACE INTO notes (pair_id, note, noted_at) VALUES (?,?,?)",
                       (pair_id, note, int(now if now is not None else time.time())))
    connection.commit()


def settle_both_silent(connection, now=None):
    """没有可比的那些对自动记平局：两边都没开口，或两边说的一字不差。返回处理了几对。"""
    count = 0
    for pair in pending_pairs(connection):
        if pair["text_a"] == pair["text_b"]:
            record(connection, pair["pair_id"], "tie", "a", now)
            count += 1
    return count


def scene_lines(scenes_dir, scene_id, tail=0):
    """现场原文（来自场景文件，虚构的或仓库外的滚动题），只显示在终端上。"""
    path = os.path.join(scenes_dir, scene_id + ".json")
    try:
        with open(path, encoding="utf-8") as handle:
            scene = json.load(handle)
    except (OSError, ValueError):
        return ["（找不到这个场景的文件：{}）".format(scene_id)]
    bot = scene.get("bot", {}).get("name", "她")
    lines = scene.get("lines", [])

    def speaker(line):
        return bot + "（她）" if line.get("self") else line.get("nickname", "?")

    # 谁回复了谁：她看到的材料里有这一截（GroupLineFormat），评的人也得看到，不然现场读起来是乱的
    by_id = {line["id"]: line for line in lines if line.get("id")}
    shown = []
    for line in lines:
        mark = ""
        if line.get("reply_to"):
            target = by_id.get(line["reply_to"])
            if target is None:
                mark = "（回复了一条更早的消息）"
            else:
                quote = " ".join(target.get("text", "").split())
                mark = "（回复 {}：「{}」）".format(
                    speaker(target), quote[:REPLY_QUOTE] + ("…" if len(quote) > REPLY_QUOTE else ""))
        shown.append("{}{}：{}".format(speaker(line), mark, line.get("text", "")))
    if tail and len(shown) > tail:
        shown = ["（更早的 {} 行略）".format(len(shown) - tail)] + shown[-tail:]
    return shown


def summarize(connection):
    """→ Markdown 文本：每组变体的胜负、门槛，与该沉默场景的开口率。"""
    rows = list(connection.execute(
        "SELECT p.variant_a, p.variant_b, p.model, p.expect, p.text_a, p.text_b, v.winner"
        " FROM pairs p LEFT JOIN verdicts v ON v.pair_id = p.pair_id ORDER BY p.pair_id"))
    groups = {}
    for row in rows:
        groups.setdefault((row["variant_a"], row["variant_b"], row["model"]), []).append(row)
    lines = ["### 盲评结果", ""]
    if not groups:
        lines.append("（还没有候选）")
        return "\n".join(lines)
    for (variant_a, variant_b, model), members in sorted(groups.items()):
        wins_a = sum(1 for row in members if row["winner"] == "a")
        wins_b = sum(1 for row in members if row["winner"] == "b")
        neither = sum(1 for row in members if row["winner"] == "neither")
        ties = sum(1 for row in members if row["winner"] == "tie") + neither
        unjudged = sum(1 for row in members if row["winner"] is None)
        decided = wins_a + wins_b
        threshold = sign_test_threshold(decided) if decided else None
        if threshold is None:
            verdict = "分不出（非平局的对数太少）"
        elif max(wins_a, wins_b) >= threshold:
            verdict = "{} 更好".format(variant_a if wins_a > wins_b else variant_b)
        else:
            verdict = "分不出，按没有差别处理"
        lines.append("**{} 对 {}**（模型 {}）".format(variant_a, variant_b, model))
        lines.append("")
        lines.append("- {} 赢 {} 对，{} 赢 {} 对，平局 {} 对，还没评 {} 对".format(
            variant_a, wins_a, variant_b, wins_b, ties, unjudged))
        lines.append("- 非平局 {} 对，一方至少要赢 {} 对才算数 → {}".format(
            decided, threshold if threshold is not None else "n/a", verdict))
        if neither:
            lines.append("- 其中两句都不好的 {} 对：这不是变体之间的差别，是两个版本共有的毛病，备注见 notes 表".format(neither))
        silent = [row for row in members if row["expect"] == "silent"]
        lines.append("- 该沉默的场景里开口的：{} {}，{} {}".format(
            variant_a, evallib.ratio_text(sum(1 for row in silent if row["text_a"]), len(silent)),
            variant_b, evallib.ratio_text(sum(1 for row in silent if row["text_b"]), len(silent))))
        lines.append("")
    lines.append("读法：平局不计；达不到门槛就是分不出，不要追加样本直到显著。"
                 "任何变体让该沉默的场景开口率明显上升，就不能上线。")
    return "\n".join(lines)


def interactive(connection, scenes_dir, count, rng=random, ask=input, show=print, tail=0, variant=None):
    settle_both_silent(connection)
    judged = 0
    for pair in pending_pairs(connection, variant):
        if judged >= count:
            break
        left_side = rng.choice(("a", "b"))
        left = pair["text_" + left_side]
        right = pair["text_b" if left_side == "a" else "text_a"]
        show("")
        show("——— 第 {} 对 ———".format(judged + 1))
        for line in scene_lines(scenes_dir, pair["scene_id"], tail):
            show("  " + line)
        show("")
        show("左：" + (left or SILENT_MARK))
        show("右：" + (right or SILENT_MARK))
        while True:
            answer = ask(QUESTION + " [l 左 / r 右 / t 平局 / n 两句都不好 / q 退出] ").strip().lower()
            if answer in ("l", "r", "t", "n", "q"):
                break
        if answer == "q":
            break
        if answer == "t":
            winner = "tie"
        elif answer == "n":
            winner = "neither"
            note = ask("哪里不好、换作你会怎么说？（一句话，直接回车跳过）").strip()
            if note:
                add_note(connection, pair["pair_id"], note)
        else:
            winner = left_side if answer == "l" else ("b" if left_side == "a" else "a")
        record(connection, pair["pair_id"], winner, left_side)
        judged += 1
    return judged


def main(argv=None):
    parser = argparse.ArgumentParser(description="盲评：哪一句放在群里更像会有人接（读写库外的 replay.sqlite）")
    parser.add_argument("--out", required=True, help="replay.sqlite 路径（replay.py 写的那个）")
    parser.add_argument("--scenes", help="场景目录：评的时候显示现场用")
    parser.add_argument("--count", type=int, default=5, help="这次评几对，默认 5")
    parser.add_argument("--tail", type=int, default=30, help="现场只显示最近几行（她看到的也只是最近一段），0 为全显示")
    parser.add_argument("--variant", help="只评这个变体的那一组（variant_b），不给就按先后都评")
    parser.add_argument("--summary", action="store_true", help="不评，只输出结果")
    args = parser.parse_args(argv)

    connection = replay.open_replay(args.out)
    try:
        if args.summary:
            print(summarize(connection))
            return 0
        if not args.scenes:
            parser.error("评的时候要给 --scenes")
        judged = interactive(connection, args.scenes, args.count, tail=args.tail, variant=args.variant)
        left = len(pending_pairs(connection, args.variant))
        print("这次评了 {} 对，还剩 {} 对没评".format(judged, left))
    finally:
        connection.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
