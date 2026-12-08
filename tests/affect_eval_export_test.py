#!/usr/bin/env python3
"""scripts/affect_eval/export_today.py 的回归测试：临时库（与生产库同样的列），不联网、不调模型。

测三样东西：现场切在哪（她这一轮自己说的那句不带）、号码都换成虚构的、认识与卡片按取用范围带。
"""

import argparse
import importlib.util
import json
import os
import sqlite3
import stat
import sys
import tempfile
import unittest

SCRIPT = None

GROUP = 880001234
OTHER_GROUP = 880009999
BOT = 300000001
MANAGER = 300000002
ALICE = 400000011
BOB = 400000012
ABSENT = 400000013

DDL = """
CREATE TABLE group_messages (seq INTEGER PRIMARY KEY, group_id INTEGER NOT NULL, user_id INTEGER NOT NULL,
 nickname TEXT NOT NULL, text TEXT NOT NULL, ts INTEGER NOT NULL, mentions_bot INTEGER NOT NULL DEFAULT 0,
 is_self INTEGER NOT NULL DEFAULT 0, message_id TEXT NOT NULL DEFAULT '', reply_to_message_id TEXT NOT NULL DEFAULT '');
CREATE TABLE affect_decisions (decision_id TEXT PRIMARY KEY, created_at INTEGER NOT NULL, source TEXT NOT NULL,
 group_id INTEGER NOT NULL DEFAULT 0, user_id INTEGER NOT NULL DEFAULT 0, trigger_message_id TEXT NOT NULL DEFAULT '',
 plan_json TEXT NOT NULL, policy_version TEXT NOT NULL DEFAULT '', plan_version TEXT NOT NULL DEFAULT '',
 state_json TEXT NOT NULL DEFAULT '{}', fallback_reason TEXT NOT NULL DEFAULT '');
CREATE TABLE affect_executions (execution_id TEXT PRIMARY KEY, decision_id TEXT NOT NULL, created_at INTEGER NOT NULL,
 status TEXT NOT NULL, actual_text TEXT NOT NULL DEFAULT '', outbound_message_id TEXT NOT NULL DEFAULT '',
 deviation_reason TEXT NOT NULL DEFAULT '', recall_json TEXT NOT NULL DEFAULT '{}');
CREATE TABLE affect_knowledge (id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL,
 scope_group INTEGER NOT NULL DEFAULT 0, scope_user INTEGER NOT NULL DEFAULT 0, key TEXT NOT NULL, text TEXT NOT NULL,
 search_text TEXT NOT NULL DEFAULT '', strength REAL NOT NULL, status TEXT NOT NULL, version INTEGER NOT NULL,
 created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, last_confirmed_at INTEGER NOT NULL);
CREATE TABLE affect_knowledge_history (id INTEGER PRIMARY KEY AUTOINCREMENT, knowledge_id INTEGER NOT NULL,
 version INTEGER NOT NULL, text TEXT NOT NULL, search_text TEXT NOT NULL DEFAULT '', strength REAL NOT NULL,
 status TEXT NOT NULL, change TEXT NOT NULL, origin TEXT NOT NULL, evidence_json TEXT NOT NULL DEFAULT '{}',
 run_id TEXT NOT NULL DEFAULT '', created_at INTEGER NOT NULL);
CREATE TABLE memory_current_facts (user_id INTEGER NOT NULL, memory_key TEXT NOT NULL, subject_key TEXT NOT NULL,
 predicate TEXT NOT NULL, value_text TEXT NOT NULL, memory_type TEXT NOT NULL DEFAULT 'profile',
 canonical_text TEXT NOT NULL DEFAULT '', search_text TEXT NOT NULL DEFAULT '', updated_at INTEGER NOT NULL DEFAULT 0,
 active INTEGER NOT NULL DEFAULT 1, PRIMARY KEY(user_id, subject_key, predicate));
"""

T0 = 1796700000


def load(path):
    sys.path.insert(0, os.path.dirname(path))
    spec = importlib.util.spec_from_file_location("export_today", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ExportTest(unittest.TestCase):
    def setUp(self):
        self.module = load(SCRIPT)
        self.directory = tempfile.TemporaryDirectory()
        self.db_path = os.path.join(self.directory.name, "prod.db")
        db = sqlite3.connect(self.db_path)
        db.executescript(DDL)
        say = "INSERT INTO group_messages (group_id,user_id,nickname,text,ts,mentions_bot,is_self,message_id," \
              "reply_to_message_id) VALUES (?,?,?,?,?,?,?,?,?)"
        db.execute(say, (GROUP, ALICE, "阿青", "今天好冷", T0, 0, 0, "a1", ""))
        db.execute(say, (GROUP, BOB, "老余", "@{} 你那边呢".format(ALICE), T0 + 30, 0, 0, "b1", "a1"))
        db.execute(say, (GROUP, MANAGER, "店长", "加件衣服", T0 + 60, 0, 0, "c1", ""))
        db.execute(say, (GROUP, BOT, "小满", "我这里也冷", T0 + 95, 0, 1, "s1", ""))       # 第一轮她说的
        db.execute(say, (GROUP, ALICE, "阿青", "小满你觉得呢", T0 + 200, 1, 0, "a2", ""))
        db.execute(say, (OTHER_GROUP, ABSENT, "路人", "别的群的话", T0 + 10, 0, 0, "x1", ""))
        decide = "INSERT INTO affect_decisions (decision_id,created_at,source,group_id,plan_json) VALUES (?,?,?,?,'{}')"
        run = "INSERT INTO affect_executions (execution_id,decision_id,created_at,status,actual_text) VALUES (?,?,?,?,?)"
        db.execute(decide, ("d1", T0 + 96, "engagement_turn", GROUP))
        db.execute(run, ("e1", "d1", T0 + 96, "sent", "我这里也冷"))
        db.execute(decide, ("d2", T0 + 203, "engagement_turn", GROUP))
        db.execute(run, ("e2", "d2", T0 + 203, "skipped", ""))
        db.execute(decide, ("d3", T0 + 204, "engagement_turn", GROUP))     # 同一个现场，不重复出题
        db.execute(decide, ("d4", T0 + 50, "engagement_cold_entry", GROUP))  # 冷启动不出题
        know = "INSERT INTO affect_knowledge (kind,scope_group,scope_user,key,text,strength,status,version," \
               "created_at,updated_at,last_confirmed_at) VALUES (?,?,?,?,?,?,?,1,0,0,0)"
        rows = [("habit", 0, 0, "k1", "当群里喊冷时，我先接一句", 0.8, "active"),
                ("habit", 0, 0, "k2", "退掉的认识", 0.5, "retired"),
                ("habit", OTHER_GROUP, 0, "k3", "别的群的认识", 0.6, "active"),
                ("group", GROUP, 0, "k4", "这个群晚上才热闹", 0.6, "active"),
                ("person", 0, ALICE, "k5", "阿青怕冷", 0.6, "active"),
                ("person", 0, ABSENT, "k6", "不在场的人", 0.6, "active"),
                ("habit", 0, 0, "k7", "教过的规矩", 1.0, "active")]
        for index, row in enumerate(rows, start=1):
            db.execute(know, row)
            db.execute("INSERT INTO affect_knowledge_history (knowledge_id,version,text,strength,status,change,origin,"
                       "created_at) VALUES (?,1,?,?,?,'add',?,0)",
                       (index, row[4], row[5], row[6], "teaching" if row[3] == "k7" else "reflection"))
        fact = "INSERT INTO memory_current_facts (user_id,memory_key,subject_key,predicate,value_text) VALUES (?,?,?,?,?)"
        db.execute(fact, (ALICE, "card.note1", "user:self", "card.note1", "住在北方"))
        db.execute(fact, (ALICE, "hobby", "user:self", "hobby", "不是卡片的事实"))
        db.execute(fact, (0, "g", "group:{}".format(GROUP), "card.常聊的话题", "天气"))
        db.execute(fact, (0, "g2", "group:{}".format(OTHER_GROUP), "card.常聊的话题", "别的群"))
        db.commit()
        db.close()
        self.bot = {"id": BOT, "manager": MANAGER, "name": "小满", "aliases": ""}

    def tearDown(self):
        self.directory.cleanup()

    def export(self, **kwargs):
        out = os.path.join(self.directory.name, "scenes")
        connection = self.module.evallib.open_readonly(self.db_path)
        try:
            written, skipped = self.module.export(connection, out, self.bot, "人格", "事实", **kwargs)
        finally:
            connection.close()
        return out, written, skipped

    def test_each_real_turn_becomes_one_scene_cut_before_her_own_line(self):
        out, written, skipped = self.export()
        self.assertEqual([scene["id"] for scene in written], ["real-001", "real-002"])
        self.assertEqual(skipped, 1, "同一个现场的第二个决定不重复出题")
        first, second = written
        self.assertEqual([line["text"] for line in first["lines"]][-1], "加件衣服", "她这一轮说的那句不带")
        self.assertEqual(first["expect"], "speak")
        self.assertEqual(first["trigger"], "lull")
        self.assertEqual(second["expect"], "silent")
        self.assertEqual(second["trigger"], "address")
        self.assertTrue(second["lines"][-2]["self"], "她早先说过的话照常在现场里")
        self.assertEqual([line["ts"] for line in first["lines"]], [0, 30, 60])
        self.assertEqual(first["lines"][1]["reply_to"], first["lines"][0]["id"])
        self.assertLessEqual(first["end_clock"], self.module.MAX_END_CLOCK)
        self.assertEqual(stat.S_IMODE(os.stat(out).st_mode), 0o700)
        self.assertEqual(stat.S_IMODE(os.stat(os.path.join(out, "real-001.json")).st_mode), 0o600)

    def test_no_real_number_survives(self):
        out, written, _ = self.export()
        for name in os.listdir(out):
            with open(os.path.join(out, name), encoding="utf-8") as handle:
                text = handle.read()
            for number in (GROUP, OTHER_GROUP, BOT, MANAGER, ALICE, BOB, ABSENT):
                self.assertNotIn(str(number), text)
        first = written[0]
        self.assertEqual([line["user"] for line in first["lines"]], [1001, 1002, self.module.SCENE_MANAGER])
        self.assertEqual(first["lines"][1]["text"], "@1001 你那边呢", "正文里的号一并换掉")

    def test_knowledge_and_cards_follow_the_recall_scope(self):
        _, written, _ = self.export()
        scene = written[0]
        by_text = {item["text"]: item for item in scene["knowledge"]}
        self.assertEqual(set(by_text), {"当群里喊冷时，我先接一句", "这个群晚上才热闹", "阿青怕冷", "教过的规矩"})
        self.assertEqual(by_text["阿青怕冷"]["user"], 1001)
        self.assertTrue(by_text["这个群晚上才热闹"]["here"])
        self.assertTrue(by_text["教过的规矩"]["teaching"])
        self.assertFalse(by_text["当群里喊冷时，我先接一句"]["teaching"])
        self.assertEqual(scene["group_card"], [{"attribute": "常聊的话题", "value": "天气"}])
        alice = next(person for person in scene["people"] if person["user"] == 1001)
        self.assertEqual(alice["slots"], [{"predicate": "card.note1", "value": "住在北方"}])
        self.assertEqual(scene["soul"], "人格")

    def test_window_limits_and_repository_guard(self):
        _, written, _ = self.export(max_lines=2)
        self.assertEqual(len(written[0]["lines"]), 2)
        _, written, _ = self.export(max_span=40)
        self.assertEqual([line["text"] for line in written[0]["lines"]], ["@1501 你那边呢", "加件衣服"],
                         "不在这一题现场的群友，正文里提到的号也换掉")
        self.assertEqual(written[0]["lines"][0]["reply_to"], "older", "被回复的那句不在现场里，也要留下“回复过”")
        _, written, _ = self.export(limit=1)
        self.assertEqual(len(written), 1)
        _, written, _ = self.export(since=T0 + 100, prefix="real-20261209")
        self.assertEqual([scene["id"] for scene in written], ["real-20261209-001"], "只出新时刻，题号带日期")
        self.assertEqual(written[0]["trigger"], "address")
        repository = os.path.join(self.directory.name, "repo")
        os.makedirs(os.path.join(repository, ".git"))
        self.assertTrue(self.module.inside_repository(os.path.join(repository, "a", "b")))
        self.assertFalse(self.module.inside_repository(os.path.join(self.directory.name, "elsewhere")))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--script", required=True)
    known, rest = parser.parse_known_args()
    SCRIPT = os.path.abspath(known.script)
    unittest.main(argv=[sys.argv[0]] + rest)
