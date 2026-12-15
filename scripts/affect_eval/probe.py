#!/usr/bin/env python3
"""只观察模型第一步的离线探针：提供联网工具，但绝不执行任何工具。

场景导出、变体与模型请求复用 replay。每个场景独立补足指定样本数，结果只写到库外的
replay.sqlite；终端只显示工具名、动作与计数，不显示请求或回应正文。
"""

import argparse
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replay

ACTIONS = ("lookup", "say", "recall", "silent")
LOOKUP_TOOLS = {"klein_web_search", "klein_web_fetch"}

PROBE_SCHEMA = """
CREATE TABLE IF NOT EXISTS probes (
    probe_id     INTEGER PRIMARY KEY AUTOINCREMENT,
    scene_id     TEXT NOT NULL,
    variant      TEXT NOT NULL,
    model        TEXT NOT NULL,
    sample       INTEGER NOT NULL,
    first_action TEXT NOT NULL,
    tools_called TEXT NOT NULL,
    text         TEXT NOT NULL,
    created_at   INTEGER NOT NULL
);
"""


def open_probes(path):
    """沿用回放库及其新文件权限，只在本脚本增加探针表。"""
    connection = replay.open_replay(path)
    try:
        connection.executescript(PROBE_SCHEMA)
        connection.commit()
    except Exception:
        connection.close()
        raise
    return connection


def function_names(tools):
    """按出现顺序取函数名；不去重，也不展开参数。"""
    names = []
    if not isinstance(tools, list):
        return names
    for tool in tools:
        if not isinstance(tool, dict):
            continue
        function = tool.get("function")
        if not isinstance(function, dict):
            continue
        name = function.get("name")
        if isinstance(name, str) and name:
            names.append(name)
    return names


def parse_response(response):
    """只看第一份回应：联网优先，其次开口、召回，最后沉默。"""
    try:
        message = response["choices"][0]["message"]
    except (KeyError, IndexError, TypeError):
        message = {}
    tools_called = function_names(message.get("tool_calls")) if isinstance(message, dict) else []
    try:
        text = replay.spoken_text(response)
    except (AttributeError, TypeError, ValueError):
        text = ""
    if LOOKUP_TOOLS.intersection(tools_called):
        action = "lookup"
    elif text:
        action = "say"
    elif "recall_context" in tools_called:
        action = "recall"
    else:
        action = "silent"
    return action, tools_called, text


def run(args, send=None, now=None):
    """返回（新增样本数，已满足样本数的场景数）；假的 send 可用于离线测试。"""
    base_url = os.environ.get(replay.ENV_BASE_URL, "")
    api_key = os.environ.get(replay.ENV_API_KEY, "")
    if not args.dry_run and (not base_url or not api_key):
        raise SystemExit("要发真实请求，先设环境变量 {} 与 {}（不要写进文件）；只想看请求用 --dry-run"
                         .format(replay.ENV_BASE_URL, replay.ENV_API_KEY))
    send = replay.call_model if send is None else send
    sampling = {} if args.temperature is None else {"temperature": args.temperature}
    files = replay.scene_files(args.scenes)
    if args.limit:
        files = files[:args.limit]
    connection = None if args.dry_run else open_probes(args.out)
    written = skipped = 0
    try:
        for path in files:
            try:
                request = replay.dump_scene(args.dump_bin, path, web_tools=True)
            except (Exception, SystemExit):
                # 旧导出器的报错可能包含 stderr 正文，探针只给固定错误提示。
                raise SystemExit("场景导出失败（诊断内容已隐藏）") from None
            scene_id = request["scene_id"]
            count = last_sample = 0
            if connection is not None:
                row = connection.execute(
                    "SELECT COUNT(*) AS n, MAX(sample) AS last_sample FROM probes"
                    " WHERE scene_id = ? AND variant = ? AND model = ?",
                    (scene_id, args.variant, args.model)).fetchone()
                count, last_sample = row["n"], row["last_sample"] or 0
                if count >= args.samples:
                    skipped += 1
                    continue
            changed = replay.apply_variant(request, args.variant)
            if args.dry_run:
                names = function_names(changed.get("tools"))
                print("{}：工具：{}".format(scene_id, "、".join(names) if names else "（无）"))
                continue
            payload = replay.chat_payload(changed, args.model, sampling)
            for offset in range(1, args.samples - count + 1):
                try:
                    response = send(payload, base_url, api_key)
                except (Exception, SystemExit):
                    # 替换的发送器也可能把请求或回应放进异常，不打印异常正文。
                    raise SystemExit("模型接口调用失败（诊断内容已隐藏）") from None
                action, tools_called, text = parse_response(response)
                sample = last_sample + offset
                connection.execute(
                    "INSERT INTO probes (scene_id, variant, model, sample, first_action, tools_called,"
                    " text, created_at) VALUES (?,?,?,?,?,?,?,?)",
                    (scene_id, args.variant, args.model, sample, action,
                     json.dumps(tools_called, ensure_ascii=False), text,
                     int(now if now is not None else time.time())))
                connection.commit()
                written += 1
                print("{}：样本 {}，{}".format(scene_id, sample, action))
    finally:
        if connection is not None:
            connection.close()
    return written, skipped


def markdown_cell(value):
    """元数据中的换行与竖线不应打断统计表。"""
    return str(value).replace("\r", " ").replace("\n", " ").replace("|", "\\|")


def summarize(connection):
    """只从库中聚合计数，不读取候选正文；空库的比例记 n/a。"""
    exists = connection.execute(
        "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = 'probes'").fetchone()
    counts = ", ".join(
        "SUM(CASE WHEN first_action = '{0}' THEN 1 ELSE 0 END) AS {0}".format(action)
        for action in ACTIONS)
    groups = scenes = []
    if exists:
        groups = connection.execute(
            "SELECT variant, model, COUNT(DISTINCT scene_id) AS scenes, COUNT(*) AS samples, "
            + counts + " FROM probes GROUP BY variant, model ORDER BY variant, model").fetchall()
        scenes = connection.execute(
            "SELECT variant, model, scene_id, COUNT(*) AS samples, " + counts
            + " FROM probes GROUP BY variant, model, scene_id ORDER BY variant, model, scene_id").fetchall()
    lines = [
        "| variant | model | 场景数 | 样本数 | lookup 条数 | lookup 占比 | 直接开口（say） | 召回（recall） | 沉默（silent） |",
        "| --- | --- | ---: | ---: | ---: | --- | ---: | ---: | ---: |",
    ]
    for row in groups:
        lines.append("| {} | {} | {} | {} | {} | {} | {} | {} | {} |".format(
            markdown_cell(row["variant"]), markdown_cell(row["model"]), row["scenes"], row["samples"],
            row["lookup"], replay.evallib.ratio_text(row["lookup"], row["samples"]),
            row["say"], row["recall"], row["silent"]))
    if not groups:
        lines.append("| — | — | 0 | 0 | 0 | n/a | 0 | 0 | 0 |")
    lines.extend([
        "", "逐场景动作计数：", "",
        "| variant | model | scene_id | 样本数 | lookup | say | recall | silent |",
        "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |",
    ])
    for row in scenes:
        lines.append("| {} | {} | {} | {} | {} | {} | {} | {} |".format(
            markdown_cell(row["variant"]), markdown_cell(row["model"]), markdown_cell(row["scene_id"]),
            row["samples"], row["lookup"], row["say"], row["recall"], row["silent"]))
    if not scenes:
        lines.append("| — | — | — | 0 | 0 | 0 | 0 | 0 |")
    return "\n".join(lines)


def positive_integer(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("要大于 0")
    return number


def main(argv=None):
    parser = argparse.ArgumentParser(description="离线探针：只记录模型第一步选择，不执行工具")
    parser.add_argument("--dump-bin", help="kleinbot_replay_dump 的路径")
    parser.add_argument("--scenes", help="场景目录")
    parser.add_argument("--out", help="replay.sqlite 路径（放仓库外）；--dry-run 时不需要")
    parser.add_argument("--model", help="模型名")
    parser.add_argument("--temperature", type=float, help="采样温度；不给就用导出结果里的")
    parser.add_argument("--variant", default="base", choices=replay.VARIANTS)
    parser.add_argument("--samples", type=positive_integer, default=5, help="每场景的目标样本数（默认 5）")
    parser.add_argument("--limit", type=positive_integer, help="只跑前几个场景")
    parser.add_argument("--dry-run", action="store_true", help="只导出与变换，打印工具名，不联网不写库")
    parser.add_argument("--summary", action="store_true", help="只读取 --out 输出计数汇总，不发请求")
    args = parser.parse_args(argv)
    if not args.dry_run and not args.out:
        parser.error("不是 --dry-run 时要给 --out")
    if args.summary and not args.out:
        parser.error("--summary 时要给 --out")
    if not args.summary:
        for name in ("dump_bin", "scenes", "model"):
            if not getattr(args, name):
                parser.error("不是 --summary 时要给 --" + name.replace("_", "-"))
    try:
        if args.summary:
            connection = replay.evallib.open_readonly(args.out)
            try:
                print(summarize(connection))
            finally:
                connection.close()
        else:
            written, skipped = run(args)
            if not args.dry_run:
                print("写入 {} 条样本，跳过 {} 个已满足样本数的场景".format(written, skipped))
    except Exception as error:
        # 不显示异常正文，文件、JSON 或 SQLite 错误也不能夹带现场内容。
        raise SystemExit("探针失败：{}".format(type(error).__name__)) from None
    return 0


if __name__ == "__main__":
    sys.exit(main())
