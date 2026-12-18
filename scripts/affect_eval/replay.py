#!/usr/bin/env python3
"""离线回放（WP3.3）：同一段群聊，两个版本各接一句，候选存到库外等部署者盲评。

流程：对每个场景调 ``kleinbot_replay_dump`` 拿到“本来要发给主模型的请求”，对请求文本做变体变换
得到 A、B 两份，各发给真实模型一次，取出她说的那句（``group_say`` 的 ``text``；没调就是沉默），
写进库外的 ``replay.sqlite``。绝不写生产库：候选一旦进了 ``affect_executions`` 就会被回想当成真话。

变体只对导出的请求做字符串处理，生产代码里不为回放留开关：

- ``base``：原样；
- ``no_knowledge``：去掉 user 消息里 ``[你的认识]`` 标题及其下各行；
- ``fold_self``：她自己较早的原话换成占位行，只留最近 2 句；
- ``no_short_push``：去掉往短推的两处字（system 里一句、``group_say`` 参数说明里的“简短”）。

模型地址与密钥只从环境变量读（``KLEIN_REPLAY_BASE_URL``、``KLEIN_REPLAY_API_KEY``），不写进任何
文件、不打印。接口按 OpenAI 兼容的 ``/chat/completions``。发真实请求要部署者同意；``--dry-run`` 只
导出与变换、不联网，用来先看请求长什么样。
"""

import argparse
import json
import os
import re
import sqlite3
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import evallib

VARIANTS = ("base", "no_knowledge", "fold_self", "no_short_push")
KNOWLEDGE_TITLE = "[你的认识]"
SELF_LINE = re.compile(r"^(\[\d{2}:\d{2}\] .+（你）: )(.*)$")
SELF_PLACEHOLDER = "（你在这里说过一句）"
SELF_KEEP = 2
SHORT_PUSH_SYSTEM = "提问、玩梗、短反应都比一本正经的长句更像真人；"
SHORT_PUSH_TOOL = "口语、自然、简短"
SHORT_PUSH_TOOL_AFTER = "口语、自然"
ENV_BASE_URL = "KLEIN_REPLAY_BASE_URL"
ENV_API_KEY = "KLEIN_REPLAY_API_KEY"

REPLAY_SCHEMA = """
CREATE TABLE IF NOT EXISTS pairs (
    pair_id    INTEGER PRIMARY KEY AUTOINCREMENT,
    scene_id   TEXT NOT NULL,
    expect     TEXT NOT NULL,
    variant_a  TEXT NOT NULL,
    variant_b  TEXT NOT NULL,
    text_a     TEXT NOT NULL,
    text_b     TEXT NOT NULL,
    model      TEXT NOT NULL,
    created_at INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS verdicts (
    pair_id    INTEGER PRIMARY KEY,
    winner     TEXT NOT NULL,
    left_side  TEXT NOT NULL,
    judged_at  INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS notes (
    pair_id    INTEGER PRIMARY KEY,
    note       TEXT NOT NULL,
    noted_at   INTEGER NOT NULL
);
"""


def open_replay(path):
    """打开库外的 replay.sqlite（不存在就建）。里面只有候选的话与评分，文件权限收紧到只有自己能读。"""
    parent = os.path.dirname(os.path.abspath(path))
    os.makedirs(parent, exist_ok=True)
    created = not os.path.exists(path)
    connection = sqlite3.connect(path)
    connection.row_factory = sqlite3.Row
    connection.executescript(REPLAY_SCHEMA)
    connection.commit()
    if created:
        os.chmod(path, 0o600)
    return connection


# ---- 变体：对请求做纯文本变换，返回新的请求（不改传入的那份）----

def strip_knowledge(text):
    """去掉 [你的认识] 标题及其下各行（到空行、下一个方括号标题或结尾为止）。"""
    kept = []
    skipping = False
    for line in text.split("\n"):
        if line == KNOWLEDGE_TITLE:
            skipping = True
            continue
        if skipping:
            if line == "" or line.startswith("["):
                skipping = False
            else:
                continue
        kept.append(line)
    return "\n".join(kept)


def fold_self_lines(text):
    """她自己较早的原话换成占位行，只留最近 SELF_KEEP 句原文。"""
    lines = text.split("\n")
    own = [index for index, line in enumerate(lines) if SELF_LINE.match(line)]
    for index in own[:max(0, len(own) - SELF_KEEP)]:
        lines[index] = SELF_LINE.match(lines[index]).group(1) + SELF_PLACEHOLDER
    return "\n".join(lines)


def apply_variant(request, variant):
    if variant not in VARIANTS:
        raise SystemExit("不认识的变体：{}（可用：{}）".format(variant, "、".join(VARIANTS)))
    changed = json.loads(json.dumps(request))
    if variant == "no_knowledge":
        for message in changed["messages"]:
            if message.get("role") == "user":
                message["content"] = strip_knowledge(message["content"])
    elif variant == "fold_self":
        for message in changed["messages"]:
            if message.get("role") == "user":
                message["content"] = fold_self_lines(message["content"])
    elif variant == "no_short_push":
        changed["system"] = changed["system"].replace(SHORT_PUSH_SYSTEM, "")
        for tool in changed["tools"]:
            function = tool.get("function", {})
            if function.get("name") != "group_say":
                continue
            parameter = function.get("parameters", {}).get("properties", {}).get("text", {})
            if "description" in parameter:
                parameter["description"] = parameter["description"].replace(
                    SHORT_PUSH_TOOL, SHORT_PUSH_TOOL_AFTER)
    return changed


def variant_changes_request(request, variant):
    """这个变体对这个场景有没有实际改动；没有的话这一对比不出东西，跳过。"""
    return variant == "base" or apply_variant(request, variant) != request


# ---- 请求与回应 ----

def chat_payload(request, model, sampling=None):
    options = dict(request.get("sampling", {}))
    options.update(sampling or {})
    payload = {
        "model": model,
        "messages": [{"role": "system", "content": request["system"]}] + request["messages"],
        "temperature": options.get("temperature", 1.0),
    }
    for key in ("frequency_penalty", "presence_penalty"):
        if options.get(key):
            payload[key] = options[key]
    if request.get("tools"):
        payload["tools"] = request["tools"]
    return payload


def spoken_text(response):
    """她这一轮说出口的话：group_say 的 text；离场时留的 final_text 也算。没有就是沉默（空串）。"""
    try:
        message = response["choices"][0]["message"]
    except (KeyError, IndexError, TypeError):
        return ""
    for call in message.get("tool_calls") or []:
        function = call.get("function", {})
        try:
            arguments = json.loads(function.get("arguments") or "{}")
        except ValueError:
            continue
        if function.get("name") == "group_say":
            text = str(arguments.get("text", "")).strip()
        elif function.get("name") == "leave_topic":
            text = str(arguments.get("final_text", "")).strip()
        else:
            text = ""
        if text:
            return text
    return ""  # 直接写出来的文字不是她说出口的话（线上同样按沉默处理）


def call_model(payload, base_url, api_key, timeout=120):
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    call = urllib.request.Request(
        base_url.rstrip("/") + "/chat/completions", data=body, method="POST",
        headers={"Content-Type": "application/json", "Authorization": "Bearer " + api_key})
    try:
        with urllib.request.urlopen(call, timeout=timeout) as answer:
            return json.loads(answer.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        # 只报状态码：回应正文与请求头都不打印
        raise SystemExit("模型接口返回 HTTP {}".format(error.code))
    except (urllib.error.URLError, TimeoutError, ValueError) as error:
        raise SystemExit("模型接口调用失败：{}".format(type(error).__name__))


def dump_scene(dump_bin, scene_path, web_tools=False):
    """调 kleinbot_replay_dump 导出这个场景的请求。"""
    with tempfile.TemporaryDirectory() as directory:
        output = os.path.join(directory, "request.json")
        command = [dump_bin, scene_path, output]
        if web_tools:
            command.append("--web-tools")
        result = subprocess.run(command, stdout=subprocess.DEVNULL,
                                stderr=subprocess.PIPE)
        if result.returncode != 0:
            raise SystemExit("导出失败（{}）：{}".format(
                os.path.basename(scene_path), result.stderr.decode("utf-8", "replace").strip()))
        with open(output, encoding="utf-8") as handle:
            return json.load(handle)


def dump_reflection_scene(dump_bin, scene_path):
    """调用回想导出模式，不接 web tools。"""
    with tempfile.TemporaryDirectory() as directory:
        output = os.path.join(directory, "request.json")
        result = subprocess.run([dump_bin, "--reflection", scene_path, output],
                                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        if result.returncode != 0:
            raise SystemExit("回想导出失败（{}）：{}".format(
                os.path.basename(scene_path), result.stderr.decode("utf-8", "replace").strip()))
        with open(output, encoding="utf-8") as handle:
            return json.load(handle)


def scene_files(scenes_dir):
    names = sorted(name for name in os.listdir(scenes_dir) if name.endswith(".json"))
    if not names:
        raise SystemExit("场景目录是空的：" + scenes_dir)
    return [os.path.join(scenes_dir, name) for name in names]


def existing_pairs(connection, variant_a, variant_b, model):
    return {row["scene_id"] for row in connection.execute(
        "SELECT scene_id FROM pairs WHERE variant_a = ? AND variant_b = ? AND model = ?",
        (variant_a, variant_b, model))}


def run(args, send=call_model, now=None):
    """返回 (新写入的对数, 跳过的场景数)。send 可替换：测试里不联网。"""
    base_url = os.environ.get(ENV_BASE_URL, "")
    api_key = os.environ.get(ENV_API_KEY, "")
    if not args.dry_run and (not base_url or not api_key):
        raise SystemExit("要发真实请求，先设环境变量 {} 与 {}（不要写进文件）；只想看请求用 --dry-run"
                         .format(ENV_BASE_URL, ENV_API_KEY))
    sampling = {}
    if args.temperature is not None:
        sampling["temperature"] = args.temperature
    files = scene_files(args.scenes)
    if args.limit:
        files = files[:args.limit]

    connection = None if args.dry_run else open_replay(args.out)
    done = existing_pairs(connection, args.variant_a, args.variant_b, args.model) if connection else set()
    written = skipped = 0
    try:
        for path in files:
            request = dump_scene(args.dump_bin, path)
            scene_id = request["scene_id"]
            if scene_id in done:
                continue
            if not (variant_changes_request(request, args.variant_a)
                    and variant_changes_request(request, args.variant_b)):
                skipped += 1
                print("{}：这个变体对它没有改动，跳过".format(scene_id))
                continue
            request_a = apply_variant(request, args.variant_a)
            request_b = apply_variant(request, args.variant_b)
            if args.dry_run:
                print("{}：A（{}）system {} 字、user {} 字；B（{}）system {} 字、user {} 字".format(
                    scene_id, args.variant_a, len(request_a["system"]),
                    sum(len(m["content"]) for m in request_a["messages"]),
                    args.variant_b, len(request_b["system"]),
                    sum(len(m["content"]) for m in request_b["messages"])))
                continue
            text_a = spoken_text(send(chat_payload(request_a, args.model, sampling), base_url, api_key))
            text_b = spoken_text(send(chat_payload(request_b, args.model, sampling), base_url, api_key))
            connection.execute(
                "INSERT INTO pairs (scene_id, expect, variant_a, variant_b, text_a, text_b, model, created_at)"
                " VALUES (?,?,?,?,?,?,?,?)",
                (scene_id, request.get("expect", ""), args.variant_a, args.variant_b, text_a, text_b,
                 args.model, int(now if now is not None else time.time())))
            connection.commit()
            written += 1
            print("{}：A {}，B {}".format(scene_id, "开口" if text_a else "沉默", "开口" if text_b else "沉默"))
    finally:
        if connection is not None:
            connection.close()
    return written, skipped


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="离线回放：同一段群聊两个版本各接一句，候选写到库外的 replay.sqlite")
    parser.add_argument("--dump-bin", required=True, help="kleinbot_replay_dump 的路径")
    parser.add_argument("--scenes", required=True, help="场景目录（tools/replay/scenes 或仓库外的滚动题）")
    parser.add_argument("--out", help="replay.sqlite 路径（放仓库外）；--dry-run 时不需要")
    parser.add_argument("--variant-a", default="base", choices=VARIANTS)
    parser.add_argument("--variant-b", required=True, choices=VARIANTS)
    parser.add_argument("--model", required=True, help="模型名（与线上主对话模型一致才有可比性）")
    parser.add_argument("--temperature", type=float, help="采样温度；不给就用导出结果里的（代码默认值）")
    parser.add_argument("--limit", type=int, help="只跑前几个场景")
    parser.add_argument("--dry-run", action="store_true", help="只导出与变换、不联网、不写库")
    args = parser.parse_args(argv)
    if not args.dry_run and not args.out:
        parser.error("不是 --dry-run 时要给 --out")
    if args.variant_a == args.variant_b:
        parser.error("两个变体不能相同")

    written, skipped = run(args)
    if not args.dry_run:
        print("写入 {} 对，跳过 {} 个场景；库：{}".format(written, skipped, args.out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
