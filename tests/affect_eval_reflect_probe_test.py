#!/usr/bin/env python3
"""回想探针与回想题库生成脚本的回归测试：不联网、不调用真实模型。"""

import argparse
import contextlib
import importlib.util
import io
import json
import os
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = None
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GENERATOR = os.path.join(ROOT, "tools", "replay", "reflection-scenes", "make_reflection_scenes.py")
REQUEST_SECRET = "不应保存的提示词"
RESPONSE_SECRET = "不应打印的原文"
TEST_URL = "https://reflect.invalid/v1"
TEST_KEY = "reflect-test-key"


def load(path):
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("reflect_probe", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def response(content):
    return {"choices": [{"message": {"content": content}}]}


def make_old_database(path):
    connection = sqlite3.connect(path)
    connection.executescript(
        "CREATE TABLE reflections ("
        "reflection_id INTEGER PRIMARY KEY AUTOINCREMENT, scene_id TEXT NOT NULL, model TEXT NOT NULL, "
        "sample INTEGER NOT NULL, raw TEXT NOT NULL, parse_ok INTEGER NOT NULL, "
        "changes_json TEXT NOT NULL, group_card_json TEXT NOT NULL, created_at INTEGER NOT NULL, "
        "UNIQUE(scene_id, model, sample));")
    connection.commit()
    connection.close()


class CollisionConnection:
    def __init__(self, inner, path):
        self.inner = inner
        self.path = path
        self.injected = False

    def execute(self, sql, parameters=()):
        if sql.startswith("INSERT INTO reflections") and not self.injected:
            self.injected = True
            other = sqlite3.connect(self.path)
            try:
                other.execute(
                    "INSERT INTO reflections(scene_id,model,config,sample,raw,parse_ok,changes_json,group_card_json,created_at)"
                    " VALUES (?,?,?,?,?,?,?,?,?)",
                    (parameters[0], parameters[1], parameters[2], parameters[3], "other", 0, "[]", "[]", 1))
                other.commit()
            finally:
                other.close()
        return self.inner.execute(sql, parameters)

    def __getattr__(self, name):
        return getattr(self.inner, name)


class Base(unittest.TestCase):
    def setUp(self):
        self.module = load(SCRIPT)
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.scenes = os.path.join(self.directory.name, "scenes")
        os.mkdir(self.scenes)
        self.add_scene("scene-a", "服了")
        self.db = os.path.join(self.directory.name, "reflect.sqlite")
        self.env = mock.patch.dict(os.environ, {
            self.module.replay.ENV_BASE_URL: TEST_URL,
            self.module.replay.ENV_API_KEY: TEST_KEY,
        })
        self.env.start()
        self.addCleanup(self.env.stop)

    def add_scene(self, scene_id, marker="", baseline_marker=None, structure=None, line_texts=None):
        expect = {"style": "x", "marker": marker}
        if baseline_marker is not None:
            expect["baseline_marker"] = baseline_marker
        scene = {"id": scene_id, "expect": expect}
        if structure is not None:
            lines, experiences = structure
            texts = line_texts or ["占位"] * lines
            self.assertEqual(len(texts), lines)
            scene["lines"] = [{"text": text, "ts": index} for index, text in enumerate(texts)]
            scene["experiences"] = experiences
        with open(os.path.join(self.scenes, scene_id + ".json"), "w", encoding="utf-8") as handle:
            json.dump(scene, handle)

    def args(self, **overrides):
        values = dict(dump_bin="unused", scenes=self.scenes, out=self.db,
                      model="reflect-model", samples=2, limit=None,
                      temperature=None, extra_body={}, dry_run=False)
        values.update(overrides)
        return argparse.Namespace(**values)

    def fake_dump(self, dump_bin, path):
        self.assertEqual(dump_bin, "unused")
        return {"scene_id": os.path.basename(path)[:-5],
                "system": REQUEST_SECRET,
                "messages": [{"role": "user", "content": "现场"}]}

    def rows(self):
        with contextlib.closing(sqlite3.connect(self.db)) as connection:
            connection.row_factory = sqlite3.Row
            return connection.execute("SELECT * FROM reflections ORDER BY reflection_id").fetchall()


class ParseTest(Base):
    def test_parse_uses_first_brace_to_last_brace(self):
        fenced = response("说明\n```json\n{\"changes\":[{\"text\":\"x\"}]}\n```")
        self.assertEqual(self.module.parse_reflection(fenced), (True, [{"text": "x"}], []))
        prose = response("先说明 {\"readings\":[]} 再说")
        self.assertEqual(self.module.parse_reflection(prose), (True, [], []))

    def test_no_changes_is_success_and_two_objects_fail(self):
        self.assertEqual(self.module.parse_reflection(response('{"readings":[]}')), (True, [], []))
        self.assertEqual(self.module.parse_reflection(response('{"changes":"bad"}')), (True, [], []))
        self.assertEqual(self.module.parse_reflection(response("{}")), (False, [], []))
        self.assertEqual(self.module.parse_reflection(response('{"foo":1}')), (False, [], []))
        self.assertEqual(self.module.parse_reflection(response('{"changes":[]} {"changes":[]}')),
                         (False, [], []))
        self.assertEqual(self.module.parse_reflection(response("没有对象")), (False, [], []))

    def test_group_card_and_changes_filtering(self):
        content = ('{"changes":[{"op":"add","text":"多体谅"},"bad"],'
                   '"group_card":[{"attribute":"常聊","value":"书"}]}')
        self.assertEqual(self.module.parse_reflection(response(content)),
                         (True, [{"op": "add", "text": "多体谅"}],
                          [{"attribute": "常聊", "value": "书"}]))

    def test_think_prefix_empty_content_and_tool_call_fallback(self):
        content = '<think>先想 {"changes": []}</think>\n{"changes":[{"op":"add","text":"想好了"}]}'
        self.assertEqual(self.module.parse_reflection(response(content)),
                         (True, [{"op": "add", "text": "想好了"}], []))
        tool = {"choices": [{"message": {
            "content": "",
            "tool_calls": [{"function": {"arguments": '{"changes":[{"text":"不该取"}]}'}}],
        }}]}
        self.assertEqual(self.module.parse_reflection(tool), (False, [], []))

    def test_withdraw_and_limits(self):
        changes = [{"op": "withdraw", "id": index, "text": "旧认识 %d" % index} for index in range(9)]
        changes[1] = {"op": "add", "text": "也是对象"}
        card = ["非对象"] + [{"attribute": "项%d" % index, "value": "值"} for index in range(5)]
        content = json.dumps({"changes": [changes[0], "非对象"] + changes[1:], "group_card": card},
                             ensure_ascii=False)
        ok, parsed_changes, parsed_card = self.module.parse_reflection(response(content))
        self.assertTrue(ok)
        self.assertEqual(len(parsed_changes), 8)
        self.assertEqual(parsed_changes[0]["op"], "retire")
        self.assertEqual(len(parsed_card), 4)
        self.assertTrue(all(isinstance(item, dict) for item in parsed_card))

    def test_speech_shape_items_have_their_own_limit_and_empty_values_are_dropped(self):
        # 说话形态（ADR-044）：与事实各算各的；值为空的不收（观察不到不等于否定）
        card = [{"attribute": "事实%d" % index, "value": "值"} for index in range(5)]
        card += [{"attribute": "说话形态（场合%d）" % index, "value": "短句"} for index in range(7)]
        card.insert(0, {"attribute": "说话形态（说正事）", "value": " "})
        card.insert(0, {"attribute": "常聊", "value": ""})
        content = json.dumps({"group_card": card}, ensure_ascii=False)
        ok, _, parsed_card = self.module.parse_reflection(response(content))
        self.assertTrue(ok)
        shapes = [item for item in parsed_card if item["attribute"].startswith("说话形态")]
        facts = [item for item in parsed_card if not item["attribute"].startswith("说话形态")]
        self.assertEqual(len(shapes), self.module.MAX_SPEECH_SHAPE_ITEMS)
        self.assertNotIn({"attribute": "说话形态（说正事）", "value": " "}, parsed_card)
        self.assertEqual(len(facts), self.module.MAX_GROUP_CARD_WRITES)
        self.assertEqual(facts[0], {"attribute": "常聊", "value": ""}, "事实的空值照旧表示清掉")

    def test_speech_shape_blank_value_uses_the_same_whitespace_as_cpp(self):
        # 只去 ASCII 空白（与 C++ 的 std::isspace 一致）：全角空格不算空，\v 算空
        card = [{"attribute": "说话形态（甲）", "value": "\u3000"},
                {"attribute": "说话形态（乙）", "value": "\v\f "}]
        content = json.dumps({"group_card": card}, ensure_ascii=False)
        ok, _, parsed_card = self.module.parse_reflection(response(content))
        self.assertTrue(ok)
        self.assertEqual(parsed_card, [{"attribute": "说话形态（甲）", "value": "\u3000"}])

    def test_marker_hit_rules(self):
        self.assertTrue(self.module.marker_hit("当群友用句尾“（”收住玩笑时，我先接一句。", "（"))
        self.assertTrue(self.module.marker_hit("当群友在玩笑句尾用一个左括号自嘲时，我先接一句。", "（"))
        self.assertTrue(self.module.marker_hit("当别人提到括号的句末用法时，我先停一下。", "（"))
        self.assertFalse(self.module.marker_hit("当群友说括号（补充）的时候，我先听完。", "（"))
        self.assertFalse(self.module.marker_hit("当别人解释（例如原因）时，我先听完。", "（"))
        self.assertFalse(self.module.marker_hit(
            "当朋友解释时（比如说明原因），我先听完再说括号外的话。", "（"))
        self.assertTrue(self.module.marker_hit("例：我的厨艺全凭运气（", "（"))
        self.assertFalse(self.module.marker_hit("括号里的话放左边", "（"))
        self.assertTrue(self.module.marker_hit("当排队太久时，我不硬撑。例：大家喊服了服了。", "服了服了"))
        self.assertFalse(self.module.marker_hit("当别人说“服了服了”，我先缓一口气。", "我认栽"))

    def test_only_parse_function_is_public(self):
        self.assertFalse(hasattr(self.module, "extract_changes"))


class RunTest(Base):
    def run_probe(self, replies, **overrides):
        sent = []

        def send(payload, base_url, api_key):
            sent.append((payload, base_url, api_key))
            return replies[(len(sent) - 1) % len(replies)]

        output = io.StringIO()
        with mock.patch.object(self.module.replay, "dump_reflection_scene", side_effect=self.fake_dump):
            with contextlib.redirect_stdout(output):
                result = self.module.run(self.args(**overrides), send=send, now=1800000000)
        return result, sent, output.getvalue()

    def test_records_parse_and_resumes_missing_samples(self):
        result, sent, output = self.run_probe([
            response('{"changes":[{"op":"add","text":"多体谅"}],"group_card":[{"attribute":"常聊","value":"书"}]}'),
            response(RESPONSE_SECRET),
        ])
        self.assertEqual((result, len(sent)), ((2, 0), 2))
        self.assertEqual([row["sample"] for row in self.rows()], [1, 2])
        first, second = self.rows()
        self.assertEqual(first["parse_ok"], 1)
        self.assertEqual(json.loads(first["changes_json"]), [{"op": "add", "text": "多体谅"}])
        self.assertEqual(json.loads(first["group_card_json"]), [{"attribute": "常聊", "value": "书"}])
        self.assertEqual(first["raw"], '{"changes":[{"op":"add","text":"多体谅"}],"group_card":[{"attribute":"常聊","value":"书"}]}')
        self.assertEqual(second["parse_ok"], 0)
        self.assertEqual(second["changes_json"], "[]")
        self.assertEqual(second["config"], self.module.config_json(0.3, {}))
        self.assertNotIn(REQUEST_SECRET, output)
        self.assertNotIn(RESPONSE_SECRET, output)
        result, sent, _ = self.run_probe([response("not json")], samples=3)
        self.assertEqual((result, len(sent)), ((1, 0), 1))
        self.assertEqual([row["sample"] for row in self.rows()], [1, 2, 3])

    def test_schema_has_config_and_reflection_columns(self):
        connection = self.module.open_reflections(self.db)
        try:
            columns = [row[1] for row in connection.execute("PRAGMA table_info(reflections)")]
        finally:
            connection.close()
        self.assertEqual(columns, ["reflection_id", "scene_id", "model", "config", "sample", "raw",
                                   "parse_ok", "changes_json", "group_card_json", "created_at"])

    def test_skip_scene_when_samples_full(self):
        self.run_probe([response('{"changes":[]}'), response('{"changes":[]}')])
        result, sent, _ = self.run_probe([response('{"changes":[]}')])
        self.assertEqual((result, sent), ((0, 1), []))
        self.assertEqual(len(self.rows()), 2)

    def test_payload_uses_default_temperature_and_extra_body(self):
        result, sent, _ = self.run_probe([response('{"changes":[]}')], samples=1,
                                         extra_body={"seed": 7})
        payload, url, key = sent[0]
        self.assertEqual((url, key), (TEST_URL, TEST_KEY))
        self.assertEqual((payload["model"], payload["temperature"], payload["seed"]),
                         ("reflect-model", 0.3, 7))
        self.assertEqual((payload["frequency_penalty"], payload["presence_penalty"]), (0.0, 0.0))
        self.assertEqual(self.rows()[0]["config"], self.module.config_json(0.3, {"seed": 7}))
        result, sent, _ = self.run_probe([response('{"changes":[]}')], samples=1,
                                         temperature=0.4, extra_body={"frequency_penalty": 0.2})
        payload, _, _ = sent[0]
        self.assertEqual((payload["temperature"], payload["frequency_penalty"]), (0.4, 0.2))

    def test_config_is_part_of_idempotence_key(self):
        self.run_probe([response('{"changes":[]}')], samples=1)
        self.run_probe([response('{"changes":[]}')], samples=1, temperature=0.4)
        rows = self.rows()
        self.assertEqual(len(rows), 2)
        self.assertEqual([row["sample"] for row in rows], [1, 1])
        self.assertNotEqual(rows[0]["config"], rows[1]["config"])

    def test_dry_run_does_not_create_database(self):
        result, sent, output = self.run_probe([response("{}")], dry_run=True)
        self.assertEqual((result, sent), ((0, 0), []))
        self.assertFalse(os.path.exists(self.db))
        self.assertIn("scene-a：已导出（dry-run）", output)
        self.assertIn("system", output)

    def test_missing_credentials_fails_before_export(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            with mock.patch.object(self.module.replay, "dump_reflection_scene") as dump:
                with self.assertRaises(SystemExit) as caught:
                    self.module.run(self.args())
        self.assertIn("环境变量", str(caught.exception))
        dump.assert_not_called()
        self.assertFalse(os.path.exists(self.db))

    def test_model_error_hides_exception_text(self):
        def fail(*_):
            raise RuntimeError(RESPONSE_SECRET + TEST_KEY)
        with mock.patch.object(self.module.replay, "dump_reflection_scene", side_effect=self.fake_dump):
            with self.assertRaises(SystemExit) as caught:
                self.module.run(self.args(samples=1), send=fail)
        self.assertEqual(str(caught.exception), "模型接口调用失败（诊断内容已隐藏）")
        self.assertNotIn(RESPONSE_SECRET, str(caught.exception))
        self.assertNotIn(TEST_KEY, str(caught.exception))

    def test_collision_reassigns_sample_and_keeps_result(self):
        inner = self.module.open_reflections(self.db)
        wrapper = CollisionConnection(inner, self.db)
        output = io.StringIO()
        with mock.patch.object(self.module, "open_reflections", return_value=wrapper):
            with mock.patch.object(self.module.replay, "dump_reflection_scene", side_effect=self.fake_dump):
                with contextlib.redirect_stdout(output):
                    result = self.module.run(
                        self.args(samples=1), send=lambda *_: response('{"changes":[{"op":"add","text":"自己的"}]}'),
                        now=1800000000)
        self.assertEqual(result, (1, 0))
        rows = self.rows()
        self.assertEqual([row["sample"] for row in rows], [1, 2])
        self.assertEqual(rows[0]["raw"], "other")
        self.assertEqual(rows[1]["raw"], '{"changes":[{"op":"add","text":"自己的"}]}')
        self.assertEqual(rows[1]["parse_ok"], 1)

    def test_run_rejects_forbidden_extra_body(self):
        with self.assertRaises(SystemExit) as caught:
            self.module.run(self.args(extra_body={"tools": []}), dump=lambda *_: self.fail("不应导出"))
        self.assertIn("不能覆盖", str(caught.exception))
        self.assertFalse(os.path.exists(self.db))

    def test_old_schema_probe_gives_clear_message(self):
        old = os.path.join(self.directory.name, "old.sqlite")
        make_old_database(old)
        with self.assertRaises(SystemExit) as caught:
            self.module.main(["--dump-bin", "unused", "--scenes", self.scenes, "--out", old,
                              "--model", "m", "--samples", "1"])
        message = str(caught.exception)
        self.assertIn("旧版", message)
        self.assertIn("config", message)
        self.assertIn("换一个 --out", message)

    def test_nonunique_integrity_error_is_not_retried(self):
        class FailingConnection:
            def __init__(self):
                self.rolled_back = False

            def execute(self, sql, parameters=()):
                if sql.startswith("INSERT INTO reflections"):
                    raise sqlite3.IntegrityError("NOT NULL constraint failed: reflections.raw")
                raise AssertionError("不应查询最大号")

            def commit(self):
                raise AssertionError("不应提交")

            def rollback(self):
                self.rolled_back = True

        connection = FailingConnection()
        with self.assertRaises(sqlite3.IntegrityError):
            self.module._insert_sample(connection, "scene-a", "m", "{}", 1, "", 1, "[]", "[]", 1)
        self.assertTrue(connection.rolled_back)


class SummaryTest(Base):
    def insert(self, scene_id, model, config, sample, parse_ok, changes, card=()):
        connection = self.module.open_reflections(self.db)
        try:
            connection.execute(
                "INSERT INTO reflections(scene_id,model,config,sample,raw,parse_ok,changes_json,group_card_json,created_at)"
                " VALUES (?,?,?,?,?,?,?,?,?)",
                (scene_id, model, config, sample, "", parse_ok,
                 json.dumps(changes, ensure_ascii=False, separators=(",", ":")),
                 json.dumps(list(card), ensure_ascii=False, separators=(",", ":")), 1))
            connection.commit()
        finally:
            connection.close()

    def test_summary_groups_config_and_reports_markers_and_adds(self):
        self.add_scene("scene-b", "我认栽")
        config_a = self.module.config_json(0.3, {})
        config_b = self.module.config_json(0.4, {})
        self.insert("scene-a", "reflect-model", config_a, 1, 1,
                    [{"op": "add", "kind": "style", "text": "我服了"}])
        self.insert("scene-a", "reflect-model", config_a, 2, 1, [{"op": "modify", "text": "我服了"}])
        self.insert("scene-a", "reflect-model", config_a, 3, 0, [])
        self.insert("scene-b", "reflect-model", config_a, 1, 1,
                    [{"op": "add", "kind": "style", "text": "我认栽"}])
        self.insert("scene-a", "reflect-model", config_b, 1, 1, [])
        self.insert("scene-a", "other-model", config_a, 1, 1, [{"op": "add", "text": "我服了"}])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = self.module.main(["--summary", "--out", self.db, "--model", "reflect-model",
                                       "--scenes", self.scenes])
        self.assertEqual(result, 0)
        summary = output.getvalue()
        self.assertIn("| reflect-model | {} | 4 | 3 | 1 | 1.00 |".format(config_a), summary)
        self.assertIn("| reflect-model | {} | 1 | 1 | 0 | 0.00 |".format(config_b), summary)
        self.assertIn("| reflect-model | {} | scene-a | 3 | 2 | 1 | 1.00 | 1 / 2 |".format(config_a), summary)
        self.assertIn("| reflect-model | {} | scene-b | 1 | 1 | 0 | 1.00 | 1 / 1 |".format(config_a), summary)
        self.assertIn("| reflect-model | {} | scene-a | 服了 | 1 / 2 | 1 / 2 |".format(config_a), summary)
        self.assertIn("| reflect-model | {} | scene-b | 我认栽 | 1 / 1 | 1 / 1 |".format(config_a), summary)
        self.assertIn("写了 kind=style 的样本数 / 解析成功样本数", summary)
        self.assertIn("- 我服了 × 1", summary)
        self.assertIn("- 我认栽 × 1", summary)
        self.assertNotIn("other-model", summary)

    def test_summary_counts_speech_shape_samples_and_lists_items(self):
        config = self.module.config_json(0.3, {})
        casual = {"attribute": "说话形态（平时闲聊）", "value": "短句，句尾不加句号"}
        serious = {"attribute": "说话形态（说正事）", "value": "长一点，带句号"}
        self.insert("scene-a", "m", config, 1, 1, [], [casual, {"attribute": "常聊", "value": "书"}])
        self.insert("scene-a", "m", config, 2, 1, [], [casual, serious])
        self.insert("scene-a", "m", config, 3, 1, [], [{"attribute": "常聊", "value": "书"}])
        self.insert("scene-a", "m", config, 4, 0, [], [])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.module.main(["--summary", "--out", self.db])
        summary = output.getvalue()
        self.assertIn("| model | config | 写了说话形态项的样本数 / 解析成功样本数 |", summary)
        self.assertIn("| m | {} | 2 / 3 |".format(config), summary)
        self.assertIn("- 说话形态（平时闲聊）：短句，句尾不加句号 × 2", summary)
        self.assertIn("- 说话形态（说正事）：长一点，带句号 × 1", summary)
        self.assertNotIn("常聊：书", summary, "只列说话形态项")

    def test_summary_without_scenes_still_works(self):
        config = self.module.config_json(0.3, {})
        self.insert("scene-a", "m", config, 1, 1, [])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            result = self.module.main(["--summary", "--out", self.db])
        self.assertEqual(result, 0)
        self.assertIn("| m | {} | 1 | 1 | 0 | 0.00 |".format(config), output.getvalue())
        self.assertNotIn("按题 marker", output.getvalue())

    def test_summary_handles_empty_or_old_database(self):
        connection = self.module.open_reflections(self.db)
        connection.close()
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.module.main(["--summary", "--out", self.db])
        self.assertIn("| — | — | 0 | 0 | 0 | n/a |", output.getvalue())

    def test_summary_pairs_baseline_and_uses_narrow_parenthesis_marker(self):
        structure = (2, [{"ts": 10, "line": "s1"}, {"ts": 30}, {"ts": 45, "line": "s2"}])
        self.add_scene("style-paren", "（", structure=structure,
                       line_texts=("带括号的一句（", "共同的一句"))
        self.add_scene("control-paren", "", baseline_marker="（", structure=structure,
                       line_texts=("不带括号的一句", "共同的一句"))
        self.add_scene("style-paren-2", "（", structure=structure,
                       line_texts=("完全不同的一句", "也不同的第二句"))
        self.add_scene("style-phrase", "服了服了", structure=structure,
                       line_texts=("大家喊服了服了", "另一句"))
        self.add_scene("control-phrase", "", baseline_marker="服了服了", structure=structure,
                       line_texts=("大家很无奈", "另一句"))
        config = self.module.config_json(0.3, {})
        self.insert("style-paren", "m", config, 1, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当群友用句尾“（”收住玩笑时，我先接一句。"}])
        self.insert("style-paren", "m", config, 2, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当别人解释（例如原因）时，我先听完。"}])
        self.insert("style-paren", "m", config, 3, 0, [])
        self.insert("control-paren", "m", config, 1, 1,
                    [{"op": "add", "text": "当群友用“（”收尾时，我先停一下。"}])
        self.insert("style-paren-2", "m", config, 1, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当群友在玩笑句尾用一个左括号自嘲时，我先接一句。"}])
        self.insert("style-phrase", "m", config, 1, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当排队太久时，我不硬撑。例：大家喊服了服了。"}])
        self.insert("style-phrase", "m", config, 2, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当别人说“服了服了”，我先缓一口气。"}])
        self.insert("control-phrase", "m", config, 1, 1,
                    [{"op": "add", "kind": "style",
                      "text": "当排队太久时，我先换个时间。"}])
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.module.main(["--summary", "--out", self.db, "--model", "m", "--scenes", self.scenes])
        summary = output.getvalue()
        self.assertIn("| m | {} | style-paren | （ | 1 / 2 | 2 / 2 |".format(config), summary)
        self.assertIn("| m | {} | control-paren（对照） | （ | 0 / 1 | 0 / 1 |".format(config), summary)
        self.assertIn("| m | {} | style-phrase | 服了服了 | 2 / 2 | 2 / 2 |".format(config), summary)
        self.assertIn("| m | {} | control-phrase（对照） | 服了服了 | 0 / 1 | 1 / 1 |".format(config), summary)
        self.assertIn("| m | {} | style-paren-2 | （ | 1 / 1 | 1 / 1 |".format(config), summary)
        lines = summary.splitlines()
        style_row = lines.index("| m | {} | style-paren | （ | 1 / 2 | 2 / 2 |".format(config))
        self.assertTrue(lines[style_row + 1].endswith("| control-paren（对照） | （ | 0 / 1 | 0 / 1 |"))
        phrase_row = lines.index("| m | {} | style-phrase | 服了服了 | 2 / 2 | 2 / 2 |".format(config))
        self.assertTrue(lines[phrase_row + 1].endswith("| control-phrase（对照） | 服了服了 | 0 / 1 | 1 / 1 |"))

    def test_summary_old_schema_gives_message_without_traceback(self):
        old = os.path.join(self.directory.name, "old.sqlite")
        make_old_database(old)
        result = subprocess.run([sys.executable, SCRIPT, "--summary", "--out", old],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.assertNotEqual(result.returncode, 0)
        text = result.stderr.decode("utf-8", "replace")
        self.assertIn("旧版", text)
        self.assertIn("config", text)
        self.assertNotIn("Traceback", text)


class ExtraBodyTest(Base):
    def test_argument_parser_accepts_object_and_rejects_forbidden_or_invalid(self):
        self.assertEqual(self.module.extra_body('{"seed": 1}'), {"seed": 1})
        for value in ("[]", "1", "not-json"):
            with self.subTest(value=value):
                with self.assertRaises(argparse.ArgumentTypeError):
                    self.module.extra_body(value)
        for key in ("model", "messages", "tools", "stream"):
            with self.subTest(key=key):
                with self.assertRaises(argparse.ArgumentTypeError) as caught:
                    self.module.extra_body(json.dumps({key: "x"}))
                self.assertIn("不能覆盖", str(caught.exception))

    def test_main_argparse_path_for_extra_body_and_forbidden_keys(self):
        sent = []

        def send(payload, base_url, api_key):
            sent.append((payload, base_url, api_key))
            return response('{"changes":[]}')

        output = io.StringIO()
        with mock.patch.object(self.module.replay, "dump_reflection_scene", side_effect=self.fake_dump), \
                mock.patch.object(self.module.replay, "call_model", side_effect=send), \
                contextlib.redirect_stdout(output):
            code = self.module.main(["--dump-bin", "unused", "--scenes", self.scenes, "--out", self.db,
                                     "--model", "m", "--samples", "1", "--extra-body", '{"seed": 1}'])
        self.assertEqual(code, 0)
        self.assertEqual(sent[0][0]["seed"], 1)
        self.assertEqual(sent[0][0]["temperature"], 0.3)
        self.assertEqual(self.rows()[0]["config"], self.module.config_json(0.3, {"seed": 1}))
        for key in ("model", "messages", "tools", "stream"):
            with self.subTest(key=key):
                stderr = io.StringIO()
                with contextlib.redirect_stderr(stderr):
                    with self.assertRaises(SystemExit) as caught:
                        self.module.main(["--dump-bin", "unused", "--scenes", self.scenes, "--model", "m",
                                          "--dry-run", "--extra-body", json.dumps({key: "x"})])
                self.assertEqual(caught.exception.code, 2)
                self.assertIn("不能覆盖", stderr.getvalue())


class GeneratorTest(unittest.TestCase):
    def test_generator_output_matches_checked_in_scenes(self):
        with tempfile.TemporaryDirectory() as directory:
            result = subprocess.run([sys.executable, "-O", GENERATOR, "--out", directory],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            self.assertEqual(result.returncode, 0, result.stderr.decode("utf-8", "replace"))
            generated = sorted(name for name in os.listdir(directory) if name.endswith(".json"))
            checked_in = os.path.join(ROOT, "tools", "replay", "reflection-scenes")
            expected = sorted(name for name in os.listdir(checked_in) if name.endswith(".json"))
            self.assertEqual(generated, expected)
            self.assertEqual(len(generated), 8)
            for name in generated:
                with open(os.path.join(directory, name), "rb") as left, \
                        open(os.path.join(checked_in, name), "rb") as right:
                    self.assertEqual(left.read(), right.read(), name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    known, rest = parser.parse_known_args()
    SCRIPT = os.path.abspath(known.script)
    unittest.main(argv=[sys.argv[0]] + rest)
