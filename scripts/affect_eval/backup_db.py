#!/usr/bin/env python3
"""每晚备份（WP1.5）：SQLite 在线备份 + 完整性检查，保留最近若干份。

库里是 WAL 模式，不能直接复制文件；这里用 SQLite 的在线备份 API（``Connection.backup``，
与 sqlite3 命令行的 ``.backup`` 是同一个 API）。服务器上没有 sqlite3 命令行工具，所以用
Python 标准库实现；行为与 ``sqlite3 <库> ".backup '<目标>'"`` 后再查 ``PRAGMA integrity_check`` 等价。

只读打开源库，不写它。备份成功后按文件名的时刻排序，只保留最近 ``--keep`` 份（默认 14），
删掉的都是本脚本按 ``<前缀>-YYYYmmdd-HHMMSS.db`` 命名的文件，不碰目录里的别的东西。
"""

import argparse
import os
import re
import sqlite3
from urllib.parse import quote
import sys
import time


def derive_prefix(source_path):
    name = os.path.basename(source_path)
    if name.startswith("."):
        name = name[1:]
    if name.endswith(".db"):
        name = name[:-3]
    return name or "backup"


def backup(source_path, target_dir, keep=14, prefix=None, now=None):
    if not os.path.isfile(source_path):
        raise SystemExit("数据库不存在：" + source_path)
    moment = time.localtime(now if now is not None else time.time())
    created_dir = not os.path.isdir(target_dir)
    os.makedirs(target_dir, mode=0o700, exist_ok=True)
    if created_dir:
        os.chmod(target_dir, 0o700)
    prefix = prefix or derive_prefix(source_path)
    name = "{}-{}.db".format(prefix, time.strftime("%Y%m%d-%H%M%S", moment))
    target_path = os.path.join(target_dir, name)
    if os.path.exists(target_path):
        raise SystemExit("目标已存在，稍等一秒再跑：" + target_path)

    source = sqlite3.connect(
        "file:" + quote(os.path.abspath(source_path)) + "?mode=ro", uri=True)
    target = sqlite3.connect(target_path)
    try:
        source.backup(target)
    finally:
        target.close()
        source.close()

    # 备份里是聊天记录：先收紧权限，再做完整性检查
    os.chmod(target_path, 0o600)
    check = sqlite3.connect(target_path)
    try:
        result = check.execute("PRAGMA integrity_check").fetchall()
    finally:
        check.close()
    if result != [("ok",)]:
        raise SystemExit("备份的完整性检查没通过：{}；文件留在 {}"
                         .format(result, target_path))

    removed = prune(target_dir, prefix, keep)
    return target_path, os.path.getsize(target_path), removed


def backup_files(target_dir, prefix):
    """只认本脚本命名出来的文件：<前缀>-YYYYmmdd-HHMMSS.db（时刻定宽，按文件名排序即按时间排序）。"""
    exact = re.compile(r"^" + re.escape(prefix) + r"-\d{8}-\d{6}\.db$")
    files = []
    for name in os.listdir(target_dir):
        if not exact.match(name):
            continue
        files.append(os.path.join(target_dir, name))
    return sorted(files)


def prune(target_dir, prefix, keep):
    """只保留最近 keep 份（文件名里带时刻，按名排序即按时间排序）。"""
    files = backup_files(target_dir, prefix)
    if keep <= 0 or len(files) <= keep:
        return []
    removed = []
    for path in files[:len(files) - keep]:
        os.remove(path)
        removed.append(path)
    return removed


def main(argv=None):
    parser = argparse.ArgumentParser(description="生产库在线备份（只读源库，保留最近若干份）")
    parser.add_argument("--db", required=True, help="要备份的 SQLite 文件")
    parser.add_argument("--dir", required=True, help="备份目录（放仓库外）")
    parser.add_argument("--keep", type=int, default=14, help="保留最近几份，默认 14")
    parser.add_argument("--prefix", help="备份文件名前缀，默认从库名推出来")
    parser.add_argument("--now", type=int, help=argparse.SUPPRESS)
    args = parser.parse_args(argv)

    target_path, size, removed = backup(args.db, args.dir, args.keep, args.prefix, args.now)
    print("备份完成：{}（{:.1f} MB），完整性检查通过；保留最近 {} 份{}".format(
        target_path, size / 1024.0 / 1024.0, args.keep,
        "，删掉 {} 份旧备份".format(len(removed)) if removed else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
