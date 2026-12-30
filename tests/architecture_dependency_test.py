#!/usr/bin/env python3

import argparse
import re
import tempfile
from pathlib import Path


INCLUDE_PATTERN = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
CORE_DIRECTORIES = {
    "ChatService",
    "Command",
    "Memory",
    "Message",
    "ModelApiCaller",
    "Network",
    "Perception",
    "Tool",
    "UserSession",
}
CONFIGURATION_FORBIDDEN_TARGETS = {
    "ChatService",
    "Memory",
    "Message",
    "ModelApiCaller",
    "Network",
}
# Bootstrap（运行时设置映射、活值集合、规则表、重载入口）只给组合根与面板用（ADR-023）：
# src 顶层的 main.cpp（owner 为 None）、Bootstrap 自身与 WebUI 之外，任何模块都不得包含
BOOTSTRAP_ALLOWED_OWNERS = {
    None,
    "Bootstrap",
    "WebUI",
}

SOURCE_SUFFIXES = {".h", ".hpp", ".cpp"}
# 模块层次，从低到高（ADR-045）：一个模块不得包含层次比它高的模块，同层互相包含允许。
# 模块名是 src 下的一级目录名；src 顶层的源文件用不带后缀的文件名（main.cpp → main）。
# 新增模块必须在这里登记，没登记的会报错
LAYERS = (
    ("Log", "utils", "Version"),
    ("Port", "ModelRegistry"),
    (
        "Configuration",
        "Network",
        "Protocol",
        "ModelApiCaller",
        "Persistence",
        "MessageQueue",
        "MessageSender",
    ),
    (
        "UserSession",
        "Memory",
        "Asset",
        "Reminder",
        "WebSearch",
        "WebFetch",
        "Health",
        "Outreach",
        "ComputerStatus",
        "submodules",
        "Affect",
    ),
    ("Tool", "Action", "Application", "ChatService", "Perception", "Command", "Event"),
    ("Message",),
    ("Bootstrap",),
    ("WebUI",),
    ("main",),
)
# 已知例外：（包含方，被包含方）→ 原因，路径相对 src。只登记暂时还没理顺的反向包含；
# 理顺之后要把对应的一条删掉，留着过期的条目同样会报错
KNOWN_UPWARD_INCLUDES = {
    ("Persistence/ConversationStore.cpp", "Memory/TextRecall.h"): (
        "历史检索复用长期记忆的词面匹配打分，这份通用算法还没挪到下层"
    ),
}


# 这几个函数返回进程内共享的静态缓冲，多线程同时调用是数据竞争。取本地时间统一走
# utils/LocalDate 的 localTimeOf；带 _r / _s 后缀的版本由调用方给缓冲，不在此列
STATIC_BUFFER_TIME_CALL = re.compile(r"\b(localtime|gmtime|ctime|asctime)\s*\(")
STATIC_BUFFER_TIME_ALLOWED = Path("utils/LocalDate.cpp")

# 每次 curl_easy_perform 之前都要经过 CurlRequestControl::configure（时限与停止信号，#41）。
# 按次数比：一个文件里发几处请求就要有几处 configure，免得只配了其中一处
CURL_PERFORM_CALL = re.compile(r"\bcurl_easy_perform\s*\(")
CURL_CONFIGURE_CALL = re.compile(r"\bCurlRequestControl::configure\s*\(")


def included_module(include: str):
    parts = [part for part in include.replace("\\", "/").split("/") if part not in {"", ".", ".."}]
    if "src" in parts:
        parts = parts[parts.index("src") + 1 :]
    return parts[0] if parts else None


def scan(source_root: Path):
    violations = []
    for path in sorted(source_root.rglob("*")):
        if path.suffix not in {".h", ".hpp", ".cpp"}:
            continue

        relative = path.relative_to(source_root)
        owner = relative.parts[0] if len(relative.parts) > 1 else None
        for line_number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            match = INCLUDE_PATTERN.match(line)
            if not match:
                continue

            target = included_module(match.group(1))
            if owner in CORE_DIRECTORIES and target == "Configuration":
                violations.append(
                    f"{relative}:{line_number}: core module {owner} must not include Configuration"
                )
            if owner == "Configuration" and target in CONFIGURATION_FORBIDDEN_TARGETS:
                violations.append(
                    f"{relative}:{line_number}: Configuration must not include {target}"
                )
            if target == "Bootstrap" and owner not in BOOTSTRAP_ALLOWED_OWNERS:
                violations.append(
                    f"{relative}:{line_number}: module {owner} must not include Bootstrap "
                    "(only main.cpp, Bootstrap and WebUI may)"
                )
    return violations


def scan_time_calls(source_root: Path):
    violations = []
    for path in sorted(source_root.rglob("*")):
        relative = path.relative_to(source_root)
        if path.suffix not in SOURCE_SUFFIXES or relative == STATIC_BUFFER_TIME_ALLOWED:
            continue
        for line_number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            # 行注释里提到函数名不算调用
            for name in STATIC_BUFFER_TIME_CALL.findall(line.partition("//")[0]):
                violations.append(
                    f"{relative}:{line_number}: {name} returns a shared static buffer and is not "
                    "thread-safe: use localTimeOf from utils/LocalDate.h"
                )
    return violations


def scan_curl_calls(source_root: Path):
    violations = []
    for path in sorted(source_root.rglob("*")):
        if path.suffix not in SOURCE_SUFFIXES:
            continue
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        # 行注释里提到函数名不算调用
        code = "\n".join(line.partition("//")[0] for line in lines)
        performed = len(CURL_PERFORM_CALL.findall(code))
        configured = len(CURL_CONFIGURE_CALL.findall(code))
        if performed > configured:
            violations.append(
                f"{path.relative_to(source_root)}: {performed} curl_easy_perform call(s) but only "
                f"{configured} CurlRequestControl::configure call(s): every request needs a time limit "
                "(utils/CurlRequestControl.h)"
            )
    return violations


def module_of(relative: Path):
    return relative.parts[0] if len(relative.parts) > 1 else relative.stem


def resolve_include(include: str, including_file: Path, source_root: Path, source_files):
    """把包含目标解析成 src 下的真实文件（相对 src 的路径）；不在 src 下的返回空列表。"""
    include = include.replace("\\", "/")
    for base in (including_file.parent, source_root, source_root.parent):
        candidate = (base / include).resolve()
        if candidate.is_file():
            return [candidate.relative_to(source_root)] if source_root in candidate.parents else []
    # CMake 的 include_directories 还列了若干模块目录，裸文件名（如 "ChatModel.h"）靠它们找到。
    # 这里不照抄那份目录清单，而是按路径结尾在 src 全部源文件里找；重名时每个都算
    tail = tuple(part for part in include.split("/") if part not in {"", ".", ".."})
    return [path for path in source_files if tail and path.parts[-len(tail) :] == tail]


def scan_layers(source_root: Path, layers, known_upward_includes):
    level_of = {module: level for level, modules in enumerate(layers) for module in modules}
    source_files = sorted(
        path.relative_to(source_root)
        for path in source_root.rglob("*")
        if path.is_file() and path.suffix in SOURCE_SUFFIXES
    )
    violations = [
        f"module {module} is not in the layer table: register it in LAYERS "
        "(tests/architecture_dependency_test.py)（把它登记进层次表）"
        for module in sorted({module_of(path) for path in source_files} - level_of.keys())
    ]

    used_exceptions = set()
    for relative in source_files:
        owner = module_of(relative)
        text = (source_root / relative).read_text(encoding="utf-8", errors="replace")
        for line_number, line in enumerate(text.splitlines(), 1):
            match = INCLUDE_PATTERN.match(line)
            if not match:
                continue
            for target_path in resolve_include(
                match.group(1), source_root / relative, source_root, source_files
            ):
                target = module_of(target_path)
                # 没登记的模块上面已经报过
                if owner not in level_of or target not in level_of:
                    continue
                if level_of[target] <= level_of[owner]:
                    continue
                key = (relative.as_posix(), target_path.as_posix())
                if key in known_upward_includes:
                    used_exceptions.add(key)
                    continue
                violations.append(
                    f"{relative}:{line_number}: module {owner} (layer {level_of[owner]}) must not "
                    f"include higher-layer module {target} (layer {level_of[target]}): {target_path}"
                )

    for including, included in sorted(known_upward_includes.keys() - used_exceptions):
        violations.append(
            f"stale known exception {including} -> {included}: "
            "remove it from KNOWN_UPWARD_INCLUDES（例外已不存在，从清单里删掉）"
        )
    return violations


def self_test():
    """不依赖真实源码树：在临时目录里造几个小模块，核对各条规则放行与报错的各种情形。"""
    layers = (("Low",), ("High",))

    def check(files, rule):
        with tempfile.TemporaryDirectory() as directory:
            source_root = Path(directory).resolve() / "src"
            for name, text in files.items():
                path = source_root / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            return rule(source_root)

    def run(files, known=None):
        return check(files, lambda source_root: scan_layers(source_root, layers, known or {}))

    def expect(violations, *fragments):
        assert len(violations) == len(fragments), violations
        for violation, fragment in zip(violations, fragments):
            assert fragment in violation, violations

    headers = {"Low/Low.h": "#include <string>\n", "High/High.h": "\n"}
    upward = "Low/Low.cpp:2: module Low (layer 0) must not include higher-layer module High"

    # 合法：上层包含下层、同模块包含、标准库
    expect(run({**headers, "High/High.cpp": '#include "High.h"\n#include "../Low/Low.h"\n'}))
    # 反向包含：相对路径、以 src 为根、以仓库根为根、裸文件名四种写法都要报出来
    for include in ("../High/High.h", "High/High.h", "src/High/High.h", "High.h"):
        source = {**headers, "Low/Low.cpp": f'#include "Low.h"\n#include "{include}"\n'}
        expect(run(source), upward)
        # 登记过的例外放行
        expect(run(source, {("Low/Low.cpp", "High/High.h"): "self-test"}))
    # 过期的例外、没登记的模块
    expect(run(headers, {("Low/Low.cpp", "High/High.h"): "self-test"}), "stale known exception")
    expect(run({**headers, "New/New.h": "\n"}), "module New is not in the layer table")

    # 返回静态缓冲的取时间函数：带不带 std:: 都要报出来
    for call in ("std::localtime(&now)", "localtime (&now)", "gmtime(&now)", "ctime(&now)", "asctime(tm)"):
        expect(
            check({"Low/Low.cpp": f"#include <ctime>\nauto value = {call};\n"}, scan_time_calls),
            "Low/Low.cpp:2: ",
        )
    # 不误报：线程安全的版本、头文件名、注释里提到，以及唯一放行的 utils/LocalDate.cpp
    harmless = "#include <ctime>\nlocaltime_r(&now, &out); // 不用 localtime()\nlocaltime_s(&out, &now);\n"
    expect(check({"Low/Low.cpp": harmless}, scan_time_calls))
    expect(check({"utils/LocalDate.cpp": "std::localtime(&now);\n"}, scan_time_calls))

    # curl 请求：没经过 configure、只在注释里提到它、两处请求只配了一处，都要报出来
    perform = "curl_easy_perform(curl);\n"
    configure = "CurlRequestControl::configure(curl, running, 1000, 1000);\n"
    for text in (perform, "// CurlRequestControl::configure(curl, running);\n" + perform, configure + perform * 2):
        expect(check({"Low/Low.cpp": text}, scan_curl_calls), "Low/Low.cpp: ")
    # 不误报：都配了、注释里提到、没有请求
    for text in (configure + perform, "// curl_easy_perform(curl)\n", configure):
        expect(check({"Low/Low.cpp": text}, scan_curl_calls))


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source-root", type=Path)
    mode.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0

    source_root = args.source_root.resolve()
    violations = (
        scan(source_root)
        + scan_layers(source_root, LAYERS, KNOWN_UPWARD_INCLUDES)
        + scan_time_calls(source_root)
        + scan_curl_calls(source_root)
    )
    if violations:
        print("Architecture dependency violations:")
        for violation in violations:
            print(f"- {violation}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
