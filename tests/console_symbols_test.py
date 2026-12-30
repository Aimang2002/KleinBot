#!/usr/bin/env python3
"""kleinbot_console 里不能有 QQ / OneBot 的代码：对编出来的程序查符号。

同一份名单对主程序查，每一个都应当查得到。查不到说明名字改了、这条检查已经不起作用，同样算失败。
"""

import argparse
import subprocess

QQ_SYMBOLS = (
    "OneBot",
    "onebot::",
    "MyWebSocket",
    "MyReverseWebSocket",
    "WebSocketApiChannel",
    "HttpApiChannel",
    "DeliveryReceiptRegistry",
    "GroupListService",
    "TypingIndicator",
    "CapabilityBroker",
    "FriendRequestNotifier",
    "TransportConfig",
)
# 暂时断不开的，写明是哪条依赖带进来的。断开之后要从这里删掉，留着同样算失败
KNOWN_IN_CONSOLE = {
    "TransportConfig": "Bootstrap/RuntimeSettings.h 把 QQ 的连接配置和别的配置放在同一个结构里",
}


def symbols_of(nm, program):
    listing = subprocess.run([nm, "-C", program], check=True, capture_output=True, text=True).stdout
    assert " main\n" in listing, f"{program} 里读不到符号，是不是被去掉了"
    return listing


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--nm", required=True)
    parser.add_argument("--console", required=True)
    parser.add_argument("--bot", required=True)
    args = parser.parse_args()

    console = symbols_of(args.nm, args.console).splitlines()
    bot = symbols_of(args.nm, args.bot)
    problems = [f"主程序里也查不到 {name}：名字改了？请更新名单" for name in QQ_SYMBOLS if name not in bot]
    for name in QQ_SYMBOLS:
        found = [line for line in console if name in line]
        if name in KNOWN_IN_CONSOLE:
            if not found:
                problems.append(f"{name} 已经不在 kleinbot_console 里，从 KNOWN_IN_CONSOLE 删掉")
        elif found:
            problems.append(f"kleinbot_console 里有 {name}（{len(found)} 处），例如：{found[0].strip()}")
    for problem in problems:
        print(problem)
    return 1 if problems else 0


if __name__ == "__main__":
    raise SystemExit(main())
