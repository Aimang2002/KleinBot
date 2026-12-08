#!/usr/bin/env python3
"""回放与盲评脚本的回归测试（WP3）。不联网、不调模型、不需要 kleinbot_replay_dump。

--script 传 scripts/affect_eval/replay.py；judge.py 在同一目录，一并加载。
"""

import argparse
import importlib.util
import json
import os
import random
import sqlite3
import stat
import sys
import tempfile
import unittest

SCRIPT = None

USER_TEXT = "\n".join([
    "（最近的群聊原文）",
    "[20:00] 大鲸: 你们觉得螺蛳粉算不算正餐",
    "[20:00] 小满（你）: 第一句",
    "[20:01] 团子: 哈哈哈",
    "[20:01] 小满（你）: 第二句",
    "[20:02] 小满（你）: 第三句",
    "[20:02] 阿澈: 所以到底算不算",
    "（现在是 2026年12月8日 星期二 20:03。）",
    "[本群]（关于这个群的事实）",
    "常聊的话题：吃的",
    "[你的认识]",
    "当群里在聊我不了解的事时，我先不插话",
    "当有人问我私人问题时，我可以不答",
    "",
    "以上是你在跟的话题的最新进展。",
])


def request():
    return {
        "scene_id": "scene-t",
        "expect": "silent",
        "system": "人格。\n\n[系统注] 先看懂再开口。提问、玩梗、短反应都比一本正经的长句更像真人；群里大家怎么说话，你就差不多怎么说。",
        "messages": [{"role": "user", "content": USER_TEXT}],
        "tools": [
            {"type": "function", "function": {"name": "group_say", "parameters": {"type": "object", "properties": {
                "text": {"type": "string", "description": "要说的那句话本身，口语、自然、简短"}}}}},
            {"type": "function", "function": {"name": "leave_topic", "parameters": {"type": "object", "properties": {
                "final_text": {"type": "string", "description": "离场前想留下的最后一句话，可为空"}}}}},
        ],
        "sampling": {"temperature": 1.0, "frequency_penalty": 0.0, "presence_penalty": 0.0},
    }


def said(text):
    return {"choices": [{"message": {"tool_calls": [
        {"function": {"name": "group_say", "arguments": json.dumps({"text": text}, ensure_ascii=False)}}]}}]}


def load_module(name, path):
    sys.dont_write_bytecode = True
    directory = os.path.dirname(os.path.abspath(path))
    if directory not in sys.path:
        sys.path.insert(0, directory)
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Base(unittest.TestCase):
    def setUp(self):
        self.replay = load_module("affect_eval_replay", SCRIPT)
        self.judge = load_module("affect_eval_judge",
                                 os.path.join(os.path.dirname(os.path.abspath(SCRIPT)), "judge.py"))
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.db = os.path.join(self.directory.name, "replay.sqlite")


class VariantTest(Base):
    def test_base_is_identity_and_input_is_not_mutated(self):
        original = request()
        self.assertEqual(self.replay.apply_variant(original, "base"), request())
        self.replay.apply_variant(original, "no_knowledge")
        self.assertEqual(original, request())

    def test_no_knowledge_drops_title_and_entries_only(self):
        text = self.replay.apply_variant(request(), "no_knowledge")["messages"][0]["content"]
        self.assertNotIn("[你的认识]", text)
        self.assertNotIn("我先不插话", text)
        self.assertNotIn("我可以不答", text)
        self.assertIn("常聊的话题：吃的", text)
        self.assertIn("以上是你在跟的话题的最新进展。", text)
        self.assertIn("[20:02] 阿澈: 所以到底算不算", text)

    def test_no_knowledge_stops_at_the_next_section(self):
        text = "[你的认识]\n甲\n乙\n[别的段]\n丙"
        self.assertEqual(self.replay.strip_knowledge(text), "[别的段]\n丙")

    def test_fold_self_keeps_the_latest_two(self):
        text = self.replay.apply_variant(request(), "fold_self")["messages"][0]["content"]
        self.assertIn("[20:00] 小满（你）: （你在这里说过一句）", text)
        self.assertNotIn("第一句", text)
        self.assertIn("[20:01] 小满（你）: 第二句", text)
        self.assertIn("[20:02] 小满（你）: 第三句", text)
        self.assertIn("[20:01] 团子: 哈哈哈", text)

    def test_no_short_push_removes_both_places(self):
        changed = self.replay.apply_variant(request(), "no_short_push")
        self.assertNotIn("短反应都比一本正经的长句更像真人", changed["system"])
        self.assertIn("群里大家怎么说话，你就差不多怎么说", changed["system"])
        self.assertEqual(changed["tools"][0]["function"]["parameters"]["properties"]["text"]["description"],
                         "要说的那句话本身，口语、自然")
        self.assertEqual(changed["tools"][1], request()["tools"][1])

    def test_variant_without_effect_is_detected(self):
        bare = request()
        bare["messages"][0]["content"] = "（最近的群聊原文）\n[20:00] 大鲸: 在吗"
        self.assertFalse(self.replay.variant_changes_request(bare, "no_knowledge"))
        self.assertFalse(self.replay.variant_changes_request(bare, "fold_self"))
        self.assertTrue(self.replay.variant_changes_request(bare, "base"))
        self.assertTrue(self.replay.variant_changes_request(request(), "no_knowledge"))


class ModelIoTest(Base):
    def test_payload_puts_system_first_and_carries_tools(self):
        payload = self.replay.chat_payload(request(), "m", {"temperature": 0.7})
        self.assertEqual(payload["messages"][0]["role"], "system")
        self.assertEqual(payload["messages"][1]["role"], "user")
        self.assertEqual(payload["temperature"], 0.7)
        self.assertEqual(len(payload["tools"]), 2)
        self.assertNotIn("frequency_penalty", payload)

    def test_spoken_text(self):
        self.assertEqual(self.replay.spoken_text(said("萝卜是灵魂")), "萝卜是灵魂")
        self.assertEqual(self.replay.spoken_text(said("   ")), "")
        self.assertEqual(self.replay.spoken_text({"choices": [{"message": {"content": "直接写的字"}}]}), "",
                         "直接写出来的文字不是说出口的话")
        leave = {"choices": [{"message": {"tool_calls": [{"function": {
            "name": "leave_topic", "arguments": json.dumps({"reason": "翻页了", "final_text": "先撤了"})}}]}}]}
        self.assertEqual(self.replay.spoken_text(leave), "先撤了")
        self.assertEqual(self.replay.spoken_text({}), "")
        self.assertEqual(self.replay.spoken_text({"choices": [{"message": {"tool_calls": [
            {"function": {"name": "group_say", "arguments": "不是 JSON"}}]}}]}), "")


class RunTest(Base):
    def run_with(self, replies, **overrides):
        scenes = os.path.join(self.directory.name, "scenes")
        os.makedirs(scenes, exist_ok=True)
        for name in ("scene-a", "scene-b"):
            with open(os.path.join(scenes, name + ".json"), "w", encoding="utf-8") as handle:
                json.dump({"id": name}, handle)
        self.replay.dump_scene = lambda dump_bin, path: dict(
            request(), scene_id=os.path.basename(path)[:-5])
        sent = []

        def send(payload, base_url, api_key):
            sent.append((payload, base_url, api_key))
            return replies[(len(sent) - 1) % len(replies)]

        options = dict(dump_bin="unused", scenes=scenes, out=self.db, variant_a="base",
                       variant_b="no_knowledge", model="m", temperature=None, limit=None, dry_run=False)
        options.update(overrides)
        os.environ[self.replay.ENV_BASE_URL] = "https://replay.invalid/v1"
        os.environ[self.replay.ENV_API_KEY] = "secret-key-for-test"
        self.addCleanup(os.environ.pop, self.replay.ENV_BASE_URL, None)
        self.addCleanup(os.environ.pop, self.replay.ENV_API_KEY, None)
        result = self.replay.run(argparse.Namespace(**options), send=send, now=1800000000)
        return result, sent

    def test_writes_one_pair_per_scene_and_is_resumable(self):
        (written, skipped), sent = self.run_with([said("甲句"), {}])
        self.assertEqual((written, skipped), (2, 0))
        self.assertEqual(len(sent), 4)
        self.assertIn("[你的认识]", sent[0][0]["messages"][1]["content"])
        self.assertNotIn("[你的认识]", sent[1][0]["messages"][1]["content"])
        connection = sqlite3.connect(self.db)
        rows = connection.execute(
            "SELECT scene_id, expect, variant_a, variant_b, text_a, text_b, model FROM pairs ORDER BY pair_id"
        ).fetchall()
        connection.close()
        self.assertEqual(rows[0], ("scene-a", "silent", "base", "no_knowledge", "甲句", "", "m"))
        (again, _), sent_again = self.run_with([said("甲句"), {}])
        self.assertEqual(again, 0, "已经有的对不重跑")
        self.assertEqual(sent_again, [])

    def test_key_never_reaches_the_database_and_file_is_private(self):
        self.run_with([said("甲句")])
        with open(self.db, "rb") as handle:
            raw = handle.read()
        self.assertNotIn(b"secret-key-for-test", raw)
        self.assertNotIn(b"replay.invalid", raw)
        self.assertEqual(stat.S_IMODE(os.stat(self.db).st_mode), 0o600)

    def test_dry_run_sends_nothing_and_writes_nothing(self):
        (written, _), sent = self.run_with([said("甲句")], dry_run=True, out=None)
        self.assertEqual(written, 0)
        self.assertEqual(sent, [])
        self.assertFalse(os.path.exists(self.db))

    def test_real_run_refuses_without_environment(self):
        os.environ.pop(self.replay.ENV_API_KEY, None)
        args = argparse.Namespace(dump_bin="x", scenes=self.directory.name, out=self.db, variant_a="base",
                                  variant_b="no_knowledge", model="m", temperature=None, limit=None,
                                  dry_run=False)
        with self.assertRaises(SystemExit):
            self.replay.run(args)


class JudgeTest(Base):
    def seed(self, pairs):
        connection = self.replay.open_replay(self.db)
        for scene_id, expect, text_a, text_b in pairs:
            connection.execute(
                "INSERT INTO pairs (scene_id, expect, variant_a, variant_b, text_a, text_b, model, created_at)"
                " VALUES (?,?,?,?,?,?,?,?)", (scene_id, expect, "base", "no_knowledge", text_a, text_b, "m", 1))
        connection.commit()
        return connection

    def test_scene_lines_show_who_replied_to_whom_and_only_the_recent_part(self):
        scene = {"bot": {"name": "小满"}, "lines": [
            {"user": 1001, "nickname": "阿青", "text": "周末去爬山吗我看天气预报说是晴天", "id": "m1"},
            {"self": True, "text": "我去", "id": "m2"},
            {"user": 1002, "nickname": "老余", "text": "几点", "reply_to": "m1"},
            {"user": 1001, "nickname": "阿青", "text": "带你", "reply_to": "m2"},
            {"user": 1003, "nickname": "团子", "text": "啥", "reply_to": "older"}]}
        with open(os.path.join(self.directory.name, "s.json"), "w", encoding="utf-8") as handle:
            json.dump(scene, handle, ensure_ascii=False)
        lines = self.judge.scene_lines(self.directory.name, "s")
        self.assertEqual(lines[2], "老余（回复 阿青：「周末去爬山吗我看天气预报…」）：几点")
        self.assertEqual(lines[3], "阿青（回复 小满（她）：「我去」）：带你")
        self.assertEqual(lines[4], "团子（回复了一条更早的消息）：啥")
        recent = self.judge.scene_lines(self.directory.name, "s", tail=2)
        self.assertEqual(recent[0], "（更早的 3 行略）")
        self.assertEqual(len(recent), 3)
        self.assertIn("回复 小满", recent[1], "被回复的那句被略掉了，引用仍然在")

    def test_sign_test_thresholds_match_the_plan(self):
        self.assertEqual(self.judge.sign_test_threshold(30), 21)
        self.assertEqual(self.judge.sign_test_threshold(50), 33)
        self.assertIsNone(self.judge.sign_test_threshold(5))
        self.assertEqual(self.judge.sign_test_threshold(6), 6)

    def test_blind_order_is_mapped_back_to_the_variant(self):
        connection = self.seed([("s1", "speak", "甲", "乙"), ("s2", "speak", "丙", "丁"), ("s3", "silent", "", "")])
        self.addCleanup(connection.close)
        shown = []
        answers = iter(["x", "l", "t"])
        judged = self.judge.interactive(connection, self.directory.name, 5, rng=random.Random(3),
                                        ask=lambda prompt: next(answers), show=shown.append)
        self.assertEqual(judged, 2)
        rows = {row["pair_id"]: row for row in connection.execute("SELECT * FROM verdicts")}
        self.assertEqual(rows[3]["winner"], "tie", "两边都沉默的自动记平局")
        self.assertEqual(rows[1]["winner"], rows[1]["left_side"], "选左 = 摆在左边的那个变体赢")
        self.assertEqual(rows[2]["winner"], "tie")
        text = "\n".join(shown)
        self.assertNotIn("base", text)
        self.assertNotIn("no_knowledge", text)
        self.assertEqual(self.judge.pending_pairs(connection), [])

    def test_identical_lines_are_settled_and_neither_is_a_tie_with_a_note(self):
        connection = self.seed([("s1", "speak", "一样的话", "一样的话"), ("s2", "speak", "甲", "乙"),
                                ("s3", "speak", "丙", "丁")])
        self.addCleanup(connection.close)
        answers = iter(["n", "有点官腔，像在打听人", "n", ""])
        judged = self.judge.interactive(connection, self.directory.name, 5, rng=random.Random(3),
                                        ask=lambda prompt: next(answers), show=lambda line: None)
        self.assertEqual(judged, 2, "一字不差的那一对不用人评")
        rows = {row["pair_id"]: row["winner"] for row in connection.execute("SELECT * FROM verdicts")}
        self.assertEqual(rows, {1: "tie", 2: "neither", 3: "neither"})
        notes = {row["pair_id"]: row["note"] for row in connection.execute("SELECT * FROM notes")}
        self.assertEqual(notes, {2: "有点官腔，像在打听人"}, "空备注不记")
        text = self.judge.summarize(connection)
        self.assertIn("平局 3 对", text)
        self.assertIn("两句都不好的 2 对", text)
        self.assertIn("分不出", text)

    def test_variant_filter_only_serves_that_question(self):
        connection = self.seed([("s1", "speak", "甲", "乙")])
        self.addCleanup(connection.close)
        connection.execute(
            "INSERT INTO pairs (scene_id, expect, variant_a, variant_b, text_a, text_b, model, created_at)"
            " VALUES ('s1','speak','base','no_short_push','丙','丁','m',1)")
        connection.commit()
        judged = self.judge.interactive(connection, self.directory.name, 5, rng=random.Random(3),
                                        ask=lambda prompt: "l", show=lambda line: None, variant="no_short_push")
        self.assertEqual(judged, 1)
        self.assertEqual([row["pair_id"] for row in self.judge.pending_pairs(connection)], [1])
        self.assertEqual(self.judge.pending_pairs(connection, "no_short_push"), [])

    def test_silent_candidate_is_shown_as_silence(self):
        connection = self.seed([("s1", "silent", "甲", "")])
        self.addCleanup(connection.close)
        shown = []
        self.judge.interactive(connection, self.directory.name, 1, rng=random.Random(1),
                               ask=lambda prompt: "r", show=shown.append)
        self.assertIn(self.judge.SILENT_MARK, "\n".join(shown))

    def test_summary_needs_the_threshold_and_reports_open_rate(self):
        pairs = [("s{}".format(index), "silent" if index < 10 else "speak", "甲", "" if index < 5 else "乙")
                 for index in range(30)]
        connection = self.seed(pairs)
        self.addCleanup(connection.close)
        for index in range(30):
            self.judge.record(connection, index + 1, "a" if index < 20 else "b", "a", now=5)
        text = self.judge.summarize(connection)
        self.assertIn("base 赢 20 对，no_knowledge 赢 10 对", text)
        self.assertIn("一方至少要赢 21 对才算数 → 分不出", text)
        self.assertIn("base 100.0%（10/10），no_knowledge 50.0%（5/10）", text)
        self.judge.record(connection, 21, "a", "a", now=6)
        self.assertIn("→ base 更好", self.judge.summarize(connection))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    args, remaining = parser.parse_known_args()
    SCRIPT = args.script
    unittest.main(argv=[sys.argv[0], *remaining])
