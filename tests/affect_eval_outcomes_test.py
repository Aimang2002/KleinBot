#!/usr/bin/env python3
"""scripts/affect_eval/outcomes.py 与 evallib.py 的回归测试：临时库 + 与生产库相同的 DDL。

测三样东西：接话窗口的结算（含窗口完整性）、群友基线、数据边界（不写生产库、eval 库不存原文与群号）。
另外把 WP2 分组要用的 FNV-1a 64 位固定向量钉在这里，C++ 侧实现必须与之一致。
"""

import argparse
import contextlib
import importlib.util
import io
import os
import sqlite3
import sys
import tempfile
import unittest

SCRIPT = None

# 与 src/Affect/DecisionStore.cpp、src/Perception/GroupContextStore.cpp 的 DDL 保持一致
DDL = """
CREATE TABLE affect_decisions (
 decision_id TEXT PRIMARY KEY, created_at INTEGER NOT NULL, source TEXT NOT NULL,
 group_id INTEGER NOT NULL DEFAULT 0, user_id INTEGER NOT NULL DEFAULT 0,
 trigger_message_id TEXT NOT NULL DEFAULT '', plan_json TEXT NOT NULL,
 policy_version TEXT NOT NULL DEFAULT '', plan_version TEXT NOT NULL DEFAULT '',
 state_json TEXT NOT NULL DEFAULT '{}', fallback_reason TEXT NOT NULL DEFAULT '');
CREATE TABLE affect_executions (
 execution_id TEXT PRIMARY KEY, decision_id TEXT NOT NULL, created_at INTEGER NOT NULL,
 status TEXT NOT NULL, actual_text TEXT NOT NULL DEFAULT '',
 outbound_message_id TEXT NOT NULL DEFAULT '', deviation_reason TEXT NOT NULL DEFAULT '',
 recall_json TEXT NOT NULL DEFAULT '{}');
CREATE TABLE group_messages (
 seq INTEGER PRIMARY KEY, group_id INTEGER NOT NULL, user_id INTEGER NOT NULL,
 nickname TEXT NOT NULL, text TEXT NOT NULL, ts INTEGER NOT NULL,
 mentions_bot INTEGER NOT NULL DEFAULT 0, is_self INTEGER NOT NULL DEFAULT 0,
 message_id TEXT NOT NULL DEFAULT '', reply_to_message_id TEXT NOT NULL DEFAULT '');
"""

NOW = 1800000000
GROUP_A = 987654321
GROUP_B = 333444555
GROUP_C = 444555666


def load_module(name, path):
    # 导入被测脚本不得在 scripts/ 下留 __pycache__
    sys.dont_write_bytecode = True
    directory = os.path.dirname(os.path.abspath(path))
    if directory not in sys.path:
        sys.path.insert(0, directory)
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class OutcomesTest(unittest.TestCase):
    def setUp(self):
        self.module = load_module("affect_eval_outcomes", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        self.eval_db = os.path.join(self.directory.name, "eval.sqlite")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        self.t_speak = NOW - 3600
        self.t_silent = NOW - 5000
        self.t_incomplete = NOW - 5000
        self.t_pending = NOW - 100

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    # ---- 造数据 ----

    def decision(self, decision_id, ts, group):
        self.connection.execute(
            "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
            " VALUES (?,?,'engagement_turn',?,'{}')", (decision_id, ts, group))

    def execution(self, execution_id, decision_id, ts, status, text, outbound=""):
        self.connection.execute(
            "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
            " actual_text, outbound_message_id) VALUES (?,?,?,?,?,?)",
            (execution_id, decision_id, ts, status, text, outbound))

    def message(self, seq, group, ts, is_self=0, message_id="", reply_to="",
                mentions=0, nickname="群友甲", text="群聊原文", user_id=1001):
        self.connection.execute(
            "INSERT INTO group_messages (seq, group_id, user_id, nickname, text, ts,"
            " mentions_bot, is_self, message_id, reply_to_message_id)"
            " VALUES (?,?,?,'{}',?,?,?,?,?,?)".format(nickname),
            (seq, group, user_id, text, ts, mentions, is_self, message_id, reply_to))

    def build_scenario(self):
        # 群 A：她开口的一次，窗口完整
        self.decision("d1", self.t_speak, GROUP_A)
        self.execution("e1", "d1", self.t_speak, "sent", "这是一句话", "m1,m2")
        self.message(1, GROUP_A, self.t_speak - 3000, nickname="机密昵称", text="秘密正文")
        self.message(2, GROUP_A, self.t_speak - 100, message_id="h1")
        self.message(3, GROUP_A, self.t_speak - 900, is_self=1, message_id="m3")
        self.message(4, GROUP_A, self.t_speak - 50, is_self=1, message_id="m1")
        self.message(5, GROUP_A, self.t_speak - 45, is_self=1, message_id="m2")
        self.message(6, GROUP_A, self.t_speak + 100, message_id="r1", reply_to="m1")
        self.message(7, GROUP_A, self.t_speak + 200, message_id="r2", mentions=1)
        self.message(8, GROUP_A, self.t_speak + 300, message_id="r3", reply_to="m3")
        self.message(9, GROUP_A, self.t_speak + 400, message_id="r4")
        self.message(10, GROUP_A, self.t_speak + 500, message_id="r5", reply_to="m2")

        # 群 A：她没开口的一次，窗口里有人找她
        self.decision("d2", self.t_silent, GROUP_A)
        self.execution("e2", "d2", self.t_silent, "skipped", "")
        self.message(11, GROUP_A, self.t_silent + 100, message_id="h2", mentions=1)

        # 群 B：现场已经滚出缓冲（缓冲里只有她这次之后的消息）
        self.decision("d3", self.t_incomplete, GROUP_B)
        self.message(12, GROUP_B, NOW - 1000, message_id="late")

        # 群 A：还没到 20 分钟
        self.decision("d4", self.t_pending, GROUP_A)

        # 群 C：群友基线（缓冲完整覆盖、窗口已走完的小时）
        hour_start, _ = self.evallib.local_hour_bounds(NOW - 3 * 3600)
        self.hour_start = hour_start
        self.message(13, GROUP_C, hour_start, message_id="b0", user_id=2001)
        self.message(14, GROUP_C, hour_start + 60, message_id="b1", user_id=2002)
        self.message(15, GROUP_C, hour_start + 120, message_id="b2", reply_to="b1",
                     user_id=2003)
        self.message(16, GROUP_C, hour_start + 180, message_id="b3", user_id=2001)
        self.connection.commit()

    def run_main(self, now):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = self.module.main(["--db", self.db, "--out", self.eval_db,
                                     "--now", str(now)])
        self.assertEqual(code, 0)
        return output.getvalue()

    def outcomes(self):
        connection = sqlite3.connect(self.eval_db)
        connection.row_factory = sqlite3.Row
        try:
            return {row["decision_id"]: dict(row) for row in
                    connection.execute("SELECT * FROM outcomes")}
        finally:
            connection.close()

    # ---- 结算 ----

    def test_spoke_window_counts(self):
        self.build_scenario()
        output = self.run_main(NOW)
        self.assertIn("新增 2 条", output)
        rows = self.outcomes()
        spoke = rows["d1"]
        self.assertEqual(spoke["complete"], 1)
        self.assertEqual(spoke["chars"], len("这是一句话"))
        self.assertEqual(spoke["quoted"], 2)      # 引用了 m1、m2（后者是逗号列表的第二段）
        self.assertEqual(spoke["called"], 4)      # 两条引用 + 一次 @ + 一次引用她更早的话
        self.assertEqual(spoke["window_msgs"], 5)

    def test_silent_experience_only_counts_called(self):
        self.build_scenario()
        self.run_main(NOW)
        silent = self.outcomes()["d2"]
        self.assertEqual(silent["complete"], 1)
        self.assertEqual(silent["chars"], 0)
        self.assertIsNone(silent["quoted"])
        self.assertEqual(silent["called"], 1)
        self.assertEqual(silent["window_msgs"], 1)

    def test_window_gone_is_incomplete_not_zero(self):
        self.build_scenario()
        output = self.run_main(NOW)
        self.assertIn("窗口不在 1 条", output)
        row = self.outcomes()["d3"]
        self.assertEqual(row["complete"], 0)
        self.assertIsNone(row["quoted"])
        self.assertIsNone(row["called"])
        self.assertIsNone(row["window_msgs"])

    def test_not_due_is_retried_next_run(self):
        self.build_scenario()
        output = self.run_main(NOW)
        self.assertIn("未到 20 分钟 1 条", output)
        self.assertNotIn("d4", self.outcomes())
        self.run_main(NOW)
        self.assertNotIn("d4", self.outcomes())
        self.run_main(NOW + 1300)
        self.assertIn("d4", self.outcomes())

    def test_settlement_is_idempotent(self):
        self.build_scenario()
        self.run_main(NOW)
        first = self.outcomes()
        output = self.run_main(NOW)
        self.assertIn("新增 0 条", output)
        self.assertIn("窗口不在 0 条", output)
        self.assertEqual(first, self.outcomes())

    def test_human_baseline_quoted_rate(self):
        self.build_scenario()
        self.run_main(NOW)
        connection = sqlite3.connect(self.eval_db)
        connection.row_factory = sqlite3.Row
        try:
            salt = self.evallib.ensure_salt(connection)
            row = connection.execute(
                "SELECT n_msgs, n_quoted FROM human_baseline"
                " WHERE group_hash = ? AND hour = ?",
                (self.evallib.group_hash(salt, GROUP_C), self.hour_start)).fetchone()
        finally:
            connection.close()
        self.assertIsNotNone(row)
        self.assertEqual(row["n_msgs"], 4)
        self.assertEqual(row["n_quoted"], 1)

    # ---- 数据边界 ----

    def test_production_database_is_read_only(self):
        self.build_scenario()
        self.run_main(NOW)
        connection = self.evallib.open_readonly(self.db)
        try:
            with self.assertRaises(sqlite3.OperationalError):
                connection.execute("DELETE FROM affect_decisions")
        finally:
            connection.close()

    def test_eval_database_stores_no_text_or_group_id(self):
        self.build_scenario()
        self.run_main(NOW)
        with open(self.eval_db, "rb") as handle:
            payload = handle.read()
        for secret in (b"987654321", b"333444555", b"444555666",
                       "机密昵称".encode("utf-8"), "秘密正文".encode("utf-8")):
            self.assertNotIn(secret, payload)
        connection = sqlite3.connect(self.eval_db)
        try:
            hashes = {row[0] for row in connection.execute(
                "SELECT group_hash FROM outcomes UNION SELECT group_hash FROM human_baseline")}
        finally:
            connection.close()
        self.assertTrue(hashes)
        self.assertTrue(all(len(value) == 12 for value in hashes))

    def test_group_hash_is_stable_within_one_eval_database(self):
        connection = self.evallib.open_eval(self.eval_db)
        try:
            salt = self.evallib.ensure_salt(connection)
            first = self.evallib.group_hash(salt, GROUP_A)
            self.assertEqual(first, self.evallib.group_hash(salt, GROUP_A))
            self.assertNotEqual(first, self.evallib.group_hash(salt, GROUP_B))
        finally:
            connection.close()

    def test_schema_version_mismatch_is_refused(self):
        connection = self.evallib.open_eval(self.eval_db)
        connection.execute("UPDATE meta SET value = '0' WHERE key = 'schema_version'")
        connection.commit()
        connection.close()
        with self.assertRaises(SystemExit):
            self.evallib.open_eval(self.eval_db)


class SpokenExecutionTest(unittest.TestCase):
    def test_matches_reflection_rules(self):
        module = load_module("affect_eval_outcomes", SCRIPT)
        base = {"execution_id": "e", "created_at": 1, "outbound_message_id": ""}
        self.assertIsNone(module.spoken_execution([dict(base, status="skipped", actual_text="x")]))
        self.assertIsNone(module.spoken_execution([dict(base, status="failed", actual_text="x")]))
        self.assertIsNone(module.spoken_execution([dict(base, status="sent", actual_text="")]))
        self.assertIsNotNone(module.spoken_execution([dict(base, status="sent", actual_text="x")]))
        # 排队/投递中但有原话，仍算“说出去了”（与 C++ 的 spokenExecution 一致）
        self.assertIsNotNone(module.spoken_execution([dict(base, status="queued", actual_text="x")]))


class GroupingTest(unittest.TestCase):
    """WP2 的（群，日）分组：C++ 侧必须有同样的 FNV-1a 64 位与判据。"""

    @classmethod
    def setUpClass(cls):
        cls.evallib = load_module("affect_eval_evallib", SCRIPT.replace("outcomes.py", "evallib.py"))

    def test_fnv1a64_known_vectors(self):
        self.assertEqual(self.evallib.fnv1a64(""), 14695981039346656037)
        self.assertEqual(self.evallib.fnv1a64("a"), 0xaf63DC4C8601EC8C)
        self.assertEqual(self.evallib.fnv1a64("foobar"), 0x85944171F73967E8)

    def test_holdout_day_is_deterministic_and_parity_based(self):
        value = self.evallib.holdout_day(GROUP_A, "2026-12-07")
        self.assertIsInstance(value, bool)
        self.assertEqual(value, self.evallib.holdout_day(GROUP_A, "2026-12-07"))
        key = "{}|2026-12-07".format(GROUP_A)
        self.assertEqual(value, self.evallib.fnv1a64(key) % 2 == 1)

    def test_holdout_day_matches_cpp_vectors(self):
        """与 C++ 侧 affect::holdoutDay 钉着同一组输入与结果
        （tests/KnowledgeRecallTests.cpp 的 HoldoutDayIsFnvParityOfGroupAndLocalDate）。群号是虚构的。"""
        self.assertEqual(self.evallib.fnv1a64("10001|2026-12-09"), 17798619162241899891)
        expected = {
            (10001, "2026-12-08"): False, (10001, "2026-12-09"): True,
            (10001, "2026-12-10"): True, (10001, "2026-12-11"): False,
            (10002, "2026-12-08"): True, (10002, "2026-12-09"): False,
            (10002, "2026-12-10"): False, (10002, "2026-12-11"): True,
        }
        for (group, day), holdout in expected.items():
            self.assertEqual(self.evallib.holdout_day(group, day), holdout, (group, day))


class QuotedUnknownTest(unittest.TestCase):
    """缺消息编号时 quoted 记 NULL，不能当成 0（WP1 审核反馈 #3）。"""

    def setUp(self):
        self.module = load_module("affect_eval_outcomes", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        self.eval_db = os.path.join(self.directory.name, "eval.sqlite")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        self.t = NOW - 3600
        connection.execute(
            "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
            " VALUES (?,?,?,?,?)", ("dq", self.t, "engagement_turn", GROUP_A, "{}"))
        connection.execute(
            "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
            " actual_text, outbound_message_id) VALUES (?,?,?,?,?,?)",
            ("eq", "dq", self.t, "queued", "这句还在投递中", ""))
        # 现场：她早先说过一句，窗口里有人引用了她那一句（不是这一句）
        for seq, offset, is_self, message_id, reply_to in [
                (1, -4000, 0, "old", ""),
                (2, -900, 1, "m3", ""),
                (3, 100, 0, "r1", "m3"),
                (4, 200, 0, "r2", "")]:
            connection.execute(
                "INSERT INTO group_messages (seq, group_id, user_id, nickname, text, ts,"
                " mentions_bot, is_self, message_id, reply_to_message_id)"
                " VALUES (?,?,?,?,?,?,?,?,?,?)",
                (seq, GROUP_A, 1001, "群友甲", "群聊原文", self.t + offset, 0, is_self,
                 message_id, reply_to))
        connection.commit()

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    def test_quoted_is_null_and_called_still_counted(self):
        with contextlib.redirect_stdout(io.StringIO()):
            code = self.module.main(["--db", self.db, "--out", self.eval_db,
                                     "--now", str(NOW)])
        self.assertEqual(code, 0)
        connection = sqlite3.connect(self.eval_db)
        connection.row_factory = sqlite3.Row
        try:
            row = connection.execute(
                "SELECT * FROM outcomes WHERE decision_id = 'dq'").fetchone()
        finally:
            connection.close()
        self.assertIsNotNone(row)
        self.assertEqual(row["complete"], 1)
        self.assertIsNone(row["quoted"])
        self.assertEqual(row["called"], 1)
        self.assertEqual(row["window_msgs"], 2)


class ReportSignalTest(unittest.TestCase):
    """周报的被引用回复率分母不含“缺消息编号”的行（WP1 审核反馈 #3）。"""

    @classmethod
    def setUpClass(cls):
        cls.module = load_module("affect_eval_report", SCRIPT.replace("outcomes.py", "report.py"))

    def test_quoted_rate_excludes_unknown_message_ids(self):
        rows = [
            {"decision_id": "d1", "ts": NOW, "chars": 10, "quoted": 0, "called": 1,
             "window_msgs": 2, "complete": 1},
            {"decision_id": "d2", "ts": NOW, "chars": 10, "quoted": None, "called": 1,
             "window_msgs": 2, "complete": 1},
        ]
        signal = self.module.spoke_signal(rows)
        self.assertEqual(signal["n"], 2)
        self.assertEqual(signal["quoted_known"], 1)
        self.assertEqual(signal["quoted"], 0)
        self.assertEqual(signal["called"], 2)
        text = "\n".join(self.module.render_signal(
            signal, self.module.silent_signal([]), self.module.baseline_signal([]), 0))
        self.assertIn("0.0%（0/1）", text)
        self.assertIn("缺消息编号", text)
        self.assertIn("1 条", text)


class ReportLabelsSplitTest(unittest.TestCase):
    """人工标注要按对照组/实验组分开（WP1 审核反馈 #2）。"""

    def setUp(self):
        self.module = load_module("affect_eval_report", SCRIPT.replace("outcomes.py", "report.py"))
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        self.eval_db = os.path.join(self.directory.name, "eval.sqlite")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        self.now = NOW
        self.day = self.evallib.local_date(self.now)
        self.control_group = self._group_with_parity(True)
        self.experimental_group = self._group_with_parity(False)

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    def _group_with_parity(self, holdout):
        for candidate in range(1, 100000):
            if self.evallib.holdout_day(candidate, self.day) == holdout:
                return candidate
        raise AssertionError("找不到满足分组的群号")

    def _decision(self, decision_id, ts, group):
        self.connection.execute(
            "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
            " VALUES (?,?,?,?,?)", (decision_id, ts, "engagement_turn", group, "{}"))
        self.connection.execute(
            "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
            " actual_text) VALUES (?,?,?,?,?)",
            ("e_" + decision_id, decision_id, ts, "sent", "这是一句话"))

    def _labels(self, pairs):
        connection = self.evallib.open_eval(self.eval_db)
        try:
            for decision_id, kind, label in pairs:
                connection.execute(
                    "INSERT OR REPLACE INTO labels (decision_id, kind, label, labeled_at)"
                    " VALUES (?,?,?,?)", (decision_id, kind, label, self.now))
            connection.commit()
        finally:
            connection.close()

    def _build(self):
        pairs = [
            ("c1", "spoke", "g"), ("c2", "spoke", "g"), ("c3", "spoke", "u"),
            ("c4", "silent", "y"), ("c5", "silent", "n"), ("c6", "silent", "n"),
            ("x1", "spoke", "b"), ("x2", "spoke", "b"), ("x3", "spoke", "b"),
            ("x4", "silent", "u"),
            ("o1", "spoke", "a"),  # 对照开始之前：不进任何一组
        ]
        for decision_id, _, _ in pairs:
            if decision_id == "o1":
                self._decision(decision_id, self.now - 3 * 86400, self.control_group)
            elif decision_id.startswith("c"):
                self._decision(decision_id, self.now, self.control_group)
            else:
                self._decision(decision_id, self.now, self.experimental_group)
        self.connection.commit()
        self._labels(pairs)
        connection = self.evallib.open_eval(self.eval_db)
        try:
            for decision_id, _, _ in pairs:
                moment = self.now - 3 * 86400 if decision_id == "o1" else self.now
                connection.execute(
                    "INSERT OR REPLACE INTO outcomes (decision_id, execution_id, group_hash,"
                    " ts, chars, quoted, called, window_msgs, complete)"
                    " VALUES (?,?,?,?,?,?,?,?,?)",
                    (decision_id, "e_" + decision_id, "hash", moment, 5, 0, 0, 1, 1))
            connection.commit()
        finally:
            connection.close()
        args = argparse.Namespace(db=self.db, out=self.eval_db, events=None,
                                  holdout_start=self.day, since=None, until=None, md=None)
        return self.module.build_report(args, self.now)

    @staticmethod
    def block(text, heading):
        lines = text.splitlines()
        collected = []
        active = False
        for line in lines:
            if line.startswith("### ") or line.startswith("## "):
                if line.strip() == heading:
                    active = True
                    continue
                if active:
                    break
            if active:
                collected.append(line)
        return "\n".join(collected)

    def test_each_group_only_shows_its_own_labels(self):
        text = self._build()
        control = self.block(text, "### 对照组（只带教导）")
        experimental = self.block(text, "### 实验组（照常）")
        self.assertIn("| 接住 | 2 |", control)
        self.assertIn("| 没人接 | 0 |", control)
        self.assertIn("| 看不出 | 1 |", control)
        self.assertIn("| 该说 | 1 |", control)
        self.assertIn("| 不该说 | 2 |", control)
        self.assertIn("| 接住 | 0 |", experimental)
        self.assertIn("| 被怼或被纠正 | 3 |", experimental)
        self.assertIn("| 看不出 | 1 |", experimental)

    def test_labels_before_holdout_start_are_in_neither_group(self):
        text = self._build()
        for heading in ("### 对照组（只带教导）", "### 实验组（照常）"):
            block = self.block(text, heading)
            self.assertNotIn("| 没人接 | 1 |", block,
                             "对照开始之前的标注不能进任何一组")


class BaselineSelfReplyTest(unittest.TestCase):
    """群友基线不把“自己引用自己”算成被引用（WP1 审核反馈 #7）。"""

    def setUp(self):
        self.module = load_module("affect_eval_outcomes", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        self.eval_db = os.path.join(self.directory.name, "eval.sqlite")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        hour_start, _ = self.evallib.local_hour_bounds(NOW - 3 * 3600)
        self.hour_start = hour_start
        group = 777888999
        self.group = group
        rows = [
            (1, hour_start, 2001, "e0", ""),
            (2, hour_start + 60, 2001, "e1", "e0"),
            (3, hour_start + 120, 2002, "e2", "e0"),
            (4, hour_start + 180, 2002, "e3", ""),
        ]
        for seq, ts, user_id, message_id, reply_to in rows:
            connection.execute(
                "INSERT INTO group_messages (seq, group_id, user_id, nickname, text, ts,"
                " mentions_bot, is_self, message_id, reply_to_message_id)"
                " VALUES (?,?,?,?,?,?,?,?,?,?)",
                (seq, group, user_id, "群友", "群聊原文", ts, 0, 0, message_id, reply_to))
        connection.commit()

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    def test_self_reply_is_not_counted(self):
        with contextlib.redirect_stdout(io.StringIO()):
            code = self.module.main(["--db", self.db, "--out", self.eval_db,
                                     "--now", str(NOW)])
        self.assertEqual(code, 0)
        connection = sqlite3.connect(self.eval_db)
        connection.row_factory = sqlite3.Row
        try:
            salt = self.evallib.ensure_salt(connection)
            row = connection.execute(
                "SELECT n_msgs, n_quoted FROM human_baseline WHERE group_hash = ?",
                (self.evallib.group_hash(salt, self.group),)).fetchone()
        finally:
            connection.close()
        self.assertIsNotNone(row)
        self.assertEqual(row["n_msgs"], 4)
        self.assertEqual(row["n_quoted"], 1)


class UriEscapeTest(unittest.TestCase):
    """库路径里的空格与中文要转义（WP1 审核反馈 #9）。"""

    def setUp(self):
        self.module = load_module("affect_eval_outcomes", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.folder = os.path.join(self.directory.name, "带 空格 的目录")
        os.makedirs(self.folder)
        self.db = os.path.join(self.folder, "会 话.db")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        connection.commit()
        connection.close()

    def tearDown(self):
        self.directory.cleanup()

    def test_open_readonly_handles_spaces_and_chinese(self):
        connection = self.evallib.open_readonly(self.db)
        try:
            names = {row[0] for row in connection.execute(
                "SELECT name FROM sqlite_master WHERE type=\'table\'")}
        finally:
            connection.close()
        self.assertIn("affect_decisions", names)

    def test_backup_handles_spaces_and_chinese(self):
        backup = load_module("affect_eval_backup", SCRIPT.replace("outcomes.py", "backup_db.py"))
        target_dir = os.path.join(self.directory.name, "备份 目录")
        target_path, _, _ = backup.backup(self.db, target_dir)
        self.assertTrue(os.path.isfile(target_path))


class BackupPermissionTest(unittest.TestCase):
    """备份文件 0600、新建的备份目录 0700（WP1 审核反馈 #6）。"""

    def setUp(self):
        self.module = load_module("affect_eval_outcomes", SCRIPT)
        self.evallib = self.module.evallib
        self.backup = load_module("affect_eval_backup", SCRIPT.replace("outcomes.py", "backup_db.py"))
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "source.db")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        connection.commit()
        connection.close()

    def tearDown(self):
        self.directory.cleanup()

    def test_permissions(self):
        target_dir = os.path.join(self.directory.name, "backups")
        target_path, _, _ = self.backup.backup(self.db, target_dir)
        self.assertEqual(os.stat(target_path).st_mode & 0o777, 0o600)
        self.assertEqual(os.stat(target_dir).st_mode & 0o777, 0o700)


class ReportTimeRangeTest(unittest.TestCase):
    """--since / --until 要把句式、接话信号、标注一起收窄（WP1 审核反馈 #5）。"""

    def setUp(self):
        self.module = load_module("affect_eval_report", SCRIPT.replace("outcomes.py", "report.py"))
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        self.eval_db = os.path.join(self.directory.name, "eval.sqlite")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        self.old_week = NOW - 14 * 86400
        self.new_week = NOW - 3600
        group = 555666777
        self.group = group
        for decision_id, moment in (("w_old", self.old_week), ("w_new", self.new_week)):
            connection.execute(
                "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
                " VALUES (?,?,?,?,?)", (decision_id, moment, "engagement_turn", group, "{}"))
            connection.execute(
                "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
                " actual_text) VALUES (?,?,?,?,?)",
                ("e_" + decision_id, decision_id, moment, "sent", "这是一句话"))
        connection.commit()
        expected = self.evallib.open_eval(self.eval_db)
        try:
            for decision_id, moment, quoted in (("w_old", self.old_week, 1),
                                                ("w_new", self.new_week, 0)):
                expected.execute(
                    "INSERT INTO outcomes (decision_id, execution_id, group_hash, ts, chars,"
                    " quoted, called, window_msgs, complete) VALUES (?,?,?,?,?,?,?,?,?)",
                    (decision_id, "e_" + decision_id, "hash", moment, 5, quoted, 1, 2, 1))
            expected.commit()
        finally:
            expected.close()

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    def test_since_narrows_every_section(self):
        args = argparse.Namespace(db=self.db, out=self.eval_db, events=None,
                                  holdout_start=None,
                                  since=NOW - 7 * 86400, until=None, md=None)
        text = self.module.build_report(args, NOW)
        self.assertIn("开口 1 条（窗口完整的）", text)
        week_old, _ = self.evallib.iso_week(self.old_week)
        week_new, _ = self.evallib.iso_week(self.new_week)
        self.assertIn("| 周（周一起） | 开口数 | 被引用回复率 | 被找率 |", text)
        self.assertIn(week_new, text)
        self.assertNotIn(week_old, text)

    def test_until_with_date_only_includes_that_day(self):
        day = self.evallib.local_date(self.new_week)
        until = self.module.parse_until(day)
        self.assertEqual(until, self.evallib.local_day_bounds(day)[1])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    args, remaining = parser.parse_known_args()
    SCRIPT = args.script
    unittest.main(argv=[sys.argv[0], *remaining])
