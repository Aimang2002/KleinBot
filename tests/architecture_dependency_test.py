#!/usr/bin/env python3

import argparse
import re
import tempfile
from pathlib import Path


INCLUDE_PATTERN = re.compile(r'^\s*#\s*include\s*[<"]([^>"]+)[>"]')
# 这些模块不得包含 Configuration，只收组合根给的选项（ADR-023）
MODULES_WITHOUT_CONFIGURATION = {
    "ChatService",
    "Command",
    "Memory",
    "Message",
    "ModelApiCaller",
    "Network",
    "Perception",
    "Platform",
    "Tool",
    "UserSession",
}
CONFIGURATION_FORBIDDEN_TARGETS = {
    "ChatService",
    "Memory",
    "Message",
    "ModelApiCaller",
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
    ("Message", "Platform", "Console"),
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

# 平台的代码只许边缘包含（ADR-051）。默认禁止：没列进 PLATFORM_ALLOWED_OWNERS 的模块都不许，
# 新模块不用登记就受管
PLATFORM_MODULES = {"Network", "Protocol", "Console"}
PLATFORM_ALLOWED_OWNERS = PLATFORM_MODULES | {"Event", "Bootstrap", "WebUI", "main"}
# 已知例外，写法与 KNOWN_UPWARD_INCLUDES 相同。现在一条都没有，不要再往里加
KNOWN_PLATFORM_INCLUDES = {}

# 核心不认识具体功能（docs/design-philosophy.md）。
# 核心照那份文档“核心与边缘”一节：消息路由 Message、对话编排 ChatService 与 Application、
# 会话 UserSession、跨层数据 Port、配置链路 Configuration；平台插座 Platform 文档没点名，
# 但它是每个平台都要经过的机制，一并算。配置链路里的 Bootstrap 不算：它的职责就是把配置
# 分发给每个模块（ADR-023），必须认识它们的选项类型。任务调度在 utils，层次表已经管住
CORE_MODULES = {
    "Message",
    "ChatService",
    "Application",
    "UserSession",
    "Port",
    "Configuration",
    "Platform",
}
# 核心可以包含的通用机制。其余模块一律当作功能，新模块不用登记就受管。
# ModelApiCaller 整个放行：里面的 Dock 是核心与供应商适配器之间的接口，适配器没有单独成目录；
# Health、Outreach 按来源登记使用，自己不认识任何功能（ADR-043）
CORE_ALLOWED_MODULES = CORE_MODULES | {
    "Log",
    "utils",
    "Version",
    "ModelRegistry",
    "ModelApiCaller",
    "Persistence",
    "MessageQueue",
    "MessageSender",
    "Health",
    "Outreach",
}
# 命令、动作、工具三个目录里既有框架也有具体功能：只放行框架的头文件
CORE_ALLOWED_HEADERS = {
    "Action/Action.h",
    "Command/Command.h",
    "Command/CommandRegistry.h",
    "Tool/Tool.h",
    "Tool/ToolArgumentParser.h",
    "Tool/ToolContext.h",
    "Tool/ToolRegistry.h",
}
# 已知例外，写法与 KNOWN_UPWARD_INCLUDES 相同，同样只减不增
_AT_REPLY = "群里被 @ 的回复在路由层里直接装配群背景、卡片、认识与决策"
_IMAGES = "图片的入库、占位与清除由核心直接调图片库"
_MEMORY = "长期记忆的召回、提取与清除由核心直接调记忆服务"
_DECISION = "决策层的计划、约束与记录直接用在编排里"
_LEFTOVER = "路由层直接包含一项具体功能的头文件"
KNOWN_CORE_FEATURE_INCLUDES = {
    ("Message/Message.cpp", "Affect/BaselinePolicy.h"): _AT_REPLY,
    ("Message/Message.cpp", "Affect/DecisionRecord.h"): _AT_REPLY,
    ("Message/Message.cpp", "Affect/DecisionRecorder.h"): _AT_REPLY,
    ("Message/Message.cpp", "Affect/FactsCard.h"): _AT_REPLY,
    ("Message/Message.cpp", "Affect/KnowledgeRecall.h"): _AT_REPLY,
    ("Message/Message.cpp", "Affect/PlanTask.h"): _AT_REPLY,
    ("Message/IncomingWords.cpp", "Asset/ImageAssetStore.h"): _IMAGES,
    ("Message/IncomingWords.cpp", "Asset/ImagePlaceholder.h"): _IMAGES,
    ("Message/Message.cpp", "Memory/GroupCard.h"): _AT_REPLY,
    ("Message/Message.cpp", "Memory/PersonCard.h"): _AT_REPLY,
    ("Message/Message.cpp", "Perception/GroupContextService.h"): _AT_REPLY,
    ("Message/Message.cpp", "Perception/GroupLineFormat.h"): _AT_REPLY,
    ("Message/Message.cpp", "Perception/PerceptionChannel.h"): _AT_REPLY,
    ("Message/Message.cpp", "submodules/CloudMusicID/CloudMusicID.h"): _LEFTOVER,
    ("Message/Message.h", "Affect/AffectOptions.h"): _AT_REPLY,
    ("Message/Message.h", "Asset/ImageAssetStore.h"): _IMAGES,
    ("Message/Message.h", "ComputerStatus/ComputerStatus.h"): _LEFTOVER,
    ("Message/ReplyMaterial.h", "Affect/KnowledgeRecall.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Memory/GroupCard.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Memory/PersonCard.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Perception/GroupContextService.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Perception/GroupContinuity.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Perception/GroupLineFormat.h"): _AT_REPLY,
    ("Message/ContinuousAtReply.cpp", "Perception/GroupTurnMaterial.h"): _AT_REPLY,
    ("Message/ConversationReach.h", "Memory/MemoryService.h"): _MEMORY,
    ("ChatService/ChatService.cpp", "Affect/ReplyCheck.h"): _DECISION,
    ("ChatService/ChatService.cpp", "Memory/MemoryService.h"): _MEMORY,
    ("Application/AtReplySituation.h", "Affect/SituationCard.h"): _DECISION,
    ("Application/ReplyConstraints.h", "Affect/BehaviorPlan.h"): _DECISION,
    ("Application/ShadowDecision.h", "Affect/DecisionPolicy.h"): _DECISION,
    ("Application/ShadowDecision.h", "Affect/DecisionRecord.h"): _DECISION,
    ("Application/ShadowDecision.h", "Affect/DecisionRecorder.h"): _DECISION,
    ("Application/ToolPolicyFilter.h", "Affect/BehaviorPlan.h"): _DECISION,
    ("UserSession/UserSessionService.cpp", "Asset/ImageAssetStore.h"): _IMAGES,
    ("UserSession/UserSessionService.cpp", "Memory/MemoryService.h"): _MEMORY,
}

# 核心也不点名具体的工具（#12）：工具名常量都在这个头文件里，核心不许包含它
TOOL_NAMES_HEADER = "Port/ToolNames.h"
# 已知例外，写法与 KNOWN_UPWARD_INCLUDES 相同，同样只减不增
_LOOK_BACK = "群里被 @ 时告诉她可以自己去翻私聊，这句话点名召回工具"
KNOWN_CORE_TOOL_NAME_INCLUDES = {
    ("Message/Message.cpp", TOOL_NAMES_HEADER): _LOOK_BACK,
    ("Message/ContinuousAtReply.cpp", TOOL_NAMES_HEADER): _LOOK_BACK,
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
            if owner in MODULES_WITHOUT_CONFIGURATION and target == "Configuration":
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


def project_source_files(source_root: Path):
    return sorted(
        path.relative_to(source_root)
        for path in source_root.rglob("*")
        if path.is_file() and path.suffix in SOURCE_SUFFIXES
    )


def project_includes(source_root: Path, source_files):
    """逐条给出 src 内部的包含：（包含方，行号，被包含方），路径都相对 src。"""
    for relative in source_files:
        text = (source_root / relative).read_text(encoding="utf-8", errors="replace")
        for line_number, line in enumerate(text.splitlines(), 1):
            match = INCLUDE_PATTERN.match(line)
            if not match:
                continue
            for target_path in resolve_include(
                match.group(1), source_root / relative, source_root, source_files
            ):
                yield relative, line_number, target_path


def stale_exceptions(known, used, list_name: str):
    return [
        f"stale known exception {including} -> {included}: "
        f"remove it from {list_name}（例外已不存在，从清单里删掉）"
        for including, included in sorted(known.keys() - used)
    ]


def scan_layers(source_root: Path, layers, known_upward_includes):
    level_of = {module: level for level, modules in enumerate(layers) for module in modules}
    source_files = project_source_files(source_root)
    violations = [
        f"module {module} is not in the layer table: register it in LAYERS "
        "(tests/architecture_dependency_test.py)（把它登记进层次表）"
        for module in sorted({module_of(path) for path in source_files} - level_of.keys())
    ]

    used_exceptions = set()
    for relative, line_number, target_path in project_includes(source_root, source_files):
        owner = module_of(relative)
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
    return violations + stale_exceptions(known_upward_includes, used_exceptions, "KNOWN_UPWARD_INCLUDES")


def scan_platform(source_root: Path, platform_modules, allowed_owners, known_platform_includes):
    violations = []
    used_exceptions = set()
    for relative, line_number, target_path in project_includes(
        source_root, project_source_files(source_root)
    ):
        owner = module_of(relative)
        if module_of(target_path) not in platform_modules or owner in allowed_owners:
            continue
        key = (relative.as_posix(), target_path.as_posix())
        if key in known_platform_includes:
            used_exceptions.add(key)
            continue
        violations.append(
            f"{relative}:{line_number}: module {owner} must not include platform code {target_path} "
            f"(only {', '.join(sorted(allowed_owners))} may)（平台的代码只许边缘包含）"
        )
    return violations + stale_exceptions(
        known_platform_includes, used_exceptions, "KNOWN_PLATFORM_INCLUDES"
    )


def scan_core_features(source_root: Path, core_modules, allowed_modules, allowed_headers, known_includes):
    violations = []
    used_exceptions = set()
    for relative, line_number, target_path in project_includes(
        source_root, project_source_files(source_root)
    ):
        owner = module_of(relative)
        if (
            owner not in core_modules
            or module_of(target_path) in allowed_modules
            or target_path.as_posix() in allowed_headers
        ):
            continue
        key = (relative.as_posix(), target_path.as_posix())
        if key in known_includes:
            used_exceptions.add(key)
            continue
        violations.append(
            f"{relative}:{line_number}: core module {owner} must not include feature code {target_path}"
            "（核心不认识具体功能，见 docs/design-philosophy.md。把这段逻辑挪回功能自己的目录；"
            "核心确实缺能力时，加一个与功能无关的接口，由 main.cpp 接线。不要往 "
            "KNOWN_CORE_FEATURE_INCLUDES 里加；被包含的若是通用机制，登记进 CORE_ALLOWED_MODULES 并写明理由）"
        )
    return violations + stale_exceptions(
        known_includes, used_exceptions, "KNOWN_CORE_FEATURE_INCLUDES"
    )


def scan_core_tool_names(source_root: Path, core_modules, tool_names_header: str, known_includes):
    violations = []
    used_exceptions = set()
    for relative, line_number, target_path in project_includes(
        source_root, project_source_files(source_root)
    ):
        owner = module_of(relative)
        if owner not in core_modules or target_path.as_posix() != tool_names_header:
            continue
        key = (relative.as_posix(), target_path.as_posix())
        if key in known_includes:
            used_exceptions.add(key)
            continue
        violations.append(
            f"{relative}:{line_number}: core module {owner} must not include {target_path}"
            "（核心不点名具体的工具：让工具用 Tool 的虚函数或结果字段自己声明，核心只读声明。"
            "不要往 KNOWN_CORE_TOOL_NAME_INCLUDES 里加）"
        )
    return violations + stale_exceptions(
        known_includes, used_exceptions, "KNOWN_CORE_TOOL_NAME_INCLUDES"
    )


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

    # 平台的代码：没列出来的模块一律报，包括从没登记过的；列出来的边缘与平台自己放行
    def run_platform(files, known=None):
        return check(
            {"Plug/Plug.h": "\n", **files},
            lambda source_root: scan_platform(source_root, {"Plug"}, {"Plug", "Edge", "main"}, known or {}),
        )

    for include in ("../Plug/Plug.h", "Plug/Plug.h", "src/Plug/Plug.h", "Plug.h"):
        source = {"Brandnew/Core.h": f'#include "{include}"\n'}
        expect(run_platform(source), "Brandnew/Core.h:1: module Brandnew must not include platform code Plug/Plug.h")
        expect(run_platform(source, {("Brandnew/Core.h", "Plug/Plug.h"): "self-test"}))
    expect(
        run_platform(
            {
                "Plug/Plug.cpp": '#include "Plug.h"\n',
                "Edge/Edge.cpp": '#include "../Plug/Plug.h"\n',
                "main.cpp": '#include "Plug/Plug.h"\n',
                "Brandnew/Core.h": '#include <string>\n#include "Other.h"\n',
                "Brandnew/Other.h": "\n",
            }
        )
    )
    # 例外只放行登记的那一处，同一个文件里别的平台头照样报；例外过期也报
    known = {("Brandnew/Core.h", "Plug/Plug.h"): "self-test"}
    expect(
        run_platform(
            {
                "Plug/Second.h": "\n",
                "Brandnew/Core.h": '#include "../Plug/Plug.h"\n#include "../Plug/Second.h"\n',
            },
            known,
        ),
        "Brandnew/Core.h:2: ",
    )
    expect(run_platform({}, known), "stale known exception Brandnew/Core.h -> Plug/Plug.h")

    # 核心不认识具体功能：没列为机制的模块都算功能，包括从没登记过的；四种写法都要报出来
    def run_core(files, known=None):
        return check(
            {"Feature/Feature.h": "\n", "Kit/Kit.h": "\n", "Kit/Gadget.h": "\n", "Base/Base.h": "\n", **files},
            lambda source_root: scan_core_features(
                source_root, {"Heart"}, {"Heart", "Base"}, {"Kit/Kit.h"}, known or {}
            ),
        )

    known = {("Heart/Heart.cpp", "Feature/Feature.h"): "self-test"}
    for include in ("../Feature/Feature.h", "Feature/Feature.h", "src/Feature/Feature.h", "Feature.h"):
        source = {"Heart/Heart.cpp": f'#include "{include}"\n'}
        expect(run_core(source), "Heart/Heart.cpp:1: core module Heart must not include feature code Feature/Feature.h")
        # 登记过的放行
        expect(run_core(source, known))
    # 例外按“哪个文件包含哪个头文件”算：同一个文件多包含一个、别的文件包含同一个，照样报
    expect(
        run_core(
            {
                "Heart/Heart.cpp": '#include "../Feature/Feature.h"\n#include "../Feature/Second.h"\n',
                "Heart/Other.cpp": '#include "../Feature/Feature.h"\n',
                "Feature/Second.h": "\n",
            },
            known,
        ),
        "Heart/Heart.cpp:2: ",
        "Heart/Other.cpp:1: ",
    )
    # 过期的例外
    expect(run_core({}, known), "stale known exception Heart/Heart.cpp -> Feature/Feature.h")
    # 框架与具体功能同目录：只放行列出来的框架头文件
    expect(
        run_core({"Heart/Heart.cpp": '#include "../Kit/Kit.h"\n#include "../Kit/Gadget.h"\n'}),
        "Heart/Heart.cpp:2: core module Heart must not include feature code Kit/Gadget.h",
    )
    # 不受影响：核心包含自己与机制，非核心包含功能
    expect(
        run_core(
            {
                "Heart/Heart.h": "#include <string>\n",
                "Heart/Heart.cpp": '#include "Heart.h"\n#include "../Base/Base.h"\n',
                "Edge/Edge.cpp": '#include "../Feature/Feature.h"\n#include "../Kit/Gadget.h"\n',
                "main.cpp": '#include "Feature/Feature.h"\n',
            }
        )
    )

    # 工具名：核心包含它就报，四种写法都算；登记过的放行，过期的例外报；功能自己可以包含
    def run_tool_names(files, known=None):
        return check(
            {"Base/Names.h": "\n", **files},
            lambda source_root: scan_core_tool_names(
                source_root, {"Heart", "Base"}, "Base/Names.h", known or {}
            ),
        )

    known = {("Heart/Heart.cpp", "Base/Names.h"): "self-test"}
    for include in ("../Base/Names.h", "Base/Names.h", "src/Base/Names.h", "Names.h"):
        source = {"Heart/Heart.cpp": f'#include "{include}"\n'}
        expect(run_tool_names(source), "Heart/Heart.cpp:1: core module Heart must not include Base/Names.h")
        expect(run_tool_names(source, known))
    expect(run_tool_names({}, known), "stale known exception Heart/Heart.cpp -> Base/Names.h")
    expect(
        run_tool_names(
            {
                "Base/Other.h": "\n",
                "Heart/Heart.cpp": '#include "../Base/Other.h"\n',
                "Edge/Edge.cpp": '#include "../Base/Names.h"\n',
            }
        )
    )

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
        + scan_platform(
            source_root, PLATFORM_MODULES, PLATFORM_ALLOWED_OWNERS, KNOWN_PLATFORM_INCLUDES
        )
        + scan_core_features(
            source_root,
            CORE_MODULES,
            # 平台目录由上面那条单独管，这里不重复报
            CORE_ALLOWED_MODULES | PLATFORM_MODULES,
            CORE_ALLOWED_HEADERS,
            KNOWN_CORE_FEATURE_INCLUDES,
        )
        + scan_core_tool_names(
            source_root, CORE_MODULES, TOOL_NAMES_HEADER, KNOWN_CORE_TOOL_NAME_INCLUDES
        )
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
