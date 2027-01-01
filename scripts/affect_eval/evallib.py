#!/usr/bin/env python3
"""affect 评测脚本的共用件（WP1）。

只用标准库。这里只放四件东西：只读打开生产库、打开/建 eval.sqlite、本地时间，以及分组用的哈希。

数据边界（详见同目录 README.md）：

- 生产库一律以 ``file:<路径>?mode=ro`` 只读打开，任何脚本都不写它；
- 派生结果只写库外的 eval.sqlite；
- eval.sqlite 里不存群聊原文、昵称、QQ 号。群号只以 ``sha256(盐 + 群号)`` 的前 12 位出现，
  盐存在 eval.sqlite 的 meta 表里，首次运行时随机生成，只在那一份 eval 库里有效。
"""

import hashlib
import os
import sqlite3
from datetime import datetime, timedelta
from urllib.parse import quote

# eval.sqlite 的结构版本：旧脚本读不了的改动才加一，旧库直接报错、不猜。
# 只加可空的列或新表时不加：旧库就地补齐，旧脚本也照样能跑新库
SCHEMA_VERSION = "1"

# 接话窗口：她那一句之后 20 分钟（与 ReflectionRules::kAftermathSeconds 一致）
WINDOW_SECONDS = 20 * 60

# 有没有人接着说：说完之后看 2 分钟；开口之前的 2 分钟用来量群里当时有多热闹
FOLLOW_SECONDS = 2 * 60
BUSY_SECONDS = 2 * 60

EVAL_SCHEMA = """
CREATE TABLE IF NOT EXISTS meta (
    key   TEXT PRIMARY KEY,
    value TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS outcomes (
    decision_id  TEXT NOT NULL,
    execution_id TEXT NOT NULL DEFAULT '',
    group_hash   TEXT NOT NULL,
    ts           INTEGER NOT NULL,
    chars        INTEGER NOT NULL,
    quoted       INTEGER,
    called       INTEGER,
    window_msgs  INTEGER,
    complete     INTEGER NOT NULL,
    next_gap     INTEGER,
    busy         INTEGER,
    PRIMARY KEY (decision_id, execution_id)
);
CREATE TABLE IF NOT EXISTS human_baseline (
    group_hash TEXT NOT NULL,
    hour       INTEGER NOT NULL,
    n_msgs     INTEGER NOT NULL,
    n_quoted   INTEGER NOT NULL,
    PRIMARY KEY (group_hash, hour)
);
CREATE TABLE IF NOT EXISTS follow_baseline (
    group_hash TEXT NOT NULL,
    hour       INTEGER NOT NULL,
    busy_band  TEXT NOT NULL,
    n_turns    INTEGER NOT NULL,
    n_followed INTEGER NOT NULL,
    PRIMARY KEY (group_hash, hour, busy_band)
);
CREATE TABLE IF NOT EXISTS labels (
    decision_id TEXT NOT NULL,
    kind        TEXT NOT NULL,
    label       TEXT NOT NULL,
    labeled_at  INTEGER NOT NULL,
    PRIMARY KEY (decision_id, kind)
);
"""

# outcomes 后来加的列：CREATE TABLE IF NOT EXISTS 不会给已有的表补列，旧库要逐个 ALTER
OUTCOMES_ADDED_COLUMNS = ("next_gap", "busy")


def open_readonly(path):
    """只读打开生产库。库不存在时直接退出，不建空库。"""
    if not os.path.isfile(path):
        raise SystemExit("数据库不存在：" + path)
    # 路径里可能有空格、中文或 ? 号：先转义再拼 URI
    uri = "file:" + quote(os.path.abspath(path)) + "?mode=ro"
    connection = sqlite3.connect(uri, uri=True)
    connection.row_factory = sqlite3.Row
    return connection


def require_tables(connection, names):
    """生产库缺表时给一句人话，不做部分结算。"""
    present = {row[0] for row in connection.execute(
        "SELECT name FROM sqlite_master WHERE type='table'")}
    missing = sorted(set(names) - present)
    if missing:
        raise SystemExit("缺少数据表（affect.enabled 打开过吗？）：" + ", ".join(missing))


def open_eval(path):
    """打开 eval.sqlite（不存在就建）。库外的本地数据，不入库，路径由 --out 传入。"""
    parent = os.path.dirname(os.path.abspath(path))
    if parent and not os.path.isdir(parent):
        os.makedirs(parent, exist_ok=True)
    connection = sqlite3.connect(path)
    connection.row_factory = sqlite3.Row
    connection.executescript(EVAL_SCHEMA)
    version = meta_get(connection, "schema_version")
    if version is None:
        meta_set(connection, "schema_version", SCHEMA_VERSION)
    elif version != SCHEMA_VERSION:
        raise SystemExit("eval 库的结构版本是 {}，脚本要 {}；请换一个 --out 路径重来"
                         .format(version, SCHEMA_VERSION))
    add_missing_columns(connection)
    ensure_salt(connection)
    connection.commit()
    return connection


def add_missing_columns(connection):
    """给旧库的 outcomes 补上后来加的列，已有的行不动（新列为空）。"""
    present = {row["name"] for row in connection.execute("PRAGMA table_info(outcomes)")}
    for column in OUTCOMES_ADDED_COLUMNS:
        if column not in present:
            connection.execute("ALTER TABLE outcomes ADD COLUMN {} INTEGER".format(column))


def meta_get(connection, key):
    row = connection.execute("SELECT value FROM meta WHERE key = ?", (key,)).fetchone()
    return row["value"] if row is not None else None


def meta_set(connection, key, value):
    connection.execute(
        "INSERT INTO meta (key, value) VALUES (?, ?)"
        " ON CONFLICT(key) DO UPDATE SET value = excluded.value", (key, value))


def ensure_salt(connection):
    """取本 eval 库的盐；没有就随机生成一把（首次运行）。"""
    salt = meta_get(connection, "salt")
    if not salt:
        salt = os.urandom(16).hex()
        meta_set(connection, "salt", salt)
    return salt


def group_hash(salt, group_id):
    """群号的派生标识：sha256(盐 + 群号) 的前 12 位。eval 库里只存这个，不存群号。"""
    digest = hashlib.sha256((salt + str(int(group_id))).encode("utf-8")).hexdigest()
    return digest[:12]


def local_moment(timestamp):
    return datetime.fromtimestamp(int(timestamp))


def local_date(timestamp):
    """本地日期 YYYY-MM-DD（与 utils/LocalDate 的 currentLocalDateIso 同口径）。"""
    return local_moment(timestamp).strftime("%Y-%m-%d")


def local_day_bounds(day_text):
    """'YYYY-MM-DD' → (当天零点, 次日零点) 的 unix 秒。"""
    try:
        start = datetime.strptime(day_text, "%Y-%m-%d")
    except ValueError:
        raise SystemExit("日期要 YYYY-MM-DD：" + str(day_text))
    end = start + timedelta(days=1)
    return int(start.timestamp()), int(end.timestamp())


def local_hour_bounds(timestamp):
    """某时刻所在本地小时的 (起, 止) unix 秒。"""
    start = local_moment(timestamp).replace(minute=0, second=0, microsecond=0)
    end = start + timedelta(hours=1)
    return int(start.timestamp()), int(end.timestamp())


def iso_week(timestamp):
    """→ (周键 '2026-W49', 那周周一的日期 '2026-11-30')。周一到周日算一周。"""
    moment = local_moment(timestamp)
    year, week, _ = moment.isocalendar()
    monday = moment.date() - timedelta(days=moment.weekday())
    return "{}-W{:02d}".format(year, week), monday.strftime("%Y-%m-%d")


def parse_time_argument(text):
    """ISO 日期/时间（按本地时区）或 unix 秒 → unix 秒。"""
    if text is None:
        return None
    stripped = text.strip()
    if stripped.lstrip("-").isdigit():
        return int(stripped)
    try:
        return int(datetime.fromisoformat(stripped).timestamp())
    except ValueError:
        raise SystemExit("时间要 ISO 日期/时间或 unix 秒：" + text)


def percentile(values, fraction):
    """分位数（最近秩，不插值）。空列表返回 None。"""
    ordered = sorted(values)
    if not ordered:
        return None
    index = max(0, min(len(ordered) - 1, int(round(fraction * (len(ordered) - 1)))))
    return ordered[index]


def busy_band(busy):
    """开口前的热闹程度分三档。她与群友只在同一档里比，免得把“群里本来就热闹”算成有人接话。"""
    if busy == 0:
        return "0"
    return "1-3" if busy <= 3 else "4+"


def ratio_text(numerator, denominator):
    if not denominator:
        return "n/a（0 条）"
    return "{:.1f}%（{}/{}）".format(100.0 * numerator / denominator, numerator, denominator)


# ---- 分组（WP2 的对照：C++ 侧必须与这里一字不差）----

FNV_OFFSET_BASIS = 14695981039346656037
FNV_PRIME = 1099511628211
MASK64 = (1 << 64) - 1


def fnv1a64(text):
    """FNV-1a 64 位，按 UTF-8 字节。"""
    value = FNV_OFFSET_BASIS
    for byte in text.encode("utf-8"):
        value ^= byte
        value = (value * FNV_PRIME) & MASK64
    return value


def holdout_day(group_id, local_date_iso):
    """按（群，本地日期）分组：哈希为奇数是对照组（只带教导），偶数照常。

    返回 True 表示这一天这个群属于对照组。分组只在评测期内生效（2026-12-08 到 2027-01-01，ADR-042）。
    """
    return fnv1a64("{}|{}".format(int(group_id), local_date_iso)) % 2 == 1
