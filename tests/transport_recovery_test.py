#!/usr/bin/env python3
"""传输层出错后能不能自己恢复（#40）。

与 transport_contract_test.py 共用同一个驱动程序和同一套收发函数：脚本扮演协议端，
故意占端口、不回握手、不回 pong，看 Klein 这边多久恢复、停止时退得快不快。
等待一律等“某件事发生”，不靠固定睡眠；上限给得很宽，只用来在真的卡住时结束测试。
"""

import argparse
import contextlib
import hashlib
import hmac
import http.client
import json
import os
import re
import resource
import socket
import subprocess
import threading
import time

from transport_contract_test import (
    EVENT,
    TOKEN,
    accept_upgrade,
    connect_with_retry,
    receive_any_frame,
    reverse_handshake,
    websocket_frame,
)

PATIENCE = 30       # 等一件事发生的上限（秒）
STOP_LIMIT = 2      # 停止信号发出后，进程必须在这么久内退出（秒）
NEVER = 600000      # 毫秒；设成它的时限在测试里不会到，能结束等待的只有停止信号

PING, PONG = 9, 10


def event_json(text):
    return json.dumps({**EVENT, "message": [{"type": "text", "data": {"text": text}}]})


class Driver:
    """跑一个常驻的驱动进程，收集它的输出。"""

    def __init__(self, path, mode, *ports, **timing):
        flags = [f"--{name.replace('_', '-')}={value}" for name, value in timing.items()]
        self.process = subprocess.Popen(
            [path, mode, *map(str, ports), "--serve", *flags],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.lines = []
        self.changed = threading.Condition()
        self.readers = [threading.Thread(target=self._collect, args=(stream,), daemon=True)
                        for stream in (self.process.stdout, self.process.stderr)]
        for reader in self.readers:
            reader.start()

    def _collect(self, stream):
        for line in stream:
            with self.changed:
                self.lines.append(line.rstrip("\n"))
                self.changed.notify_all()

    def __enter__(self):
        return self

    def __exit__(self, kind, *_):
        if kind is not None:
            state = self.process.poll()
            print(f"---- 驱动{'还在运行' if state is None else f'已退出，返回 {state}'}，输出 ----")
            print("\n".join(self.lines[-40:]))
        if self.process.poll() is None:
            self.process.kill()
        self.process.wait()

    def command(self, text):
        self.process.stdin.write(text + "\n")
        self.process.stdin.flush()

    def wait_until(self, condition, what):
        with self.changed:
            if not self.changed.wait_for(lambda: condition(self.lines), timeout=PATIENCE):
                raise AssertionError(f"等了 {PATIENCE} 秒没有等到：{what}")

    def results(self, marker):
        prefix = f"CONTRACT_{marker} "
        return [json.loads(line[len(prefix):]) for line in self.lines if line.startswith(prefix)]

    def wait_for_events(self, *texts):
        def received(_):
            return [event["plain_text"] for event in self.results("EVENT")] == list(texts)
        self.wait_until(received, f"事件依次是 {texts}")

    def wait_for_log(self, text, times=1):
        self.wait_until(lambda lines: sum(text in line for line in lines) >= times, f"日志里有“{text}”")

    def count_log(self, text):
        return sum(text in line for line in self.lines)

    def stop_quickly(self):
        started = time.monotonic()
        self.command("stop")
        try:
            code = self.process.wait(timeout=STOP_LIMIT)
        except subprocess.TimeoutExpired:
            raise AssertionError(f"停止信号发出 {STOP_LIMIT} 秒后还没退出") from None
        assert code == 0, code
        return time.monotonic() - started


@contextlib.contextmanager
def no_new_descriptors(process):
    """让进程开不出新的描述符：accept 会以“打开的文件过多”失败。"""
    limits = resource.prlimit(process.pid, resource.RLIMIT_NOFILE)
    resource.prlimit(process.pid, resource.RLIMIT_NOFILE, (3, limits[1]))
    try:
        yield
    finally:
        resource.prlimit(process.pid, resource.RLIMIT_NOFILE, limits)


RESERVED = []


def reserve_port():
    """要一个系统分配的端口，并一直占着：只绑定、不监听，驱动仍能在上面监听，
    但系统不会再把它分给别的连接。放开再用的话，忙的时候偶尔会被抢走。"""
    holder = socket.socket()
    holder.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    holder.bind(("127.0.0.1", 0))
    RESERVED.append(holder)
    return holder.getsockname()[1]


def listen_on(port=0, backlog=16):
    listener = socket.socket()
    listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    listener.bind(("127.0.0.1", port))
    listener.listen(backlog)
    listener.settimeout(PATIENCE)
    return listener


# ---- HTTP 事件服务 ----

def http_request(text):
    body = event_json(text).encode()
    signature = hmac.new(TOKEN.encode(), body, hashlib.sha1).hexdigest()
    head = ("POST /onebot/events HTTP/1.1\r\nHost: x\r\nContent-Type: application/json\r\n"
            f"X-Signature: sha1={signature}\r\nContent-Length: {len(body)}\r\n\r\n").encode()
    return head, body


def open_connection(port):
    connection = connect_with_retry(port)
    connection.settimeout(PATIENCE)
    return connection


def wait_until_closed(connection):
    with contextlib.suppress(ConnectionResetError):
        while connection.recv(1024):
            pass


def read_status(connection):
    response = http.client.HTTPResponse(connection)
    response.begin()
    return response.status


def post_event(port, text):
    with open_connection(port) as connection:
        connection.sendall(b"".join(http_request(text)))
        return read_status(connection)


def http_driver(path, port, **timing):
    # API 那一侧用不到：没有投递就不会去连
    return Driver(path, "http", reserve_port(), port, **{"relisten": 100, **timing})


def http_recovers_when_port_is_released(path):
    port = reserve_port()
    occupier = listen_on(port)
    with http_driver(path, port) as driver:
        driver.wait_for_log("已被占用")
        occupier.close()
        assert post_event(port, "after-release") == 204
        driver.wait_for_events("after-release")
        driver.wait_for_log("恢复")
        driver.stop_quickly()


def http_recovers_after_accept_error(path):
    port = reserve_port()
    with http_driver(path, port, request=NEVER, order_grace=0) as driver:
        assert post_event(port, "before") == 204
        # 出错时已经连上、还没发完的请求不能因为重建监听而丢掉
        with open_connection(port) as unfinished:
            head, body = http_request("unfinished")
            unfinished.sendall(head)
            # 按先后接受连接：后连的已经得到答复，说明上面那条已被接受、正在等它发完
            assert post_event(port, "follower") == 204
            with no_new_descriptors(driver.process):
                with open_connection(port):
                    unfinished.sendall(body)
                    assert read_status(unfinished) == 204
                    driver.wait_for_log("事件服务异常")
        assert post_event(port, "after") == 204
        driver.wait_for_events("before", "follower", "unfinished", "after")
        driver.stop_quickly()


def http_silent_clients_do_not_block_events(path):
    port = reserve_port()
    with http_driver(path, port, request=NEVER, order_grace=100) as driver:
        silent = [open_connection(port) for _ in range(5)]
        slow = open_connection(port)
        slow.sendall(b"POST /onebot/events HTTP/1.1\r\nHost:")
        assert post_event(port, "not-blocked") == 204
        driver.wait_for_events("not-blocked")
        driver.stop_quickly()
        for connection in [*silent, slow]:
            connection.close()


def http_many_silent_clients_do_not_exhaust_the_server(path):
    port = reserve_port()
    with http_driver(path, port, request=NEVER, order_grace=0) as driver:
        silent = [open_connection(port) for _ in range(100)]
        assert post_event(port, "still-served") == 204
        # 同时保留的连接有上限：最早的那个被断开
        wait_until_closed(silent[0])
        for connection in silent:
            connection.close()
        driver.stop_quickly()


def http_keeps_arrival_order(path):
    port = reserve_port()
    with http_driver(path, port, request=NEVER, order_grace=NEVER) as driver:
        with open_connection(port) as first, open_connection(port) as second:
            head, body = http_request("first")
            first.sendall(head)
            second.sendall(b"".join(http_request("second")))
            second.settimeout(0.3)
            try:
                raise AssertionError(f"后到的先被处理了：{second.recv(100)}")
            except socket.timeout:
                pass
            second.settimeout(PATIENCE)
            first.sendall(body)
            assert read_status(first) == 204
            assert read_status(second) == 204
        driver.wait_for_events("first", "second")
        driver.stop_quickly()


def http_bad_requests_only_affect_themselves(path):
    port = reserve_port()
    with http_driver(path, port) as driver:
        with open_connection(port) as reset:
            reset.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, b"\1\0\0\0\0\0\0\0")
        with open_connection(port) as garbage:
            garbage.sendall(b"\x16\x03\x01 not http\r\n\r\n")
            assert read_status(garbage) == 400
        assert post_event(port, "fine") == 204
        driver.wait_for_events("fine")
        driver.stop_quickly()


def http_stops_in_every_stage(path):
    port = reserve_port()
    with http_driver(path, port, request=NEVER) as driver:
        with open_connection(port) as half:
            half.sendall(b"POST /onebot/events HTTP/1.1\r\n")
            driver.stop_quickly()
    with listen_on(port):
        with http_driver(path, port, relisten=NEVER) as driver:
            driver.wait_for_log("已被占用")
            driver.stop_quickly()


# ---- WebSocket：两种模式只有建立连接的办法不同，会话的检查共用 ----

class Peer:
    """扮演协议端的一条已建立的 WebSocket 连接。"""

    def __init__(self, connection, masked):
        self.connection = connection
        self.masked = masked
        connection.settimeout(PATIENCE)

    def send(self, payload, opcode=1):
        self.connection.sendall(websocket_frame(payload, self.masked, opcode))

    def send_event(self, text):
        self.send(event_json(text))

    def receive_action(self):
        """收下一条动作；途中的 ping 照规范回 pong。"""
        while True:
            opcode, payload = receive_any_frame(self.connection)
            if opcode == 1:
                return json.loads(payload)
            if opcode == PING:
                self.send(payload, PONG)

    def answer_pings(self, count):
        while count > 0:
            opcode, payload = receive_any_frame(self.connection)
            assert opcode == PING, (opcode, payload)
            self.send(payload, PONG)
            count -= 1

    def wait_closed_without_answering(self):
        """只收不回，直到对方关掉连接。返回期间收到的 ping 数。"""
        pings = 0
        try:
            while True:
                opcode, _ = receive_any_frame(self.connection)
                pings += opcode == PING
        except (RuntimeError, ConnectionResetError):
            return pings


class ReverseMode:
    """协议端主动连进来，Klein 监听。"""
    name = "reverse_websocket"

    def __init__(self):
        self.port = reserve_port()

    def driver(self, path, **timing):
        return Driver(path, self.name, self.port, **{"relisten": 100, "handshake": 10000, **timing})

    def connect(self):
        connection, response = reverse_handshake(self.port, TOKEN)
        assert response.startswith("HTTP/1.1 101"), response
        return Peer(connection, masked=True)

    def close(self):
        pass


class ForwardMode:
    """Klein 主动连出，协议端监听。"""
    name = "forward_websocket"

    def __init__(self):
        self.listener = listen_on()
        self.port = self.listener.getsockname()[1]

    def driver(self, path, **timing):
        return Driver(path, self.name, self.port, **{"reconnect": 100, **timing})

    def accept(self):
        connection, _ = self.listener.accept()
        connection.settimeout(PATIENCE)
        return connection

    def connect(self):
        connection = self.accept()
        accept_upgrade(connection)
        return Peer(connection, masked=False)

    def close(self):
        self.listener.close()


def silent_peer_is_dropped(path, mode):
    """对端断网：连接没有关，但再也没有任何回应。"""
    with mode.driver(path, idle=1000) as driver:
        dead = mode.connect()
        dead.send_event("before")
        driver.wait_for_events("before")
        driver.command("send lost")
        assert dead.receive_action()["params"]["message"][0]["data"]["text"] == "lost"
        driver.command("call")
        assert dead.receive_action()["action"] == "get_status"
        pings = dead.wait_closed_without_answering()
        assert pings == 1, pings

        # 断开时：发出去没等到答复的，回执是“不知道”；等结果的调用立即按失败返回
        driver.wait_until(lambda _: driver.results("RECEIPT"), "回执")
        assert driver.results("RECEIPT") == [{"id": "lost", "status": "unknown"}]
        driver.wait_until(lambda _: driver.results("CALL"), "调用返回")
        assert driver.results("CALL") == [{"network_error": True}]
        driver.wait_for_log("没有任何回应")

        # 断开期间投递的留在队列里，新连接上发出一次；已经发过的不重发
        driver.command("send queued")
        alive = mode.connect()
        assert alive.receive_action()["params"]["message"][0]["data"]["text"] == "queued"
        alive.send_event("after")
        driver.wait_for_events("before", "after")
        driver.stop_quickly()


def quiet_peer_that_answers_pings_is_kept(path, mode):
    with mode.driver(path, idle=2000) as driver:
        peer = mode.connect()
        peer.answer_pings(6)    # 每次间隔半个时限，6 次就是安静了 3 个时限
        peer.send_event("still-here")
        driver.wait_for_events("still-here")
        assert driver.count_log("没有任何回应") == 0
        driver.stop_quickly()


def talking_peer_without_pong_is_kept(path, mode):
    """不回 pong、但一直有数据（例如 OneBot 心跳）的协议端也算活着。"""
    heartbeat = json.dumps({"post_type": "meta_event", "meta_event_type": "heartbeat"})
    with mode.driver(path, idle=2000) as driver:
        peer = mode.connect()
        until = time.monotonic() + 5
        while time.monotonic() < until:
            peer.send(heartbeat)
            time.sleep(0.05)
        peer.send_event("still-here")
        driver.wait_for_events("still-here")
        driver.stop_quickly()


def quiet_session_stops(path, mode):
    with mode.driver(path, idle=NEVER) as driver:
        peer = mode.connect()
        peer.send_event("connected")
        driver.wait_for_events("connected")
        driver.stop_quickly()


# ---- 只有监听的一方有的情形 ----

def reverse_recovers_when_port_is_released(path):
    mode = ReverseMode()
    occupier = listen_on(mode.port)
    with mode.driver(path) as driver:
        driver.wait_for_log("已被占用")
        occupier.close()
        mode.connect().send_event("after-release")
        driver.wait_for_events("after-release")
        driver.wait_for_log("恢复")
        driver.stop_quickly()


def reverse_recovers_after_accept_error(path):
    mode = ReverseMode()
    with mode.driver(path) as driver:
        connect_with_retry(mode.port).close()
        with no_new_descriptors(driver.process):
            # 连一下，让挂着的 accept 出错。连不上也行：说明它在准备接下一个连接时已经先出错了
            with contextlib.suppress(ConnectionRefusedError, ConnectionResetError):
                socket.create_connection(("127.0.0.1", mode.port), timeout=1).close()
            driver.wait_for_log("监听异常")
        mode.connect().send_event("after")
        driver.wait_for_events("after")
        driver.stop_quickly()


def reverse_stops_in_every_stage(path):
    mode = ReverseMode()
    with mode.driver(path, handshake=NEVER) as driver:
        connect_with_retry(mode.port).close()
        driver.stop_quickly()
    with mode.driver(path, handshake=NEVER) as driver:
        with connect_with_retry(mode.port) as half:
            half.sendall(b"GET /onebot HTTP/1.1\r\n")
            driver.stop_quickly()
    with listen_on(mode.port):
        with mode.driver(path, relisten=NEVER) as driver:
            driver.wait_for_log("已被占用")
            driver.stop_quickly()


# ---- 只有主动连的一方有的情形 ----

@contextlib.contextmanager
def full_backlog():
    """一个连不上的地址：积压队列塞满后，系统直接丢掉新的连接请求，对方只能干等。"""
    listener = listen_on(backlog=0)
    fillers = []
    for _ in range(4):
        filler = socket.socket()
        filler.setblocking(False)
        filler.connect_ex(listener.getsockname())
        fillers.append(filler)
    try:
        yield listener
    finally:
        for filler in fillers:
            filler.close()
        listener.close()


def forward_gives_up_unanswered_connect(path):
    with full_backlog() as listener:
        port = listener.getsockname()[1]
        with Driver(path, "forward_websocket", port, connect=200, reconnect=50) as driver:
            driver.wait_for_log("连接失败")
            driver.stop_quickly()


def forward_gives_up_unanswered_handshake(path):
    mode = ForwardMode()
    with mode.driver(path, handshake=300) as driver:
        driver.command("send queued")
        with mode.accept() as mute:     # 接受连接，但永远不回握手
            peer = mode.connect()
            assert peer.receive_action()["params"]["message"][0]["data"]["text"] == "queued"
            assert mute.recv(65536).startswith(b"GET /onebot")
        driver.wait_for_log("握手失败")
        driver.stop_quickly()
    mode.close()


def forward_does_not_flood_the_log(path):
    mode = ForwardMode()
    with mode.driver(path, reconnect=10) as driver:
        # 连上就断：协议端拒绝令牌时常见的样子
        for _ in range(20):
            accept_upgrade(mode.accept())
        peer = mode.connect()
        peer.send_event("stable")
        driver.wait_for_events("stable")
        errors = [re.sub(r"^\S*\[.*?\] ", "", line) for line in driver.lines if "ERROR: " in line]
        assert 1 <= len(errors) <= 4, errors
        assert len(set(errors)) == len(errors), errors
        assert 1 <= driver.count_log("连接成功") <= 5
        driver.wait_for_log("恢复")
        driver.stop_quickly()
    mode.close()


def forward_stops_in_every_stage(path):
    with full_backlog() as listener:
        with Driver(path, "forward_websocket", listener.getsockname()[1],
                    connect=NEVER, idle=NEVER) as driver:
            connecting = f"{listener.getsockname()[1]:04X} 02"
            wait_for_socket_state(driver, connecting)
            driver.stop_quickly()
    mode = ForwardMode()
    with mode.driver(path, handshake=NEVER) as driver:
        with mode.accept():
            driver.stop_quickly()
    mode.close()
    # 端口关掉之后：连接被拒，等着重试
    with mode.driver(path, reconnect=NEVER) as driver:
        driver.wait_for_log("服务器模式")
        driver.stop_quickly()


def wait_for_socket_state(driver, remote_and_state):
    """等到这个进程有一个指向该端口、处于该状态的连接（/proc/net/tcp 的十六进制写法）。"""
    deadline = time.monotonic() + PATIENCE
    while time.monotonic() < deadline:
        own = set()
        for descriptor in os.listdir(f"/proc/{driver.process.pid}/fd"):
            with contextlib.suppress(FileNotFoundError):    # 列出来之后可能刚好关了
                own.add(os.readlink(f"/proc/{driver.process.pid}/fd/{descriptor}"))
        with open("/proc/net/tcp") as table:
            for line in table:
                if f":{remote_and_state} " in line and f"socket:[{line.split()[9]}]" in own:
                    return
        time.sleep(0.02)
    raise AssertionError("没有等到连接进入预期状态")


def with_both_modes(check):
    checks = []
    for mode_type in (ForwardMode, ReverseMode):
        def run(path, mode_type=mode_type):
            mode = mode_type()
            try:
                check(path, mode)
            finally:
                mode.close()
        run.__name__ = f"{mode_type.name.split('_')[0]}_{check.__name__}"
        checks.append(run)
    return checks


CHECKS = [
    http_recovers_when_port_is_released,
    http_recovers_after_accept_error,
    http_silent_clients_do_not_block_events,
    http_many_silent_clients_do_not_exhaust_the_server,
    http_keeps_arrival_order,
    http_bad_requests_only_affect_themselves,
    http_stops_in_every_stage,
    reverse_recovers_when_port_is_released,
    reverse_recovers_after_accept_error,
    reverse_stops_in_every_stage,
    forward_gives_up_unanswered_connect,
    forward_gives_up_unanswered_handshake,
    forward_does_not_flood_the_log,
    forward_stops_in_every_stage,
    *with_both_modes(silent_peer_is_dropped),
    *with_both_modes(quiet_peer_that_answers_pings_is_kept),
    *with_both_modes(talking_peer_without_pong_is_kept),
    *with_both_modes(quiet_session_stops),
]


def part_of(checks, part):
    """“2/4” = 分成 4 份里的第 2 份。轮流发，哪一份都不漏、不重，新加的检查也自动在其中。"""
    number, total = map(int, part.split("/"))
    if not 1 <= number <= total:
        raise SystemExit(f"没有这一份：{part}")
    return checks[number - 1::total]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--driver", required=True)
    parser.add_argument("--only", default="", help="只跑名字里含有它的用例")
    parser.add_argument("--part", default="1/1", help="只跑其中一份，如 2/4；几份可以同时跑")
    parser.add_argument("--repeat", type=int, default=1)
    args = parser.parse_args()

    failed = []
    for check in (check for check in part_of(CHECKS, args.part) if args.only in check.__name__):
        for _ in range(args.repeat):
            started = time.monotonic()
            try:
                check(args.driver)
                verdict = "通过"
            except (AssertionError, OSError, RuntimeError) as error:
                verdict = f"失败：{type(error).__name__} {error}"
                failed.append(check.__name__)
            while RESERVED:
                RESERVED.pop().close()
            print(f"{check.__name__}  {time.monotonic() - started:.2f}s  {verdict}", flush=True)
    if failed:
        raise SystemExit(f"{len(failed)} 次失败：{sorted(set(failed))}")
    print("transport recovery passed")


if __name__ == "__main__":
    main()
