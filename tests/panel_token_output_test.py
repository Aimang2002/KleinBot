#!/usr/bin/env python3
"""面板访问令牌只在首次运行、刚生成的那一次打印（#46）。跑真正的程序，看它的全部输出。"""

import argparse
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

TIMEOUT = 60
BOT = ""
ENV_TOKEN = "token-from-environment"


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Deployment:
    """一份独立的工作目录，里面跑真正的主程序。"""

    def __init__(self, test):
        directory = tempfile.TemporaryDirectory(prefix="kleinbot-token-")
        test.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.config = self.root / ".config.json"

    def check_config(self):
        result = subprocess.run(
            [BOT, "--check-config"], capture_output=True, text=True, timeout=TIMEOUT, cwd=self.root, check=True
        )
        return result.stdout + result.stderr

    def document(self):
        return json.loads(self.config.read_text(encoding="utf-8"))

    def token(self):
        return self.document()["webui"]["access_token"]["literal"]

    def start_and_stop(self, access_token, environment):
        """换上空闲端口正常启动，等面板开始监听就停掉，返回全部输出。"""
        document = self.document()
        port = free_port()
        document["webui"].update(port=port, access_token=access_token)
        document["communication"]["transports"]["onebot-reverse"]["port"] = free_port()
        self.config.write_text(json.dumps(document), encoding="utf-8")
        (self.root / "panel.html").write_text("", encoding="utf-8")  # 缺了它面板不启动
        with subprocess.Popen(
            [BOT],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            cwd=self.root,
            env={**os.environ, **environment},
        ) as process:
            try:
                deadline = time.monotonic() + TIMEOUT
                while time.monotonic() < deadline and process.poll() is None:
                    with socket.socket() as client:
                        if client.connect_ex(("127.0.0.1", port)) == 0:
                            break
                    time.sleep(0.1)
                process.send_signal(signal.SIGTERM)
                output, _ = process.communicate(timeout=TIMEOUT)
            finally:
                process.kill()
        assert f"http://127.0.0.1:{port}/" in output, output
        return output

    def logged_to_file(self):
        return "".join(path.read_text(encoding="utf-8") for path in (self.root / "logs").iterdir())


class PanelTokenOutputTest(unittest.TestCase):
    def test_token_is_printed_once_when_generated(self):
        bot = Deployment(self)
        output = bot.check_config()
        token = bot.token()
        self.assertEqual(len(token), 32)
        self.assertEqual(output.count(token), 1)
        self.assertNotIn(token, bot.check_config())
        self.assertNotIn(token, bot.logged_to_file())

    def test_ordinary_start_points_to_the_config_instead(self):
        literal, from_environment = Deployment(self), Deployment(self)
        literal.check_config()
        from_environment.check_config()
        token = literal.token()
        # 主程序退出要等定时线程，约 10 秒，两份同时跑
        with ThreadPoolExecutor() as pool:
            first = pool.submit(literal.start_and_stop, {"literal": token}, {})
            second = pool.submit(
                from_environment.start_and_stop, {"from_env": "PANEL_TOKEN_FOR_TEST"}, {"PANEL_TOKEN_FOR_TEST": ENV_TOKEN}
            )
            outputs = ((literal, token, first.result()), (from_environment, ENV_TOKEN, second.result()))
        for bot, secret, output in outputs:
            with self.subTest(from_environment=secret == ENV_TOKEN):
                self.assertNotIn(secret, output)
                self.assertIn("webui.access_token", output)
                self.assertIn("环境变量", output)
                self.assertNotIn(secret, bot.logged_to_file())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--bot", required=True)
    options, rest = parser.parse_known_args()
    BOT = options.bot
    unittest.main(argv=[__file__, *rest])
