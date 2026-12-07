#!/usr/bin/env python3
"""scripts/affect_eval/style.py 的回归测试：临时库 + 与 DecisionStore 相同的执行表 DDL。

测三样东西：句式判定规则（改规则要同时改这里）、周表聚合、命令行能重跑出周报。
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

# 与 src/Affect/DecisionStore.cpp 的 DDL 保持一致（这里只用到执行表）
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
"""

# 固定基准时刻，避免测试跟着真实时间跑
BASE = 1800000000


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


class StyleRulesTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.module = load_module("affect_eval_style", SCRIPT)
        cls.evallib = cls.module.evallib

    def test_one_liner_accepts_template_sentence(self):
        # 一句话、一个逗号、结尾一个句号
        self.assertTrue(self.module.one_liner("这话我不同意，不过挺有意思。"))
        self.assertTrue(self.module.one_liner("行，那就这么办。"))
        self.assertTrue(self.module.one_liner("好，我听你的"))  # 结尾没有标点也算

    def test_one_liner_rejects_variants(self):
        self.assertFalse(self.module.one_liner("这话我不同意，不过挺有意思，你再说说。"))  # 两个逗号
        self.assertFalse(self.module.one_liner("你觉得呢，真的？"))  # 问号
        self.assertFalse(self.module.one_liner("好。那我先说，你别插嘴。"))  # 句号在中间
        self.assertFalse(self.module.one_liner("好，行。真的。"))  # 两个句末标点
        self.assertFalse(self.module.one_liner("前面一句，后面\n还有一行"))  # 多行
        self.assertFalse(self.module.one_liner("，" + "字" * 40))  # 超过 40 个码点
        self.assertFalse(self.module.one_liner(""))  # 空

    def test_question_and_ngrams(self):
        self.assertTrue(self.module.is_question("这是什么？"))
        self.assertFalse(self.module.is_question("这是这个。"))
        self.assertEqual(self.module.four_grams("一二三四五"), {"一二三四", "二三四五"})
        self.assertEqual(self.module.four_grams("一二三"), set())

    def test_ngram_repeat_measures_self_repetition(self):
        entries = [
            {"ts": BASE, "text": "今天天气真好呀我们出去走走吧"},
            {"ts": BASE + 1, "text": "今天天气真好呀我们出去走走吧"},  # 与上一句一字不差
            {"ts": BASE + 2, "text": "好。"},  # 不足 4 字：None，但仍算进历史
            {"ts": BASE + 3, "text": "另外一个完全不同的话题出现了"},
        ]
        series = self.module.ngram_repeat_series(entries)
        self.assertAlmostEqual(series[0], 0.0)
        self.assertAlmostEqual(series[1], 1.0)
        self.assertIsNone(series[2])
        self.assertAlmostEqual(series[3], 0.0)

    def test_gzip_ratio_drops_when_repetitive(self):
        # 固定取样 1500 个码点：两边都要够长，否则都是 n/a
        repeated = ["这句话我已经说过很多遍了，今天还是同样的说法，没有变化。"] * 200
        varied = ["第{}种完全不同的说法出现了，每次都不一样，换了个话题和角度。".format(number)
                  for number in range(200)]
        self.assertLess(self.module.gzip_ratio(repeated), self.module.gzip_ratio(varied))

    def test_opener_top_is_sorted_and_capped(self):
        texts = ["哈哈好"] * 3 + ["好的呀"] * 2 + ["嗯嗯呢"] * 1
        top, total = self.module.opener_top(texts)
        self.assertEqual(total, 6)
        self.assertEqual(len(top), 3)
        self.assertEqual(top[0], ("哈哈", 3))

    def test_week_metrics(self):
        texts = ["这句话我不同意，不过挺有意思。", "好，听你的", "这又是什么？"]
        metrics = self.module.week_metrics(texts, [0.0, 1.0, None])
        self.assertEqual(metrics["n"], 3)
        self.assertAlmostEqual(metrics["one_liner"], 2.0 / 3.0)
        self.assertAlmostEqual(metrics["question"], 1.0 / 3.0)
        self.assertAlmostEqual(metrics["ngram_repeat"], 0.5)
        self.assertEqual(metrics["chars_p50"], 6)  # 排序后中间那句「这又是什么？」6 个字


class WeeklyTableTest(unittest.TestCase):
    def setUp(self):
        self.module = load_module("affect_eval_style", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.weeks = []
        for index, (offset, text) in enumerate([
                (BASE - 14 * 86400, "很久以前说过的一句话"),
                (BASE - 7 * 86400, "上一周说的一句话"),
                (BASE - 7 * 86400 + 60, "上一周说的第二句话"),
                (BASE, "这一周说的一句话"),
                (BASE + 60, "这一周说的第二句话")]):
            connection.execute(
                "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
                " VALUES (?,?,?,?,?)",
                ("d{}".format(index), offset, "engagement_turn", 100, "{}"))
            connection.execute(
                "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
                " actual_text) VALUES (?,?,?,?,?)",
                ("e{}".format(index), "d{}".format(index), offset, "sent", text))
        # 这几条不算她的话：跳过与失败
        connection.execute(
            "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
            " actual_text) VALUES ('skip', 'dskip', ?, 'skipped', '没发出去的话')", (BASE,))
        connection.execute(
            "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
            " actual_text) VALUES ('fail', 'dfail', ?, 'failed', '没发出去的话')", (BASE,))
        connection.commit()
        connection.close()

    def tearDown(self):
        self.directory.cleanup()

    def run_main(self, *extra):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = self.module.main(["--db", self.db, *extra])
        self.assertEqual(code, 0)
        return output.getvalue()

    def test_weekly_rows_group_iso_weeks(self):
        connection = self.evallib.open_readonly(self.db)
        entries = self.module.load_entries(connection)
        connection.close()
        self.assertEqual(len(entries), 5)  # skipped / failed 不算
        week_now, _ = self.evallib.iso_week(BASE)
        week_before, _ = self.evallib.iso_week(BASE - 7 * 86400)
        rows = {row["week"]: row for row in self.module.weekly_rows(entries)}
        self.assertEqual(rows[week_now]["n"], 2)
        self.assertEqual(rows[week_before]["n"], 2)
        self.assertEqual(len(rows), 3)

    def test_events_are_attached_to_week(self):
        connection = self.evallib.open_readonly(self.db)
        entries = self.module.load_entries(connection)
        connection.close()
        week_now, _ = self.evallib.iso_week(BASE)
        events = [{"date": self.evallib.local_date(BASE), "note": "换了模型"}]
        rows = {row["week"]: row for row in self.module.weekly_rows(entries, events)}
        self.assertEqual(rows[week_now]["events"], ["换了模型"])

    def test_main_prints_markdown_table(self):
        text = self.run_main()
        self.assertIn("### 她的句式（按周）", text)
        self.assertIn("| 周（周一起） |", text)
        week_now, _ = self.evallib.iso_week(BASE)
        self.assertIn(week_now, text)
        self.assertNotIn("没发出去的话", text)


class GzipComparableTest(unittest.TestCase):
    """gzip 比必须与当周句数无关（WP1 审核反馈 #1）。"""

    @classmethod
    def setUpClass(cls):
        cls.module = load_module("affect_eval_style", SCRIPT)

    @staticmethod
    def batch():
        return [
            "这句话我不同意，不过你说的也有道理，再想想吧，也许明天会有别的办法也不一定呢，先别急着定下来。",
            "他说那个事情其实挺简单的，就是先把人要找齐，再把话说清楚，剩下的就顺了，不用太担心。",
            "我倒是觉得这个方向可以试试，反正现在也没有更好的主意，试错了再说，成本也不高。",
            "你别急着走，先把刚才那件事说完，我还想再问两句，走之前总得把话说透吧。",
            "这个梗我好像见过，但是一时想不起来在哪，等我翻翻之前的聊天记录，找到了发给你。",
            "行，那我先按这个来，有问题再喊你，今天先到这里，大家都早点休息，明天再说。",
            "我看了，没看出有什么问题，可能是我理解得不对，你再讲讲，我听着，别嫌我笨。",
            "这事儿要是放在以前我肯定急，现在倒是觉得慢慢来就行，急也没用，反而容易出错。",
            "对了，上次你说的那个方法我试了，确实好用，省了不少时间，谢谢你啊，回头请你吃饭。",
            "你们聊的这个我不太懂，但是我感觉挺有意思的，能不能解释一下，我想跟着学一点。",
        ]

    def test_ratio_independent_of_sentence_count(self):
        batch = [
            sentence + "另外还有一点就是，这个事情本身也没有那么复杂，慢慢来就好了，不用想太多。"
            for sentence in self.batch()]
        small = [batch[index % len(batch)] for index in range(20)]
        large = [batch[index % len(batch)] for index in range(200)]
        self.assertGreaterEqual(sum(len(text) for text in small), 1500,
                                "这组句子要足够长，两边都得超过固定取样长度，否则都是 n/a")
        small_ratio = self.module.gzip_ratio(small)
        large_ratio = self.module.gzip_ratio(large)
        self.assertIsNotNone(small_ratio)
        self.assertIsNotNone(large_ratio)
        self.assertAlmostEqual(small_ratio, large_ratio, delta=0.03)

    def test_too_few_characters_is_not_measured(self):
        self.assertIsNone(self.module.gzip_ratio([]))
        self.assertIsNone(self.module.gzip_ratio(["就说两句"]))


class OneLinerEndingTest(unittest.TestCase):
    """省略号、波浪号收尾算一处句末标点（WP1 审核反馈 #4）。"""

    @classmethod
    def setUpClass(cls):
        cls.module = load_module("affect_eval_style", SCRIPT)

    def test_trailing_ellipsis_and_tilde_are_accepted(self):
        self.assertTrue(self.module.one_liner("好吧，那就这样……"))
        self.assertTrue(self.module.one_liner("笑死，这也行~~"))
        self.assertTrue(self.module.one_liner("行，那就先这样。"))

    def test_body_must_not_contain_sentence_endings(self):
        self.assertFalse(self.module.one_liner("行吧。随你，好吧。"))
        self.assertFalse(self.module.one_liner("好。那我先说，你别插嘴。"))

    def test_question_still_rejected(self):
        self.assertFalse(self.module.one_liner("这也行？，好吧"))


class ScopeTest(unittest.TestCase):
    """默认只算群聊，私聊要显式 --scope all / private（WP1 审核反馈 #10 的对照口径）。"""

    def setUp(self):
        self.module = load_module("affect_eval_style", SCRIPT)
        self.evallib = self.module.evallib
        self.directory = tempfile.TemporaryDirectory()
        self.db = os.path.join(self.directory.name, "test.db")
        connection = sqlite3.connect(self.db)
        connection.executescript(DDL)
        self.connection = connection
        rows = [
            ("g1", 100, "g", BASE, "群聊里说的一句话，带个转折。"),
            ("g2", 100, "g", BASE + 60, "群聊里的第二句，一样的句式。"),
            ("p1", 0, "p", BASE + 120, "私聊里的回答会长一些，句式也不同，通常不会是一个逗号。"),
        ]
        for decision_id, group, _, moment, text in rows:
            connection.execute(
                "INSERT INTO affect_decisions (decision_id, created_at, source, group_id, plan_json)"
                " VALUES (?,?,?,?,?)", (decision_id, moment, "engagement_turn", group, "{}"))
            connection.execute(
                "INSERT INTO affect_executions (execution_id, decision_id, created_at, status,"
                " actual_text) VALUES (?,?,?,?,?)",
                ("e_" + decision_id, decision_id, moment, "sent", text))
        connection.commit()

    def tearDown(self):
        self.connection.close()
        self.directory.cleanup()

    def entries(self, scope="group"):
        connection = self.evallib.open_readonly(self.db)
        try:
            return self.module.load_entries(connection, None, scope)
        finally:
            connection.close()

    def test_default_scope_is_group_only(self):
        entries = self.entries()
        self.assertEqual(len(entries), 2)
        self.assertTrue(all(entry["group_id"] for entry in entries))

    def test_all_scope_includes_private(self):
        entries = self.entries("all")
        self.assertEqual(len(entries), 3)

    def test_private_scope_only_private(self):
        entries = self.entries("private")
        self.assertEqual(len(entries), 1)
        self.assertFalse(entries[0]["group_id"])

    def test_cli_default_and_all(self):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(self.module.main(["--db", self.db]), 0)
        text = output.getvalue()
        self.assertIn("范围：群聊（默认）", text)
        self.assertIn("n |", text)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(self.module.main(["--db", self.db, "--scope", "all"]), 0)
        self.assertIn("范围：全部", output.getvalue())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    args, remaining = parser.parse_known_args()
    SCRIPT = args.script
    unittest.main(argv=[sys.argv[0], *remaining])
