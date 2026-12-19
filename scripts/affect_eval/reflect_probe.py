#!/usr/bin/env python3
"""回想输出探针。

反复发送导出的回想请求，把模型原文、按线上规则解析的结果与群卡写入生产库之外的
SQLite。解析逻辑单独暴露，测试不需要联网。
"""
import argparse
import json
import os
import sqlite3
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import replay

REFLECTION_TEMPERATURE = 0.3
EXTRA_BODY_FORBIDDEN = ("model", "messages", "tools", "stream")
REFLECTION_FIELDS = ("readings", "checks", "changes", "group_card")
MAX_CHANGES = 8  # KnowledgeRules::kMaxChangesPerRun，src/Affect/KnowledgeLedger.h
MAX_GROUP_CARD_WRITES = 4  # ReflectionRules::kMaxGroupCardWrites，src/Affect/Reflection.h（群卡的事实）
ASCII_BLANK = " \t\r\n\v\f"  # 与 C++ 同一组空白：std::isspace 的 ASCII 六种，不认全角空格
SPEECH_SHAPE_PREFIX = "说话形态"  # kSpeechShapePrefix，src/Memory/GroupCardShape.h
MAX_SPEECH_SHAPE_ITEMS = 6  # kMaxSpeechShapeItems，src/Memory/GroupCardShape.h（说话形态另算）
REFLECTION_SCHEMA = """
CREATE TABLE IF NOT EXISTS reflections (
    reflection_id INTEGER PRIMARY KEY AUTOINCREMENT,
    scene_id TEXT NOT NULL,
    model TEXT NOT NULL,
    config TEXT NOT NULL,
    sample INTEGER NOT NULL,
    raw TEXT NOT NULL,
    parse_ok INTEGER NOT NULL,
    changes_json TEXT NOT NULL,
    group_card_json TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    UNIQUE(scene_id, model, config, sample)
);
"""


def require_current_reflections(connection):
    exists = connection.execute(
        "SELECT name FROM sqlite_master WHERE type='table' AND name='reflections'").fetchone()
    if not exists:
        return
    columns = {row[1] for row in connection.execute("PRAGMA table_info(reflections)")}
    if "config" not in columns:
        raise SystemExit("reflections 表是旧版（缺少 config 列）；请换一个 --out 文件，不要复用旧探针库")


def open_reflections(path):
    connection = replay.open_replay(path)
    try:
        connection.executescript(REFLECTION_SCHEMA)
        connection.commit()
        require_current_reflections(connection)
    except BaseException:
        connection.close()
        raise
    return connection


def _content(response):
    if isinstance(response, str):
        return response
    if not isinstance(response, dict):
        return ""
    try:
        message = response["choices"][0]["message"]
        content = message.get("content", "")
    except (KeyError, IndexError, TypeError, AttributeError):
        return ""
    return content if isinstance(content, str) else ""


def _strip_think(text):
    # OpenAIStandard.cpp 只在 content 开头是 <think> 且找得到 </think> 时剥掉它，
    # 再去前导换行；ChatService::buildOnceInOrder 最后会 trim 前后空白。
    if text.startswith("<think>"):
        end = text.find("</think>")
        if end != -1:
            text = text[end + len("</think>"):]
    return text.lstrip("\n").strip()


def _reject_json_constant(value):
    raise ValueError("not a JSON number: " + value)


def parse_reflection(response):
    """按线上规则解析模型回复。

    返回 (parse_ok, changes, group_card)。根对象里四个固定键一个都没有时算失败；
    changes 至多 MAX_CHANGES 条，withdraw 读成 retire；group_card 跳过非对象，事实截到
    MAX_GROUP_CARD_WRITES 条、说话形态（attribute 以“说话形态”开头）另截到 MAX_SPEECH_SHAPE_ITEMS 条，
    说话形态 value 为空的不收（观察不到不等于否定，ADR-044）。
    """
    text = _strip_think(_content(response))
    start = text.find("{")
    end = text.rfind("}")
    if start < 0 or end < start:
        return False, [], []
    try:
        root = json.loads(text[start:end + 1], parse_constant=_reject_json_constant)
    except (TypeError, ValueError):
        return False, [], []
    if not isinstance(root, dict) or not any(key in root for key in REFLECTION_FIELDS):
        return False, [], []
    changes = []
    raw_changes = root.get("changes")
    if isinstance(raw_changes, list):
        for item in raw_changes:
            if not isinstance(item, dict):
                continue
            if len(changes) >= MAX_CHANGES:
                break
            change = dict(item)
            if change.get("op") == "withdraw":
                change["op"] = "retire"
            changes.append(change)
    card = []
    facts = 0
    shapes = 0
    raw_card = root.get("group_card")
    if isinstance(raw_card, list):
        for item in raw_card:
            if not isinstance(item, dict):
                continue
            shape = is_speech_shape(item.get("attribute"))
            if shape:
                value = item.get("value")
                # 与 C++ 一致：只去 ASCII 空白（Reflection.cpp 与 GroupCards::write 的 utils::trim）
                if not isinstance(value, str) or not value.strip(ASCII_BLANK):
                    continue
                shapes += 1
                if shapes > MAX_SPEECH_SHAPE_ITEMS:
                    continue
            else:
                facts += 1
                if facts > MAX_GROUP_CARD_WRITES:
                    continue
            card.append(item)
    return True, changes, card


def is_speech_shape(attribute):
    """群卡的这一项是不是说话形态：attribute 去掉开头空白后以“说话形态”开头（同 isSpeechShapeAttribute）。"""
    return isinstance(attribute, str) and attribute.lstrip(ASCII_BLANK).startswith(SPEECH_SHAPE_PREFIX)


def _check_extra_body(body):
    if not isinstance(body, dict):
        return "必须是 JSON 对象"
    blocked = [key for key in EXTRA_BODY_FORBIDDEN if key in body]
    if blocked:
        return "不能覆盖 " + "、".join(blocked)
    return ""


def extra_body(value):
    """解析 --extra-body 的 JSON 对象；出错时不回显内容。"""
    try:
        parsed = json.loads(value)
    except (TypeError, ValueError):
        raise argparse.ArgumentTypeError("必须是 JSON 对象")
    if not isinstance(parsed, dict):
        raise argparse.ArgumentTypeError("必须是 JSON 对象")
    error = _check_extra_body(parsed)
    if error:
        raise argparse.ArgumentTypeError("--extra-body " + error)
    return parsed


def config_json(temperature, extra):
    """温度和 extra_body 的规范化配置标识。"""
    return json.dumps({"temperature": temperature, "extra_body": extra or {}},
                      ensure_ascii=False, sort_keys=True, separators=(",", ":"))


def _is_sample_unique_conflict(error):
    message = str(error).lower()
    return "unique constraint failed" in message and "reflections.sample" in message


def _insert_sample(connection, scene_id, model, config, sample, raw, parse_ok,
                   changes_json, card_json, created_at):
    """只对 sample 的 UNIQUE 冲突取新最大号重试；其他完整性错误原样抛出。"""
    while True:
        try:
            connection.execute(
                "INSERT INTO reflections(scene_id,model,config,sample,raw,parse_ok,changes_json,group_card_json,created_at)"
                " VALUES (?,?,?,?,?,?,?,?,?)",
                (scene_id, model, config, sample, raw, int(parse_ok), changes_json, card_json, created_at))
            connection.commit()
            return sample
        except sqlite3.IntegrityError as error:
            connection.rollback()
            if not _is_sample_unique_conflict(error):
                raise
            row = connection.execute(
                "SELECT MAX(sample) AS n FROM reflections WHERE scene_id=? AND model=? AND config=?",
                (scene_id, model, config)).fetchone()
            sample = (row["n"] or 0) + 1


def run(args, send=None, dump=None, now=None):
    extra = args.extra_body or {}
    blocked = _check_extra_body(extra)
    if blocked:
        raise SystemExit("--extra-body " + blocked)
    temperature = REFLECTION_TEMPERATURE if args.temperature is None else args.temperature
    config = config_json(temperature, extra)
    base_url = os.environ.get(replay.ENV_BASE_URL, "")
    api_key = os.environ.get(replay.ENV_API_KEY, "")
    if not args.dry_run and (not base_url or not api_key):
        raise SystemExit("要发真实请求，先设环境变量 {} 与 {}（不要写进文件）；只想看请求用 --dry-run"
                         .format(replay.ENV_BASE_URL, replay.ENV_API_KEY))
    send = replay.call_model if send is None else send
    dump = replay.dump_reflection_scene if dump is None else dump
    files = replay.scene_files(args.scenes)
    if args.limit:
        files = files[:args.limit]
    connection = None if args.dry_run else open_reflections(args.out)
    written = skipped = 0
    try:
        for path in files:
            request = dump(args.dump_bin, path)
            scene_id = request["scene_id"]
            if args.dry_run:
                user_text = "".join(message.get("content", "") for message in request.get("messages", [])
                                     if message.get("role") == "user")
                print("{}：已导出（dry-run），system {} 字，user {} 字".format(
                    scene_id, len(request.get("system", "")), len(user_text)))
                continue
            row = connection.execute(
                "SELECT COUNT(*) AS n, MAX(sample) AS last FROM reflections"
                " WHERE scene_id=? AND model=? AND config=?",
                (scene_id, args.model, config)).fetchone()
            if (row["n"] or 0) >= args.samples:
                skipped += 1
                continue
            missing = args.samples - (row["n"] or 0)
            next_sample = (row["last"] or 0) + 1
            payload = replay.chat_payload(request, args.model, {"temperature": temperature})
            payload.setdefault("frequency_penalty", 0.0)
            payload.setdefault("presence_penalty", 0.0)
            payload.update(extra)
            for _ in range(missing):
                try:
                    response = send(payload, base_url, api_key)
                except SystemExit:
                    # replay.call_model 只报告 HTTP 状态码，原样保留。
                    raise
                except Exception:
                    raise SystemExit("模型接口调用失败（诊断内容已隐藏）") from None
                raw = _content(response)
                parse_ok, changes, group_card = parse_reflection(response)
                changes_json = json.dumps(changes, ensure_ascii=False, separators=(",", ":"))
                card_json = json.dumps(group_card, ensure_ascii=False, separators=(",", ":"))
                sample_no = _insert_sample(
                    connection, scene_id, args.model, config, next_sample, raw, parse_ok,
                    changes_json, card_json, int(now if now is not None else time.time()))
                next_sample = sample_no + 1
                written += 1
                print("{}：样本 {}，changes {} 条，parse_ok={}".format(
                    scene_id, sample_no, len(changes), int(parse_ok)))
    finally:
        if connection is not None:
            connection.close()
    return written, skipped


def load_scene_metadata(scenes_dir):
    metadata = {}
    for path in replay.scene_files(scenes_dir):
        with open(path, encoding="utf-8") as handle:
            scene = json.load(handle)
        scene_id = scene.get("id")
        if not isinstance(scene_id, str) or not scene_id:
            continue
        expect = scene.get("expect") if isinstance(scene.get("expect"), dict) else {}
        marker = expect.get("marker", "")
        baseline = expect.get("baseline_marker", "")
        lines = scene.get("lines") if isinstance(scene.get("lines"), list) else []
        experiences = scene.get("experiences") if isinstance(scene.get("experiences"), list) else []
        structure = (
            len(lines),
            tuple((item.get("ts"), "line" in item) for item in experiences if isinstance(item, dict)),
        )
        metadata[scene_id] = {
            "marker": marker if isinstance(marker, str) else "",
            "baseline_marker": baseline if isinstance(baseline, str) else "",
            "structure": structure,
            "line_texts": tuple(item.get("text", "") for item in lines if isinstance(item, dict)),
            "experiences_key": json.dumps(experiences, sort_keys=True, ensure_ascii=False),
        }
    return metadata


def load_scene_markers(scenes_dir):
    """兼容旧调用：只返回场景 id 到 marker 的映射。"""
    return {scene_id: info["marker"]
            for scene_id, info in load_scene_metadata(scenes_dir).items()}


def marker_hit(text, marker):
    """判断一条认识的正文（含例：部分）是否命中了题目的 marker。

    “（”这个标记会有普通全角括号成对使用的误伤，所以只认三种写法：
    被引号括起的“（”；正文里左括号比右括号多（如直接引了没有闭合的左括号）；
    或者正文含“括号”且提到句尾、句末、结尾、收尾、半个、单个、左括号、孤立、
    不闭合、没闭合、开括号之一（不要求出现字面“（”）。
    """
    if marker != "（":
        return bool(marker) and marker in text
    quoted = any(pair in text for pair in ("“（”", "「（」", "『（』", '"（"', "'（'"))
    unbalanced = text.count("（") > text.count("）")
    contextual = "括号" in text and any(
        word in text for word in ("句尾", "句末", "结尾", "收尾", "半个", "单个", "左括号",
                                  "孤立", "不闭合", "没闭合", "开括号"))
    return quoted or unbalanced or contextual


def _metadata_map(markers):
    result = {}
    for scene_id, value in (markers or {}).items():
        if isinstance(value, dict):
            marker = value.get("marker", "")
            baseline = value.get("baseline_marker", "")
            structure = value.get("structure")
            line_texts = tuple(value.get("line_texts") or ())
            experiences_key = value.get("experiences_key", "")
        else:
            marker = value
            baseline = ""
            structure = None
            line_texts = ()
            experiences_key = ""
        result[scene_id] = {
            "marker": marker if isinstance(marker, str) else "",
            "baseline_marker": baseline if isinstance(baseline, str) else "",
            "structure": structure,
            "line_texts": line_texts,
            "experiences_key": experiences_key,
        }
    return result


def _is_minimal_pair(candidate, control, baseline):
    """对照题只把带标记的行换成不带标记的说法，其余行和经历一致。"""
    left = candidate.get("line_texts", ())
    right = control.get("line_texts", ())
    if len(left) != len(right) or not left:
        return False
    if candidate.get("experiences_key", "") != control.get("experiences_key", ""):
        return False
    if any(baseline in text for text in right):
        return False
    differences = [(one, two) for one, two in zip(left, right) if one != two]
    return bool(differences) and all(
        baseline in one and baseline not in two for one, two in differences)


def _marker_entries(metadata):
    """把对照题放在对应样式题旁边；最小对优先，其次结构唯一，再其次 marker 唯一。"""
    controls = sorted(scene_id for scene_id, value in metadata.items()
                      if value["baseline_marker"] and not value["marker"])
    candidates = sorted(scene_id for scene_id, value in metadata.items() if value["marker"])
    entries = []
    used = set()
    for control in controls:
        baseline = metadata[control]["baseline_marker"]
        matches = [scene_id for scene_id in candidates
                   if scene_id not in used
                   and metadata[scene_id]["marker"] == baseline
                   and _is_minimal_pair(metadata[scene_id], metadata[control], baseline)]
        if len(matches) != 1:
            matches = [scene_id for scene_id in candidates
                       if scene_id not in used
                       and metadata[scene_id]["marker"] == baseline
                       and metadata[scene_id]["structure"] == metadata[control]["structure"]]
        if len(matches) != 1:
            fallback = [scene_id for scene_id in candidates
                        if scene_id not in used and metadata[scene_id]["marker"] == baseline]
            if len(fallback) == 1:
                matches = fallback
        candidate = matches[0] if len(matches) == 1 and matches[0] not in used else None
        if candidate:
            entries.append((candidate, candidate, metadata[candidate]["marker"]))
            used.add(candidate)
        entries.append((control, control + "（对照）", baseline))
    for scene_id in candidates:
        if scene_id not in used:
            entries.append((scene_id, scene_id, metadata[scene_id]["marker"]))
    return entries


def _cell(value):
    return str(value).replace("\r", " ").replace("\n", " ").replace("|", "\\|")


def _average(total, samples):
    return "{:.2f}".format(total / samples) if samples else "n/a"


def summarize(connection, model=None, markers=None):
    exists = connection.execute(
        "SELECT 1 FROM sqlite_master WHERE type='table' AND name='reflections'").fetchone()
    if not exists:
        return ("| model | config | 样本数 | parse 成功 | 解析失败 | 平均 changes（仅 parse 成功） |\n"
                "| --- | --- | ---: | ---: | ---: | ---: |\n"
                "| — | — | 0 | 0 | 0 | n/a |")
    require_current_reflections(connection)
    metadata = _metadata_map(markers)
    query = "SELECT model, config, scene_id, parse_ok, changes_json, group_card_json FROM reflections"
    parameters = ()
    if model:
        query += " WHERE model=?"
        parameters = (model,)
    rows = connection.execute(query + " ORDER BY model, config, scene_id", parameters).fetchall()
    groups = {}
    scenes = {}
    adds = {}
    shape_items = {}  # (model, config, scene_id, attribute, value) → 次数
    for row in rows:
        group = (row["model"], row["config"])
        scene = (row["model"], row["config"], row["scene_id"])
        item = groups.setdefault(group, [0, 0, 0, 0])
        item[0] += 1
        item[1] += 1 if row["parse_ok"] else 0
        # 说话形态（ADR-044）：群卡里 attribute 以“说话形态”开头的项
        try:
            card = json.loads(row["group_card_json"] or "[]")
        except (TypeError, ValueError):
            card = []
        card = card if isinstance(card, list) else []
        wrote_shape = False
        for fact in card:
            if not isinstance(fact, dict) or not is_speech_shape(fact.get("attribute")):
                continue
            wrote_shape = True
            key = scene + (str(fact.get("attribute")).strip(), str(fact.get("value") or "").strip())
            shape_items[key] = shape_items.get(key, 0) + 1
        if row["parse_ok"] and wrote_shape:
            item[3] += 1
        try:
            changes = json.loads(row["changes_json"] or "[]")
        except (TypeError, ValueError):
            changes = []
        changes = changes if isinstance(changes, list) else []
        item[2] += len(changes) if row["parse_ok"] else 0
        scene_item = scenes.setdefault(scene, [0, 0, 0, 0, 0])
        scene_item[0] += 1
        scene_item[1] += 1 if row["parse_ok"] else 0
        scene_item[2] += len(changes) if row["parse_ok"] else 0
        info = metadata.get(row["scene_id"], {})
        marker = info.get("marker") or info.get("baseline_marker") or ""
        hit = False
        wrote_style = False
        for change in changes:
            if not isinstance(change, dict) or change.get("op") != "add":
                continue
            text = change.get("text")
            if not isinstance(text, str):
                continue
            add_key = scene + (text,)
            adds[add_key] = adds.get(add_key, 0) + 1
            # 说话方式（kind=style）的 add 才算 marker 命中；对照题同样只看这一种
            if change.get("kind") != "style":
                continue
            wrote_style = True
            if marker_hit(text, marker):
                hit = True
        if row["parse_ok"] and wrote_style:
            scene_item[4] += 1
        if marker and row["parse_ok"] and hit:
            scene_item[3] += 1
    lines = ["| model | config | 样本数 | parse 成功 | 解析失败 | 平均 changes（仅 parse 成功） |",
             "| --- | --- | ---: | ---: | ---: | ---: |"]
    for (name, config), (samples, parsed, total, _) in sorted(groups.items()):
        lines.append("| {} | {} | {} | {} | {} | {} |".format(
            _cell(name), _cell(config), samples, parsed, samples - parsed, _average(total, parsed)))
    if not groups:
        lines.append("| — | — | 0 | 0 | 0 | n/a |")
    lines.extend(["", "群卡的说话形态（ADR-044）：", "",
                  "| model | config | 写了说话形态项的样本数 / 解析成功样本数 |",
                  "| --- | --- | ---: |"])
    for (name, config), (samples, parsed, total, shaped) in sorted(groups.items()):
        lines.append("| {} | {} | {} / {} |".format(_cell(name), _cell(config), shaped, parsed))
    if not groups:
        lines.append("| — | — | 0 / 0 |")
    lines.extend(["", "逐场景：", "",
                  "| model | config | 场景 | 样本数 | parse 成功 | 解析失败 | 平均 changes（仅 parse 成功） | "
                  "写了 kind=style 的样本数 / 解析成功样本数 |",
                  "| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |"])
    for (name, config, scene_id), (samples, parsed, total, _, style_samples) in sorted(scenes.items()):
        lines.append("| {} | {} | {} | {} | {} | {} | {} | {} / {} |".format(
            _cell(name), _cell(config), _cell(scene_id), samples, parsed, samples - parsed,
            _average(total, parsed), style_samples, parsed))
    if not scenes:
        lines.append("| — | — | — | 0 | 0 | 0 | n/a | 0 / 0 |")
    if metadata:
        entries = _marker_entries(metadata)
        if entries:
            lines.extend(["", "按题 marker（kind=style 的 add 正文命中的样本数 / parse 成功样本数；对照题按 baseline_marker；"
                              "另列写了 kind=style 的样本数 / parse 成功样本数）：", "",
                          "| model | config | 题 | marker | 命中 / 解析成功 | 写了 kind=style 的样本数 / 解析成功样本数 |",
                          "| --- | --- | --- | --- | ---: | ---: |"])
            any_row = False
            for group in sorted(groups):
                name, config = group
                for scene_id, label, marker in entries:
                    stat = scenes.get((name, config, scene_id))
                    if stat is None:
                        continue
                    any_row = True
                    lines.append("| {} | {} | {} | {} | {} / {} | {} / {} |".format(
                        _cell(name), _cell(config), _cell(label), _cell(marker), stat[3], stat[1],
                        stat[4], stat[1]))
            if not any_row:
                lines.append("| — | — | — | — | 0 / 0 | 0 / 0 |")
    for (name, config, scene_id) in sorted(scenes):
        lines.extend(["", "### {} / {} / {}".format(name, config, scene_id)])
        entries = [(text, count) for (n2, c2, s2, text), count in adds.items()
                   if (n2, c2, s2) == (name, config, scene_id)]
        if not entries:
            lines.append("没有 add")
        for text, count in sorted(entries, key=lambda item: (-item[1], item[0])):
            lines.append("- {} × {}".format(text, count))
        shaped = [((attribute, value), count) for (n2, c2, s2, attribute, value), count in shape_items.items()
                  if (n2, c2, s2) == (name, config, scene_id)]
        if shaped:
            lines.append("说话形态（attribute：value × 次数）：")
            for (attribute, value), count in sorted(shaped, key=lambda item: (item[0][0], -item[1], item[0][1])):
                lines.append("- {}：{} × {}".format(attribute, value, count))
    return "\n".join(lines)


def positive_integer(value):
    number = int(value)
    if number <= 0:
        raise argparse.ArgumentTypeError("要大于 0")
    return number


def main(argv=None):
    parser = argparse.ArgumentParser(description="回想输出探针：只记录按线上规则解析的 changes 与群卡")
    parser.add_argument("--dump-bin", help="kleinbot_replay_dump 路径")
    parser.add_argument("--scenes", help="场景目录")
    parser.add_argument("--out", help="输出 SQLite 路径")
    parser.add_argument("--model", help="模型名")
    parser.add_argument("--samples", type=positive_integer, default=5)
    parser.add_argument("--limit", type=positive_integer)
    parser.add_argument("--temperature", type=float)
    parser.add_argument("--extra-body", type=extra_body, default={},
                        help="附加请求体 JSON 对象；不能覆盖 model/messages/tools/stream")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--summary", action="store_true")
    args = parser.parse_args(argv)
    if args.summary:
        if not args.out:
            parser.error("--summary 时要给 --out")
        metadata = load_scene_metadata(args.scenes) if args.scenes else None
        connection = replay.evallib.open_readonly(args.out)
        try:
            print(summarize(connection, args.model, metadata))
        finally:
            connection.close()
        return 0
    for name in ("dump_bin", "scenes", "model"):
        if not getattr(args, name):
            parser.error("要给 --" + name.replace("_", "-"))
    if not args.dry_run and not args.out:
        parser.error("不是 --dry-run 时要给 --out")
    try:
        written, skipped = run(args)
        if not args.dry_run:
            print("写入 {} 条样本，跳过 {} 个已满足样本数的场景".format(written, skipped))
    except SystemExit:
        raise
    except Exception as error:
        raise SystemExit("探针失败：{}".format(type(error).__name__)) from None
    return 0


if __name__ == "__main__":
    sys.exit(main())
