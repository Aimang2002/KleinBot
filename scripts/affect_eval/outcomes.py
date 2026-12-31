#!/usr/bin/env python3
"""接话信号（WP1.1）：她那句话之后，有没有人冲着她来。

为什么要每 15 分钟跑：``group_messages`` 每群只留最近 300 条、24 小时内的，活跃的群不到一小时就
滚掉，晚了现场就没了。
对本脚本的口径有异议时改这里，并同步 README.md 与 tests/affect_eval_outcomes_test.py。

口径
----
- 她的一个动作是一条经历：``affect_executions`` 里 status 不是 skipped / failed 且
  ``actual_text`` 非空的那一条（与 Perception/ReflectionService.cpp 的 spokenExecution 一致）。
- 窗口：她这句的 ``created_at`` 之后 20 分钟，``t < ts <= t + 1200``。
- ``quoted``：窗口里有群友的 ``reply_to_message_id`` 命中她这一句的 ``outbound_message_id``。
  分段投递时后者是逗号分隔的多段，任意一段命中都算。这一句还没有消息编号
  （投递回执未回）时无法比对，``quoted`` 记 NULL，不当成 0。
- ``called``：窗口里有群友 ``mentions_bot``，或 ``reply_to_message_id`` 命中她任意一句
  （``is_self = 1``）的 ``message_id``。
- ``window_msgs``：窗口里非她的消息数（当时群里有多热闹）。
- 沉默（她没有说出口的那次）：``quoted`` 留空，只算 ``called``。
- 窗口完整性：该群 ``group_messages`` 里最早一条的时间戳不晚于这次经历的时刻，才算现场还在；
  不在则 ``complete = 0``，各计数留空（不填 0，免得把缺失当成“没人接”）。
- 群友基线：同群、同一本地小时内群友（非她）的消息，之后 20 分钟里被别人（不同的人）
  引用回复的比例；自己引用自己的不算。
  群友之间的“被叫名字”程序数不出来，所以与她可比的只有“被引用回复率”一项；
  ``called`` 只对她有，不拿去和群友比。

有没有人接着说（不依赖引用）
----------------------------
``quoted`` 与 ``called`` 数不到“不引用、不叫名字，直接接着聊”。这里只看她说完之后有没有人
开口，再与群友说完之后的情形比。它不等于在接她的话，所以只有与基线的差有意义。

- 一轮发言：同一个人连着发、中间没有别人插话、相邻间隔不超过 60 秒的几条。她和群友用同一个
  函数切轮（``split_turns``）、同一个函数量（``measure_turn``）。
- 她这一句：取最后一段（``outbound_message_id`` 在缓冲里找得到的最靠后一条）所在的那一轮；
  一段都找不到时，拿 ``created_at`` 当作只有一条的一轮。
- ``next_gap``：这一轮最后一条之后，到下一条别的群友消息隔了几秒；20 分钟内没有则为空。
- ``busy``：这一轮第一条之前 2 分钟内，别的群友发了几条。
- “别的群友”不含说话人自己，也不含她。
- ``busy`` 非空而 ``next_gap`` 为空：算过，20 分钟内没人说话。两列都空：没算——沉默的那次、
  现场不在（``complete = 0``）、开口前 2 分钟已经滚出缓冲，或者最后一段之后还没满 20 分钟
  （下次运行会补上）。
- 基线 ``follow_baseline``：按（群，这一轮最后一条所在的本地小时，busy 档）记轮数，以及之后
  2 分钟内有别的群友开口的轮数。每一轮说完满 2 分钟就记一次、累加，不要求整小时都在缓冲里；
  每个群算到哪一刻记在 ``meta`` 的 ``follow_cutoff:<群哈希>``，下次从那里接着算，不会重复。
  开口前 2 分钟不全的轮跳过，被缓冲截掉开头的那一轮也因此不算。
"""

import argparse
import bisect
import collections
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib

PRODUCTION_TABLES = ("affect_decisions", "affect_executions", "group_messages")

# 与 ReflectionService::spokenExecution 一致：这才是“说出去了”
SPEAK_EXCLUDED_STATUS = ("skipped", "failed")

# 同一个人连着发，间隔不超过这么久算同一轮
TURN_GAP_SECONDS = 60

# 她在切轮时的说话人标识；群友用 user_id
SELF = "self"

# 一轮发言。records[:first] 是这一轮之前的消息，records[after:] 是之后的
Turn = collections.namedtuple("Turn", "speaker start end first after")


def speaker_of(record):
    return SELF if record["is_self"] else record["user_id"]


def split_turns(records):
    """把按时间排好的消息切成一轮一轮的发言。"""
    turns = []
    for index, record in enumerate(records):
        speaker, ts = speaker_of(record), record["ts"]
        last = turns[-1] if turns else None
        if last and last.speaker == speaker and ts - last.end <= TURN_GAP_SECONDS:
            turns[-1] = last._replace(end=ts, after=index + 1)
        else:
            turns.append(Turn(speaker, ts, ts, index, index + 1))
    return turns


class GroupBuffer:
    """一个群 24 小时缓冲的只读视图。只取算指标要的列，不读正文与昵称。"""

    def __init__(self, records):
        self.records = sorted(records, key=lambda item: item["ts"])
        self.timestamps = [item["ts"] for item in self.records]
        self.self_message_ids = {
            item["message_id"] for item in self.records
            if item["is_self"] and item["message_id"]}
        self.turns = split_turns(self.records)

    def earliest(self):
        return self.timestamps[0] if self.timestamps else None

    def window(self, start, end):
        """(start, end] 内的消息。"""
        low = bisect.bisect_right(self.timestamps, start)
        high = bisect.bisect_right(self.timestamps, end)
        return self.records[low:high]


def load_buffers(connection):
    """按群读入 24 小时缓冲。正文与昵称不进内存；user_id 只用来分清是不是同一个人。"""
    grouped = {}
    for row in connection.execute(
            "SELECT group_id, user_id, ts, mentions_bot, is_self, message_id, reply_to_message_id"
            " FROM group_messages ORDER BY group_id, seq"):
        grouped.setdefault(int(row["group_id"]), []).append({
            "user_id": int(row["user_id"]),
            "ts": int(row["ts"]),
            "mentions_bot": int(row["mentions_bot"]),
            "is_self": int(row["is_self"]),
            "message_id": row["message_id"] or "",
            "reply_to_message_id": row["reply_to_message_id"] or "",
        })
    return {group: GroupBuffer(records) for group, records in grouped.items()}


def load_experiences(connection):
    """按决策归组：一个决策是一次经历。只有群里的决策算（私聊没有群缓冲）。"""
    grouped = {}
    order = []
    for row in connection.execute(
            "SELECT d.decision_id, d.created_at AS decision_ts, d.group_id,"
            " e.execution_id, e.created_at AS execution_ts, e.status, e.actual_text,"
            " e.outbound_message_id"
            " FROM affect_decisions d"
            " LEFT JOIN affect_executions e ON e.decision_id = d.decision_id"
            " WHERE d.group_id <> 0"
            " ORDER BY d.created_at, d.decision_id, e.created_at, e.execution_id"):
        decision_id = row["decision_id"]
        if decision_id not in grouped:
            grouped[decision_id] = {
                "decision_id": decision_id,
                "decision_ts": int(row["decision_ts"]),
                "group_id": int(row["group_id"]),
                "executions": [],
            }
            order.append(decision_id)
        if row["execution_id"]:
            grouped[decision_id]["executions"].append({
                "execution_id": row["execution_id"],
                "created_at": int(row["execution_ts"] or 0),
                "status": row["status"] or "",
                "actual_text": row["actual_text"] or "",
                "outbound_message_id": row["outbound_message_id"] or "",
            })
    return [grouped[decision_id] for decision_id in order]


def spoken_execution(executions):
    """第一个真正说出口的执行；没有则 None（沉默）。"""
    for execution in executions:
        if execution["status"] in SPEAK_EXCLUDED_STATUS:
            continue
        if execution["actual_text"]:
            return execution
    return None


def outbound_message_ids(execution):
    if execution is None:
        return set()
    return {part for part in execution["outbound_message_id"].split(",") if part}


def experience_key(experience, spoken):
    """结算行的主键：她说的那次用执行号，沉默的那次 execution_id 为空。"""
    return (experience["decision_id"], spoken["execution_id"] if spoken else "")


def window_counts(buffer, moment, spoken):
    """窗口里的 quoted / called / window_msgs。

    quoted 为 None 的两种情形：这次是沉默（本来就没有她这一句）；或者她说出去了、但执行记录
    还没有消息编号（投递回执未回，outbound_message_id 为空）——无法比对，不能当成“没人引用”。
    """
    her_ids = outbound_message_ids(spoken)
    quoted = 0 if (spoken is not None and her_ids) else None
    called = 0
    window_msgs = 0
    for record in buffer.window(moment, moment + evallib.WINDOW_SECONDS):
        if record["is_self"]:
            continue
        window_msgs += 1
        reply_to = record["reply_to_message_id"]
        if quoted is not None and reply_to and reply_to in her_ids:
            quoted += 1
        if record["mentions_bot"] or (reply_to and reply_to in buffer.self_message_ids):
            called += 1
    return quoted, called, window_msgs


def settle(connection, buffers, eval_connection, now):
    """结算到期的经历，返回 (新增条数, 窗口不在条数, 未到期条数)。幂等：已结算的不重算。"""
    salt = evallib.ensure_salt(eval_connection)
    settled = {(row["decision_id"], row["execution_id"]) for row in
               eval_connection.execute("SELECT decision_id, execution_id FROM outcomes")}
    added = incomplete = pending = 0
    rows = []
    for experience in load_experiences(connection):
        spoken = spoken_execution(experience["executions"])
        key = experience_key(experience, spoken)
        if key in settled:
            continue
        moment = spoken["created_at"] if spoken is not None else experience["decision_ts"]
        if moment + evallib.WINDOW_SECONDS > now:
            pending += 1
            continue
        group_hash = evallib.group_hash(salt, experience["group_id"])
        buffer = buffers.get(experience["group_id"])
        earliest = buffer.earliest() if buffer is not None else None
        if buffer is None or earliest is None or earliest > moment:
            # 现场已经不在：记 complete = 0，计数留空
            incomplete += 1
            rows.append((experience["decision_id"],
                         spoken["execution_id"] if spoken else "",
                         group_hash, moment,
                         len(spoken["actual_text"]) if spoken else 0,
                         None, None, None, 0))
            continue
        quoted, called, window_msgs = window_counts(buffer, moment, spoken)
        rows.append((experience["decision_id"],
                     spoken["execution_id"] if spoken else "",
                     group_hash, moment,
                     len(spoken["actual_text"]) if spoken else 0,
                     quoted, called, window_msgs, 1))
        added += 1
    if rows:
        eval_connection.executemany(
            "INSERT OR IGNORE INTO outcomes (decision_id, execution_id, group_hash, ts, chars,"
            " quoted, called, window_msgs, complete) VALUES (?,?,?,?,?,?,?,?,?)", rows)
        eval_connection.commit()
    return added, incomplete, pending


def rebuild_baseline(eval_connection, buffers, now):
    """群友基线：同一本地小时内，群友的消息之后 20 分钟里被别人引用回复的比例。

    只算缓冲完整覆盖、且窗口已经走完的小时；更早的小时留在库里不再重算（缓冲已经滚掉）。
    返回写入或更新的（群，小时）桶数。
    """
    salt = evallib.ensure_salt(eval_connection)
    rows = []
    for group, buffer in buffers.items():
        earliest = buffer.earliest()
        if earliest is None:
            continue
        buckets = {}
        for record in buffer.records:
            if record["is_self"]:
                continue
            hour_start, hour_end = evallib.local_hour_bounds(record["ts"])
            if hour_start < earliest:
                continue  # 这一小时的开头已经滚出缓冲，数不准
            if hour_end + evallib.WINDOW_SECONDS > now:
                continue  # 窗口还没走完
            buckets.setdefault((hour_start, hour_end), []).append(record)
        for (hour_start, _), members in buckets.items():
            quoted = 0
            for member in members:
                message_id = member["message_id"]
                if not message_id:
                    continue
                for reply in buffer.window(member["ts"], member["ts"] + evallib.WINDOW_SECONDS):
                    if reply["is_self"] or reply["reply_to_message_id"] != message_id:
                        continue
                    if reply["user_id"] == member["user_id"]:
                        continue  # 自己引用自己不算“被引用回复”
                    quoted += 1
                    break
            rows.append((evallib.group_hash(salt, group), hour_start, len(members), quoted))
    if rows:
        eval_connection.executemany(
            "INSERT OR REPLACE INTO human_baseline (group_hash, hour, n_msgs, n_quoted)"
            " VALUES (?,?,?,?)", rows)
        eval_connection.commit()
    return len(rows)


def measure_turn(buffer, turn):
    """这一轮的 (next_gap, busy)。她和群友都由这里量，口径才一致。

    开口前的 2 分钟没有完整留在缓冲里时返回 None：busy 会偏小，分错档。
    """
    if turn.start - evallib.BUSY_SECONDS < buffer.earliest():
        return None

    busy = 0
    for record in reversed(buffer.records[:turn.first]):
        if record["ts"] < turn.start - evallib.BUSY_SECONDS:
            break
        if speaker_of(record) not in (SELF, turn.speaker):
            busy += 1

    for record in buffer.records[turn.after:]:
        gap = record["ts"] - turn.end
        if gap > evallib.WINDOW_SECONDS:
            break
        if speaker_of(record) not in (SELF, turn.speaker):
            return gap, busy
    return None, busy


def her_turn(buffer, spoken):
    """她这一句所在的那一轮：以最后一段为准。"""
    her_ids = outbound_message_ids(spoken)
    for turn in reversed(buffer.turns):
        if turn.speaker == SELF and any(
                record["message_id"] in her_ids
                for record in buffer.records[turn.first:turn.after]):
            return turn
    # 没有消息编号，或那几段不在缓冲里：只知道执行记录的时刻
    moment = spoken["created_at"]
    position = bisect.bisect_right(buffer.timestamps, moment)
    return Turn(SELF, moment, moment, position, position)


def fill_follow_up(connection, buffers, eval_connection, now):
    """给已结算、还没有 next_gap / busy 的发言补上这两列，返回补了几条。

    单独走一遍而不并进 settle：刚结算的行、升级前结算的旧行、最后一段晚于 created_at 而当时
    还没满 20 分钟的行，都由这里补。现场不在的留空。
    """
    missing = {(row["decision_id"], row["execution_id"]) for row in eval_connection.execute(
        "SELECT decision_id, execution_id FROM outcomes"
        " WHERE complete = 1 AND execution_id <> '' AND busy IS NULL")}
    rows = []
    for experience in load_experiences(connection):
        spoken = spoken_execution(experience["executions"])
        key = experience_key(experience, spoken)
        buffer = buffers.get(experience["group_id"])
        if key not in missing or buffer is None:
            continue
        if spoken["created_at"] < buffer.earliest():
            continue  # 早就滚出缓冲的旧行，不必再去找
        turn = her_turn(buffer, spoken)
        if turn.end + evallib.WINDOW_SECONDS > now:
            continue
        measured = measure_turn(buffer, turn)
        if measured is not None:
            rows.append(measured + key)
    eval_connection.executemany(
        "UPDATE outcomes SET next_gap = ?, busy = ? WHERE decision_id = ? AND execution_id = ?",
        rows)
    eval_connection.commit()
    return len(rows)


def update_follow_baseline(eval_connection, buffers, now):
    """群友基线：一轮发言之后 2 分钟内，有没有别的群友开口。返回这次新算的轮数。

    每一轮只记一次，累加进桶里，所以不要求整小时都在缓冲里：活跃的群 300 条装不下一小时。
    每个群记着算到哪一刻，只算上次之后、且 2 分钟窗口已经走完的轮。
    """
    salt = evallib.ensure_salt(eval_connection)
    cutoff = now - evallib.FOLLOW_SECONDS
    added = 0
    # 计数与截止时刻一起提交：中途失败不会重复算或漏算。
    # 先拿写锁再读截止时刻，两个进程撞在一起也不会各算一遍
    eval_connection.commit()
    eval_connection.execute("BEGIN IMMEDIATE")
    with eval_connection:
        for group, buffer in buffers.items():
            group_hash = evallib.group_hash(salt, group)
            cutoff_key = "follow_cutoff:" + group_hash
            previous = int(evallib.meta_get(eval_connection, cutoff_key) or 0)
            if cutoff <= previous:
                continue  # 截止时刻不能往回走，否则下次会把算过的再算一遍
            for turn in buffer.turns:
                if turn.speaker == SELF or not previous < turn.end <= cutoff:
                    continue
                measured = measure_turn(buffer, turn)
                if measured is None:
                    continue
                next_gap, busy = measured
                followed = next_gap is not None and next_gap <= evallib.FOLLOW_SECONDS
                hour_start, _ = evallib.local_hour_bounds(turn.end)
                eval_connection.execute(
                    "INSERT INTO follow_baseline (group_hash, hour, busy_band, n_turns, n_followed)"
                    " VALUES (?,?,?,1,?) ON CONFLICT(group_hash, hour, busy_band) DO UPDATE SET"
                    " n_turns = n_turns + 1, n_followed = n_followed + excluded.n_followed",
                    (group_hash, hour_start, evallib.busy_band(busy), int(followed)))
                added += 1
            evallib.meta_set(eval_connection, cutoff_key, str(cutoff))
    return added


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="接话信号：她每句话之后有没有人冲着她来（只读生产库，写库外 eval.sqlite）")
    parser.add_argument("--db", required=True, help="生产库路径，只读打开")
    parser.add_argument("--out", required=True, help="eval.sqlite 路径（放仓库外）")
    parser.add_argument("--now", type=int, help=argparse.SUPPRESS)  # 测试用：冻结时钟
    args = parser.parse_args(argv)

    now = args.now if args.now is not None else int(time.time())
    production = evallib.open_readonly(args.db)
    try:
        evallib.require_tables(production, PRODUCTION_TABLES)
        buffers = load_buffers(production)
        eval_connection = evallib.open_eval(args.out)
        try:
            added, incomplete, pending = settle(production, buffers, eval_connection, now)
            buckets = rebuild_baseline(eval_connection, buffers, now)
            filled = fill_follow_up(production, buffers, eval_connection, now)
            turns = update_follow_baseline(eval_connection, buffers, now)
            total = eval_connection.execute("SELECT COUNT(*) FROM outcomes").fetchone()[0]
        finally:
            eval_connection.close()
    finally:
        production.close()

    print("接话信号已结算：新增 {} 条，窗口不在 {} 条，未到 20 分钟 {} 条；库中共 {} 条"
          .format(added, incomplete, pending, total))
    print("群友基线：{} 个（群，小时）桶；本次覆盖 {} 个群的缓冲".format(buckets, len(buffers)))
    print("有没有人接着说：给她的 {} 条发言算了间隔；群友基线新算 {} 轮发言".format(filled, turns))
    if not buffers:
        print("注意：群内容库是空的。观察通道（perception）关着时不会积累群聊，指标也没有意义。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
