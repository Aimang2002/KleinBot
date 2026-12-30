#!/usr/bin/env python3
"""对着编出来的 kleinbot_console 走一遍真实的输入输出，模型是本机的假服务。"""

import argparse
import json
import os
import signal
import sqlite3
import subprocess
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

CONSOLE = None
CONFIG_EXAMPLE = None
TIMEOUT = 60


class FakeModel:
    """第 n 次请求回“回复n”。status 不是 200 时报错；hold 没放开之前不回答。"""

    def __init__(self):
        self.requests = []
        self.status = 200
        self.arrived = threading.Event()
        self.hold = threading.Event()
        self.hold.set()
        model = self

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                body = self.rfile.read(int(self.headers["Content-Length"]))
                model.requests.append(json.loads(body))
                number = len(model.requests)
                model.arrived.set()
                model.hold.wait(TIMEOUT)
                answer = {
                    "choices": [
                        {"finish_reason": "stop", "message": {"role": "assistant", "content": f"回复{number}"}}
                    ]
                }
                payload = json.dumps(answer if model.status == 200 else {"error": {"message": "坏了"}}).encode()
                try:
                    self.send_response(model.status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                except OSError:
                    pass  # 对方中途退出

            def log_message(self, *_):
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.url = f"http://127.0.0.1:{self.server.server_port}/v1/chat/completions"

    def close(self):
        self.hold.set()
        self.server.shutdown()
        self.server.server_close()


class ConsoleDialogueTest(unittest.TestCase):
    def setUp(self):
        self.model = FakeModel()
        self.addCleanup(self.model.close)
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.deployment = self.root / "bot"
        (self.deployment / "source/Model").mkdir(parents=True)
        self.config = self.deployment / "config.json"
        config = json.loads(Path(CONFIG_EXAMPLE).read_text(encoding="utf-8"))
        config["chat"]["default_model"] = "fake-model"
        config["memory"]["enabled"] = False
        self.config.write_text(json.dumps(config), encoding="utf-8")
        self.live_database = self.deployment / config["storage"]["conversation_database"]
        (self.deployment / "source/soul.md").write_text("测试人格", encoding="utf-8")
        (self.deployment / "source/Model/ModelsName.json").write_text(
            json.dumps(
                {
                    "Models": [
                        {
                            "ModelName": ["fake-model"],
                            "api_key": "k",
                            "api_endpoint": self.model.url,
                            "APIStandard": "OpenAI",
                        }
                    ]
                }
            ),
            encoding="utf-8",
        )
        self.database = self.root / "console/talk.db"

    def command(self, database=None):
        return [CONSOLE, "--config", str(self.config), "--db", str(database or self.database)]

    def talk(self, text, database=None, cwd=None):
        return subprocess.run(
            self.command(database), input=text, capture_output=True, text=True, timeout=TIMEOUT, cwd=cwd or self.root
        )

    def start(self):
        process = subprocess.Popen(
            self.command(),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            cwd=self.root,
        )
        self.addCleanup(process.stdout.close)
        self.addCleanup(process.stdin.close)
        self.addCleanup(process.wait)
        self.addCleanup(process.kill)
        return process

    def stored(self):
        connection = sqlite3.connect(self.database)
        try:
            return connection.execute("SELECT user_id, role, content FROM conversations ORDER BY id").fetchall()
        finally:
            connection.close()

    def test_second_line_carries_the_first_turn(self):
        result = self.talk("你好\n还在吗\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        # 标准输出只有她的话，日志一行都不混进来
        self.assertEqual(result.stdout, "回复1\n回复2\n")
        self.assertEqual(len(self.model.requests), 2)
        messages = self.model.requests[1]["messages"]
        self.assertTrue(messages[0]["content"].startswith("测试人格"))
        self.assertEqual(
            [(message["role"], message["content"]) for message in messages[1:]],
            [("user", "你好"), ("assistant", "回复1"), ("user", "还在吗")],
        )
        log = (self.database.parent / "logs/console.log").read_text(encoding="utf-8")
        self.assertIn("请求模型", log)
        # 日志里只有字数，没有双方的话
        self.assertIn("3 字", log)
        for words in ("你好", "还在吗", "回复1", "回复2"):
            self.assertNotIn(words, log)
        self.assertFalse((self.root / "logs").exists())
        self.assertFalse(self.live_database.exists())
        # 内部编号在自己发号的那一段，不是配置里的管理员
        self.assertEqual({row[0] for row in self.stored()}, {10**15})

    def test_only_tools_the_command_line_can_carry(self):
        self.talk("你好\n")
        names = [tool["function"]["name"] for tool in self.model.requests[0]["tools"]]
        self.assertEqual(names, ["get_time", "recall_conversation"])
        self.assertNotIn("send_voice", json.dumps(self.model.requests[0], ensure_ascii=False))

    def test_history_survives_a_restart(self):
        self.talk("你好\n")
        self.talk("还在吗\n")
        contents = [message["content"] for message in self.model.requests[1]["messages"][1:]]
        self.assertEqual(contents, ["你好", "回复1", "还在吗"])

    def test_model_error_is_shown_and_not_stored_as_her_words(self):
        self.model.status = 400
        result = self.talk("你好\n")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "系统提示：模型服务暂时不可用，请稍后再试。\n")
        self.assertEqual([row[1:] for row in self.stored()], [("user", "你好")])

    def test_database_must_be_given(self):
        result = subprocess.run(
            [CONSOLE, "--config", str(self.config)], capture_output=True, text=True, timeout=TIMEOUT, cwd=self.root
        )
        self.assertEqual(result.returncode, 2)
        self.assertIn("--db", result.stderr)

    def test_refuses_the_bots_own_database(self):
        self.live_database.write_bytes(b"")
        link = self.root / "link.db"
        link.symlink_to(self.live_database)
        for database, cwd in (
            (self.live_database, self.root),
            (link, self.root),
            (os.path.relpath(self.live_database, self.deployment), self.deployment),
        ):
            with self.subTest(database=str(database)):
                result = self.talk("你好\n", database, cwd)
                self.assertEqual(result.returncode, 1)
                self.assertIn("机器人自己的数据库", result.stderr)
        # 还没有这个文件时也认得出来
        link.unlink()
        self.live_database.unlink()
        self.assertEqual(self.talk("你好\n", self.live_database).returncode, 1)
        self.assertFalse(self.live_database.exists())
        self.assertEqual(self.model.requests, [])

    def test_interrupt_while_waiting_for_input(self):
        process = self.start()
        process.stdin.write("你好\n")
        process.stdin.flush()
        self.assertEqual(process.stdout.readline(), "回复1\n")
        process.send_signal(signal.SIGINT)
        self.assertEqual(process.wait(TIMEOUT), 0)
        self.assertEqual(process.stdout.read(), "")

    def test_interrupt_while_the_model_is_answering(self):
        self.model.hold.clear()
        process = self.start()
        process.stdin.write("你好\n这一句不该再处理\n")
        process.stdin.flush()
        self.assertTrue(self.model.arrived.wait(TIMEOUT))
        process.send_signal(signal.SIGINT)
        self.assertEqual(process.wait(TIMEOUT), 0)
        self.assertEqual(process.stdout.read(), "")
        self.assertEqual(len(self.model.requests), 1)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--console", required=True)
    parser.add_argument("--config-example", required=True)
    options, rest = parser.parse_known_args()
    CONSOLE = options.console
    CONFIG_EXAMPLE = options.config_example
    unittest.main(argv=[__file__, *rest])
