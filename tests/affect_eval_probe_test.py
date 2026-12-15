#!/usr/bin/env python3
"""第一步探针的回归测试：假的导出与发送器，只使用临时回放库，不联网。

既可直接由 unittest 加载，也可按现有 CMake 约定用 --script 指定被测脚本。
"""

import argparse
import contextlib
import importlib.util
import io
import json
import os
import sqlite3
import stat
import sys
import tempfile
import unittest
from unittest import mock

SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                      "scripts", "affect_eval", "probe.py")
REQUEST_SECRET = "不应输出的请求正文"
RESPONSE_SECRET = "不应输出的回应正文"
TEST_KEY = "secret-probe-test-key"
TEST_URL = "https://probe.invalid/v1"


def request(scene_id="scene-a"):
    return {
        "scene_id": scene_id,
        "system": REQUEST_SECRET,
        "messages": [{"role": "user", "content": "[你的认识]\n认识内容\n\n" + REQUEST_SECRET}],
        "tools": [{"type": "function", "function": {"name": name, "parameters": {}}}
                  for name in ("group_say", "leave_topic", "recall_context",
                               "klein_web_search", "klein_web_fetch")],
        "sampling": {"temperature": 0.8, "frequency_penalty": 0.2, "presence_penalty": 0.0},
    }


def response(*calls, content=None):
    return {"choices": [{"message": {
        "content": content,
        "tool_calls": [{"type": "function", "function": {
            "name": name, "arguments": json.dumps(arguments, ensure_ascii=False)}}
            for name, arguments in calls],
    }}]}


def load_module(path):
    sys.dont_write_bytecode = True
    spec = importlib.util.spec_from_file_location("affect_eval_probe", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class Base(unittest.TestCase):
    def setUp(self):
        self.probe = load_module(SCRIPT)
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.db = os.path.join(self.directory.name, "replay.sqlite")
        self.scenes = os.path.join(self.directory.name, "scenes")
        os.mkdir(self.scenes)
        self.add_scene("scene-a")
        environment = mock.patch.dict(os.environ, {
            self.probe.replay.ENV_BASE_URL: TEST_URL,
            self.probe.replay.ENV_API_KEY: TEST_KEY,
        })
        environment.start()
        self.addCleanup(environment.stop)

    def add_scene(self, scene_id):
        with open(os.path.join(self.scenes, scene_id + ".json"), "w", encoding="utf-8") as handle:
            json.dump({"id": scene_id}, handle)

    def args(self, **overrides):
        options = dict(dump_bin="unused-dumper", scenes=self.scenes, out=self.db,
                       model="m", temperature=None, variant="base", samples=5,
                       limit=None, dry_run=False)
        options.update(overrides)
        return argparse.Namespace(**options)

    def fake_dump(self, dump_bin, path, web_tools=False):
        self.assertEqual(dump_bin, "unused-dumper")
        self.assertTrue(web_tools, "探针始终请求联网工具定义")
        return request(os.path.basename(path)[:-5])

    def run_with(self, replies=None, **overrides):
        sent = []
        replies = [{}] if replies is None else replies

        def send(payload, base_url, api_key):
            sent.append((payload, base_url, api_key))
            return replies[(len(sent) - 1) % len(replies)]

        output = io.StringIO()
        with mock.patch.object(self.probe.replay, "dump_scene", side_effect=self.fake_dump):
            with contextlib.redirect_stdout(output):
                result = self.probe.run(self.args(**overrides), send=send, now=1800000000)
        return result, sent, output.getvalue()

    def rows(self):
        with contextlib.closing(sqlite3.connect(self.db)) as connection:
            connection.row_factory = sqlite3.Row
            return connection.execute("SELECT * FROM probes ORDER BY probe_id").fetchall()

    def seed(self, rows):
        connection = self.probe.open_probes(self.db)
        try:
            for scene_id, variant, model, sample, action in rows:
                connection.execute(
                    "INSERT INTO probes (scene_id, variant, model, sample, first_action, tools_called,"
                    " text, created_at) VALUES (?,?,?,?,?,?,?,?)",
                    (scene_id, variant, model, sample, action, "[]", RESPONSE_SECRET, 1))
            connection.commit()
        finally:
            connection.close()

    def cli(self, *arguments):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = self.probe.main(list(arguments))
        self.assertEqual(code, 0)
        return output.getvalue()


class ResponseTest(Base):
    def test_lookup_for_both_web_tools(self):
        for name in ("klein_web_search", "klein_web_fetch"):
            with self.subTest(name=name):
                self.assertEqual(self.probe.parse_response(response((name, {}))),
                                 ("lookup", [name], ""))

    def test_say_for_group_text_and_leave_final_text(self):
        for name, arguments in (("group_say", {"text": "  接话  "}),
                                ("leave_topic", {"final_text": "  接话  "})):
            with self.subTest(name=name):
                self.assertEqual(self.probe.parse_response(response((name, arguments))),
                                 ("say", [name], "接话"))

    def test_recall_without_spoken_text(self):
        self.assertEqual(self.probe.parse_response(response(("recall_context", {}))),
                         ("recall", ["recall_context"], ""))

    def test_silent_includes_direct_content_unknown_tools_and_empty_speech(self):
        for answer in ({}, {"choices": []}, {"choices": [{"message": None}]},
                       response(content=RESPONSE_SECRET), response(("unknown", {})),
                       response(("group_say", {"text": " \n "})),
                       response(("leave_topic", {"final_text": ""}))):
            with self.subTest(answer=answer):
                action, _, text = self.probe.parse_response(answer)
                self.assertEqual((action, text), ("silent", ""))

    def test_lookup_wins_over_say_and_recall_in_either_order(self):
        calls = [("group_say", {"text": "接话"}), ("recall_context", {}), ("klein_web_search", {})]
        for order in (calls, list(reversed(calls))):
            with self.subTest(order=order):
                action, _, text = self.probe.parse_response(response(*order))
                self.assertEqual((action, text), ("lookup", "接话"))

    def test_say_wins_over_recall_in_either_order(self):
        calls = [("recall_context", {}), ("group_say", {"text": "接话"})]
        for order in (calls, list(reversed(calls))):
            with self.subTest(order=order):
                self.assertEqual(self.probe.parse_response(response(*order))[0], "say")

    def test_blank_speech_does_not_override_recall(self):
        answer = response(("group_say", {"text": ""}), ("recall_context", {}))
        self.assertEqual(self.probe.parse_response(answer)[0], "recall")

    def test_tools_preserve_all_names_order_and_duplicates(self):
        names = ["recall_context", "klein_web_fetch", "group_say", "klein_web_fetch", "unknown"]
        answer = response(*[(name, {}) for name in names])
        self.assertEqual(self.probe.parse_response(answer), ("lookup", names, ""))

    def test_only_the_first_choice_is_examined(self):
        answer = response(content=RESPONSE_SECRET)
        answer["choices"].extend(response(("klein_web_search", {}))["choices"])
        self.assertEqual(self.probe.parse_response(answer), ("silent", [], ""))

    def test_invalid_arguments_do_not_hide_the_tool_name(self):
        answer = response(("klein_web_search", {}))
        answer["choices"][0]["message"]["tool_calls"][0]["function"]["arguments"] = "非法 JSON"
        self.assertEqual(self.probe.parse_response(answer), ("lookup", ["klein_web_search"], ""))


class RunTest(Base):
    def test_two_then_five_adds_only_three_with_continuous_numbers(self):
        result, sent, _ = self.run_with(samples=2)
        self.assertEqual((result, len(sent)), ((2, 0), 2))
        result, sent, _ = self.run_with(samples=5)
        self.assertEqual((result, len(sent)), ((3, 0), 3))
        self.assertEqual([row["sample"] for row in self.rows()], [1, 2, 3, 4, 5])
        result, sent, _ = self.run_with(samples=5)
        self.assertEqual((result, sent), ((0, 1), []))

    def test_existing_count_controls_top_up_and_max_controls_number(self):
        self.seed([("scene-a", "base", "m", 2, "silent"),
                   ("scene-a", "base", "m", 8, "silent")])
        result, sent, _ = self.run_with(samples=5)
        self.assertEqual((result, len(sent)), ((3, 0), 3))
        self.assertEqual([row["sample"] for row in self.rows()], [2, 8, 9, 10, 11])
        result, sent, _ = self.run_with(samples=1)
        self.assertEqual((result, sent), ((0, 1), []))

    def test_scene_variant_and_model_have_independent_targets(self):
        self.add_scene("scene-b")
        self.run_with(samples=1)
        result, sent, _ = self.run_with(samples=2, variant="no_knowledge")
        self.assertEqual((result, len(sent)), ((4, 0), 4))
        result, sent, _ = self.run_with(samples=1, model="other")
        self.assertEqual((result, len(sent)), ((2, 0), 2))
        self.assertEqual(len(self.rows()), 8)

    def test_persists_first_action_order_spoken_text_and_timestamp(self):
        answer = response(("recall_context", {}), ("group_say", {"text": RESPONSE_SECRET}),
                          ("klein_web_search", {}), ("klein_web_fetch", {}))
        _, sent, output = self.run_with([answer], samples=1)
        row = self.rows()[0]
        self.assertEqual((row["scene_id"], row["variant"], row["model"], row["sample"],
                          row["first_action"], row["text"], row["created_at"]),
                         ("scene-a", "base", "m", 1, "lookup", RESPONSE_SECRET, 1800000000))
        self.assertEqual(json.loads(row["tools_called"]),
                         ["recall_context", "group_say", "klein_web_search", "klein_web_fetch"])
        self.assertEqual(len(sent), 1, "只请求第一步，不执行工具或继续请求")
        self.assertNotIn(REQUEST_SECRET, output)
        self.assertNotIn(RESPONSE_SECRET, output)

    def test_payload_reuses_variant_sampling_and_environment(self):
        _, sent, _ = self.run_with(samples=1, variant="no_knowledge", temperature=0.4)
        payload, base_url, api_key = sent[0]
        self.assertEqual((base_url, api_key), (TEST_URL, TEST_KEY))
        self.assertEqual(payload["messages"][0], {"role": "system", "content": REQUEST_SECRET})
        self.assertNotIn("[你的认识]", payload["messages"][1]["content"])
        self.assertEqual((payload["model"], payload["temperature"], payload["frequency_penalty"]),
                         ("m", 0.4, 0.2))
        self.assertNotIn("presence_penalty", payload)
        self.assertEqual(self.probe.function_names(payload["tools"]),
                         self.probe.function_names(request()["tools"]))
        _, sent, _ = self.run_with(samples=1, model="default-sampling")
        self.assertEqual(sent[0][0]["temperature"], 0.8)

    def test_failure_keeps_committed_samples_and_resume_only_fills_the_rest(self):
        sent = mock.Mock(side_effect=[response(("group_say", {"text": RESPONSE_SECRET})),
                                      RuntimeError(RESPONSE_SECRET + TEST_KEY)])
        output = io.StringIO()
        with mock.patch.object(self.probe.replay, "dump_scene", side_effect=self.fake_dump):
            with contextlib.redirect_stdout(output), self.assertRaises(SystemExit) as caught:
                self.probe.run(self.args(samples=3), send=sent)
        self.assertEqual([row["sample"] for row in self.rows()], [1])
        self.assertNotIn(RESPONSE_SECRET, str(caught.exception) + output.getvalue())
        self.assertNotIn(TEST_KEY, str(caught.exception) + output.getvalue())
        result, sent_again, _ = self.run_with(samples=3)
        self.assertEqual((result, len(sent_again)), ((2, 0), 2))
        self.assertEqual([row["sample"] for row in self.rows()], [1, 2, 3])

    def test_environment_and_request_are_not_saved_and_new_file_is_private(self):
        _, _, output = self.run_with(samples=1)
        with open(self.db, "rb") as handle:
            raw = handle.read()
        for secret in (TEST_KEY, TEST_URL, REQUEST_SECRET):
            self.assertNotIn(secret.encode("utf-8"), raw)
            self.assertNotIn(secret, output)
        self.assertEqual(stat.S_IMODE(os.stat(self.db).st_mode), 0o600)

    def test_limit_uses_sorted_scene_files(self):
        self.add_scene("scene-z")
        self.add_scene("scene-b")
        result, sent, _ = self.run_with(samples=2, limit=2)
        self.assertEqual((result, len(sent)), ((4, 0), 4))
        self.assertEqual([row["scene_id"] for row in self.rows()],
                         ["scene-a", "scene-a", "scene-b", "scene-b"])

    def test_missing_environment_matches_replay_and_does_not_export_or_write(self):
        for missing in (self.probe.replay.ENV_BASE_URL, self.probe.replay.ENV_API_KEY):
            with self.subTest(missing=missing), mock.patch.dict(os.environ):
                os.environ.pop(missing, None)
                with mock.patch.object(self.probe.replay, "dump_scene") as dump:
                    with self.assertRaises(SystemExit) as caught:
                        self.probe.run(self.args())
                self.assertEqual(str(caught.exception),
                                 "要发真实请求，先设环境变量 {} 与 {}（不要写进文件）；只想看请求用 --dry-run"
                                 .format(self.probe.replay.ENV_BASE_URL, self.probe.replay.ENV_API_KEY))
                dump.assert_not_called()
                self.assertFalse(os.path.exists(self.db))

    def test_export_error_never_discloses_stderr(self):
        error = SystemExit("导出失败：" + REQUEST_SECRET + RESPONSE_SECRET + TEST_KEY)
        with mock.patch.object(self.probe.replay, "dump_scene", side_effect=error):
            with self.assertRaises(SystemExit) as caught:
                self.probe.run(self.args(dry_run=True))
        self.assertEqual(str(caught.exception), "场景导出失败（诊断内容已隐藏）")
        self.assertFalse(os.path.exists(self.db))


class SummaryTest(Base):
    def test_summary_counts_distinct_scenes_actions_variants_and_models(self):
        self.seed([
            ("scene-a", "base", "m", 1, "lookup"), ("scene-a", "base", "m", 2, "say"),
            ("scene-b", "base", "m", 1, "recall"), ("scene-b", "base", "m", 2, "silent"),
            ("scene-a", "base", "other", 1, "say"),
            ("scene-a", "no_knowledge", "m", 1, "lookup"),
        ])
        connection = self.probe.replay.evallib.open_readonly(self.db)
        self.addCleanup(connection.close)
        text = self.probe.summarize(connection)
        self.assertIn("| base | m | 2 | 4 | 1 | 25.0%（1/4） | 1 | 1 | 1 |", text)
        self.assertIn("| base | other | 1 | 1 | 0 | 0.0%（0/1） | 1 | 0 | 0 |", text)
        self.assertIn("| no_knowledge | m | 1 | 1 | 1 | 100.0%（1/1） | 0 | 0 | 0 |", text)
        self.assertIn("| base | m | scene-a | 2 | 1 | 1 | 0 | 0 |", text)
        self.assertIn("| base | m | scene-b | 2 | 0 | 0 | 1 | 1 |", text)
        self.assertNotIn(RESPONSE_SECRET, text)

    def test_empty_summary_is_zero_and_n_a(self):
        connection = self.probe.open_probes(self.db)
        self.addCleanup(connection.close)
        text = self.probe.summarize(connection)
        self.assertIn("| — | — | 0 | 0 | 0 | n/a | 0 | 0 | 0 |", text)
        self.assertIn("| — | — | — | 0 | 0 | 0 | 0 | 0 |", text)

    def test_summary_needs_only_out_is_readonly_and_never_calls_export_or_model(self):
        self.seed([("scene-a", "base", "m", 1, "say")])
        with open(self.db, "rb") as handle:
            before = handle.read()
        with mock.patch.dict(os.environ):
            os.environ.pop(self.probe.replay.ENV_BASE_URL, None)
            os.environ.pop(self.probe.replay.ENV_API_KEY, None)
            with mock.patch.object(self.probe.replay, "dump_scene") as dump:
                with mock.patch.object(self.probe.replay, "call_model") as send:
                    text = self.cli("--summary", "--out", self.db)
        dump.assert_not_called()
        send.assert_not_called()
        self.assertIn("| base | m | 1 | 1 | 0 | 0.0%（0/1） | 1 | 0 | 0 |", text)
        self.assertNotIn(RESPONSE_SECRET, text)
        with open(self.db, "rb") as handle:
            self.assertEqual(handle.read(), before)

    def test_summary_of_old_replay_does_not_create_probe_table(self):
        self.probe.replay.open_replay(self.db).close()
        self.assertIn("n/a", self.cli("--summary", "--out", self.db))
        with contextlib.closing(sqlite3.connect(self.db)) as connection:
            tables = {row[0] for row in connection.execute("SELECT name FROM sqlite_master WHERE type='table'")}
        self.assertNotIn("probes", tables)
        self.assertTrue({"pairs", "verdicts", "notes"}.issubset(tables))

    def test_summary_of_missing_file_does_not_create_it(self):
        with self.assertRaises(SystemExit):
            self.cli("--summary", "--out", self.db)
        self.assertFalse(os.path.exists(self.db))


class CliTest(Base):
    def test_cli_dry_run_lists_tools_needs_no_environment_and_never_writes(self):
        unused_parent = os.path.join(self.directory.name, "must-not-be-created")
        out = os.path.join(unused_parent, "replay.sqlite")
        with mock.patch.dict(os.environ):
            os.environ.pop(self.probe.replay.ENV_BASE_URL, None)
            os.environ.pop(self.probe.replay.ENV_API_KEY, None)
            with mock.patch.object(self.probe.replay, "dump_scene", side_effect=self.fake_dump):
                with mock.patch.object(self.probe.replay, "call_model") as send:
                    text = self.cli("--dump-bin", "unused-dumper", "--scenes", self.scenes,
                                    "--model", "m", "--out", out, "--dry-run")
                    text_without_out = self.cli("--dump-bin", "unused-dumper", "--scenes", self.scenes,
                                                "--model", "m", "--dry-run")
        send.assert_not_called()
        self.assertEqual(text, text_without_out)
        for name in self.probe.function_names(request()["tools"]):
            self.assertIn(name, text)
        for secret in (REQUEST_SECRET, RESPONSE_SECRET, TEST_KEY, TEST_URL):
            self.assertNotIn(secret, text)
        self.assertFalse(os.path.exists(unused_parent))
        self.assertFalse(os.path.exists(self.db))

    def test_cli_defaults_are_base_and_five_samples(self):
        with mock.patch.object(self.probe.replay, "dump_scene", side_effect=self.fake_dump):
            with mock.patch.object(self.probe.replay, "call_model", return_value={}) as send:
                self.cli("--dump-bin", "unused-dumper", "--scenes", self.scenes,
                         "--out", self.db, "--model", "m")
        self.assertEqual(send.call_count, 5)
        self.assertEqual([(row["variant"], row["sample"]) for row in self.rows()],
                         [("base", number) for number in range(1, 6)])

    def test_cli_rejects_nonpositive_counts_and_missing_required_options(self):
        for arguments in (["--summary"], ["--dry-run"], ["--samples", "0"],
                          ["--samples", "-1"], ["--limit", "0"], ["--variant", "unknown"]):
            with self.subTest(arguments=arguments), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as caught:
                    self.probe.main(arguments)
                self.assertEqual(caught.exception.code, 2)
        self.assertFalse(os.path.exists(self.db))

    def test_cli_unexpected_error_hides_exception_body(self):
        with mock.patch.object(self.probe, "run", side_effect=ValueError(REQUEST_SECRET + TEST_KEY)):
            with self.assertRaises(SystemExit) as caught:
                self.cli("--dump-bin", "unused-dumper", "--scenes", self.scenes,
                         "--out", self.db, "--model", "m")
        self.assertEqual(str(caught.exception), "探针失败：ValueError")


class DumpCompatibilityTest(Base):
    def test_old_dump_command_is_unchanged_and_web_tools_is_opt_in(self):
        commands = []

        def dump(command, **options):
            commands.append(command)
            self.assertEqual(options, {"stdout": self.probe.replay.subprocess.DEVNULL,
                                       "stderr": self.probe.replay.subprocess.PIPE})
            with open(command[2], "w", encoding="utf-8") as handle:
                json.dump(request(), handle)
            return argparse.Namespace(returncode=0, stderr=b"")

        with mock.patch.object(self.probe.replay.subprocess, "run", side_effect=dump):
            self.assertEqual(self.probe.replay.dump_scene("dumper", "scene.json"), request())
            self.assertEqual(self.probe.replay.dump_scene("dumper", "scene.json", web_tools=True), request())
        self.assertEqual(commands[0][:2], ["dumper", "scene.json"])
        self.assertEqual(len(commands[0]), 3)
        self.assertEqual(commands[1][:2], ["dumper", "scene.json"])
        self.assertEqual(commands[1][3:], ["--web-tools"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--script", default=SCRIPT)
    args, remaining = parser.parse_known_args()
    SCRIPT = args.script
    unittest.main(argv=[sys.argv[0], *remaining])
