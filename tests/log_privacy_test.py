#!/usr/bin/env python3
"""日志与标准输出里不许有聊天原文、模型输出和令牌（#46）。

三条规则，只看语句本身的写法：
1. src/ 里不直接写标准输出，要写就走 LOG_*（ALLOWED 里列出的除外）。
2. LOG_INFO / WARNING / ERROR / FATAL 里不直接拼装着原文或令牌的字段；要写字数用 log_text::charCount。
3. 日志里不直接拼异常的 what()：JSON 解析异常会带出一段输入，用 log_text::reasonOf。

挡不住：先把原文存进另一个名字的变量、或者经函数返回值再拼进日志。这类要靠评审。
LOG_DEBUG 不查：发布版不编进去，留着排查问题用。
"""

import argparse
import re
import tempfile
from pathlib import Path

SOURCE_SUFFIXES = {".h", ".hpp", ".cpp"}

# （文件，语句里的一段，放行的理由）。用不上的条目会报错，免得越攒越多
ALLOWED = (
    ("Log/Log.cpp", "cout", "日志模块自身：日志最终从这里写到终端"),
    ("Log/Log.cpp", "cerr", "日志模块自身：ERROR 与 FATAL 写到标准错误"),
    ("main.cpp", "Klein_logo", "启动横幅，固定的图案"),
    ("main.cpp", "VersionInfo::summary()", "--version 的输出，给调用它的人看，不该带日志前缀"),
    ("main.cpp", "未知参数或缺少参数值", "命令行参数写错时的提示，这时还没起日志"),
    ("main.cpp", "libcurl 初始化失败", "日志线程必须晚于 libcurl 初始化，这里还不能写日志"),
    ("main.cpp", "bootstrapToken", "首次运行刚生成面板令牌的那一次，只在这里完整显示"),
)

DIRECT_OUTPUT = re.compile(
    r"\b(?:w?cout|w?cerr|w?clog)\b|\b(?:v?f?printf|puts|fputs|putchar|fputc|perror)\s*\("
)
LOG_CALL = re.compile(
    r"\bLOG_(?:INFO|WARNING|ERROR|FATAL)\s*\(|\bgetInstance\(\)\s*\.\s*(?:info|warning|error|fatal)\s*\("
)
# 名字太常见，只在作为成员取用时算（x.content、x->text）
RAW_MEMBERS = "content|text|comment|refusal|arguments|transcript|body"
# 名字本身就说明装的是什么，成员和变量都算
RAW_NAMES = (
    "plain_text|raw_message|nickname|topicLine|triggerText|conversationText|LLM_content|model_content"
    "|canonical_text|search_text|value_text|systemPrompt|userPrompt"
    "|accessToken|access_token|bootstrapToken|api_key|apiKey"
)
RAW_FIELD = re.compile(
    rf"(?:(?:\.|->)\s*(?:{RAW_MEMBERS})|\b(?:{RAW_NAMES}))\b(?!\s*(?:\(|\.\s*(?:size|length|empty)\s*\())"
)
CHAR_COUNT_CALL = re.compile(r"\blog_text::charCount\s*\(")
RAW_EXCEPTION = re.compile(r"\bwhat\s*\(\s*\)")
# 系统错误（boost）的文字，在 Windows 上要先转码；它不含输入内容
SYSTEM_ERROR_TEXT = re.compile(r"\butils::localToUtf8\(\s*\w+\.what\(\)\s*\)")

# 注释与字符串字面量。数字分隔符（1'000）里的单引号不是字符字面量
NOT_CODE = re.compile(
    r'R"(\w*)\(.*?\)\1"|"(?:\\.|[^"\\\n])*"|(?<!\w)\'(?:\\.|[^\'\\\n])*\'|//[^\n]*|/\*.*?\*/', re.DOTALL
)


def blank(match):
    return re.sub(r"[^\n]", " ", match.group(0))


def call_end(code: str, opening: int):
    """opening 是左括号的位置，返回配对右括号之后的位置。"""
    depth = 0
    for position in range(opening, len(code)):
        depth += {"(": 1, ")": -1}.get(code[position], 0)
        if depth == 0:
            return position + 1
    return len(code)


def without_char_counts(statement: str):
    match = CHAR_COUNT_CALL.search(statement)
    while match:
        statement = statement[: match.start()] + statement[call_end(statement, match.end() - 1) :]
        match = CHAR_COUNT_CALL.search(statement)
    return statement


def log_problems(statement: str):
    statement = SYSTEM_ERROR_TEXT.sub("", without_char_counts(statement))
    for match in RAW_FIELD.finditer(statement):
        name = match.group(0).lstrip(".->").strip()
        yield f"日志里直接拼了 {name}，它装的是原文或密钥：改写编号、原因，或用 log_text::charCount 写字数"
    if RAW_EXCEPTION.search(statement):
        yield "日志里直接拼了异常的 what()，它可能带出一段输入：改用 log_text::reasonOf"


def scan(source_root: Path, allowed):
    violations = []
    used = set()

    def report(relative: Path, text: str, start: int, end: int, message: str):
        for entry in allowed:
            if entry[0] == relative.as_posix() and entry[1] in text[start:end]:
                used.add(entry)
                return
        line = text.count("\n", 0, start) + 1
        violations.append(f"{relative.as_posix()}:{line}: {message}")

    for path in sorted(source_root.rglob("*")):
        if path.suffix not in SOURCE_SUFFIXES:
            continue
        relative = path.relative_to(source_root)
        text = path.read_text(encoding="utf-8", errors="replace")
        code = NOT_CODE.sub(blank, text)  # 等长替换，位置与原文一一对应
        for match in DIRECT_OUTPUT.finditer(code):
            end = code.find(";", match.end())
            report(relative, text, match.start(), len(code) if end < 0 else end,
                   f"直接写了标准输出（{match.group(0).rstrip(' (')}）：改用 LOG_*，正文只写字数")
        for match in LOG_CALL.finditer(code):
            end = call_end(code, match.end() - 1)
            for message in log_problems(code[match.start() : end]):
                report(relative, text, match.start(), end, message)

    for entry in allowed:
        if entry not in used:
            violations.append(f"{entry[0]}: 放行条目“{entry[1]}”已经用不上了，从 ALLOWED 里删掉")
    return violations


def self_test():
    def check(source: str, allowed=()):
        with tempfile.TemporaryDirectory() as directory:
            (Path(directory) / "A.cpp").write_text(source, encoding="utf-8")
            return scan(Path(directory), allowed)

    def expect(violations, *fragments):
        assert len(violations) == len(fragments), violations
        for violation, fragment in zip(violations, fragments):
            assert fragment in violation, violations

    # 直接写标准输出
    for statement in (
        'std::cout << message.plain_text << std::endl;',
        'std::cerr << e.what();',
        'cout << 1;',
        'printf("%s", text);',
        'std::fprintf(stderr, "x");',
        'puts(text);',
    ):
        expect(check("\n" + statement + "\n"), "A.cpp:2: 直接写了标准输出")

    # 日志里拼原文、令牌、异常；语句跨行、经指针、经日志对象都要认出来
    for statement, name in (
        ('LOG_INFO("收到：" + message.plain_text);', "plain_text"),
        ('LOG_WARNING("回复：" +\n    response.content);', "content"),
        ('LOG_ERROR(std::string("x") + record->text + "）");', "text"),
        ('LOG_FATAL("昵称" + nickname);', "nickname"),
        ('LOG_INFO("话题：" + topicLine + "，" + log_text::charCount(topicLine));', "topicLine"),
        ('Log::getInstance().info(call.arguments);', "arguments"),
        ('LOG_INFO("令牌：" + settings.webUi.accessToken);', "accessToken"),
        ('LOG_ERROR("失败：" + std::string(error.what()));', "what()"),
        ('LOG_INFO("（" + sizes(")") + message.content);', "content"),
    ):
        expect(check(statement), f"直接拼了 {name}" if name != "what()" else "what()")

    # 不误报
    for statement in (
        'LOG_INFO("plain_text 与 .content 只出现在文字里");',
        '// std::cout << text;\n/* LOG_INFO(a.content); */\n',
        'LOG_INFO(log_text::charCount(message.plain_text) + std::to_string(a.content.size()));',
        'LOG_ERROR("失败：" + log_text::reasonOf(error));',
        'LOG_ERROR("断线：" + utils::localToUtf8(error.what()));',
        'LOG_DEBUG("返回的原始消息：" + reply.body);',
        'std::snprintf(buffer, sizeof(buffer), "%d", 1);',
        'use(message.content); LOG_INFO("好");',
        "constexpr int kLimit = 1'000; LOG_INFO(\"好\");",
    ):
        expect(check(statement))

    # 放行只管登记的那一句；过期的条目要报
    allowed = (("A.cpp", "banner", "自检"),)
    expect(check("std::cout << banner;\nstd::cout << other;\n", allowed), "A.cpp:2: ")
    expect(check("\n", allowed), "已经用不上了")


def main():
    parser = argparse.ArgumentParser()
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--source-root", type=Path)
    mode.add_argument("--self-test", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        self_test()
        return 0

    violations = scan(args.source_root.resolve(), ALLOWED)
    if violations:
        print("日志里可能带出原文或令牌：")
        for violation in violations:
            print(f"- {violation}")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
