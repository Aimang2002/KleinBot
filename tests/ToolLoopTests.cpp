#include <gtest/gtest.h>

#include "Application/ToolLoop.h"
#include "Port/ToolFailure.h"
#include "Tool/ActionTool.h"
#include "Tool/ToolArgumentParser.h"
#include "Tool/ToolRegistry.h"

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

// 工具循环的唯一实现（ADR-022）：对话路径与话题会话轮共用。这里用假请求函数 + 假工具
// 钉死循环机制本身；两个调用方的端到端回归分别由 EngagementTests 与现有对话测试兜底
namespace
{
class FakeTool : public Tool
{
public:
    using Behaviour = std::function<ToolResult(const std::string &args, const ToolContext &ctx)>;

    FakeTool(std::string name, Behaviour behaviour, bool admin = false)
        : toolName(std::move(name)), behaviour(std::move(behaviour)), admin(admin) {}

    std::string name() const override { return toolName; }
    std::string description() const override { return "fake"; }
    std::string parametersSchema() const override { return R"({"type":"object","properties":{}})"; }
    bool requiresAdmin() const override { return admin; }
    bool available() const override { return isAvailable; }

    ToolResult execute(const std::string &args, const ToolContext &ctx) override
    {
        receivedArgs.push_back(args);
        receivedContexts.push_back(ctx);
        return behaviour(args, ctx);
    }

    std::vector<std::string> receivedArgs;
    std::vector<ToolContext> receivedContexts;
    bool isAvailable = true;

private:
    std::string toolName;
    Behaviour behaviour;
    bool admin;
};

ToolResult textResult(const std::string &content)
{
    ToolResult result;
    result.model_content = content;
    return result;
}

ResponseToolCall call(const std::string &id, const std::string &name,
                      const std::string &arguments = "{}")
{
    return {id, name, arguments};
}

ChatResponse toolResponse(std::vector<ResponseToolCall> calls,
                          const std::string &finishReason = "tool_calls")
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = finishReason;
    response.tool_calls = std::move(calls);
    return response;
}

ChatResponse textResponse(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.finish_reason = "stop";
    response.content = content;
    return response;
}

// 按顺序吐出预设响应的假请求函数，记录每次请求时的 history 长度
class ScriptedModel
{
public:
    explicit ScriptedModel(std::vector<ChatResponse> script) : script(std::move(script)) {}

    std::function<ChatResponse(const std::vector<ChatMessage> &)> fn()
    {
        return [this](const std::vector<ChatMessage> &history)
        {
            historySizes.push_back(history.size());
            if (next >= script.size())
                return textResponse("脚本已用完");
            return script[next++];
        };
    }

    std::size_t calls() const { return historySizes.size(); }
    std::vector<std::size_t> historySizes;

private:
    std::vector<ChatResponse> script;
    std::size_t next = 0;
};

class ToolLoopTest : public ::testing::Test
{
protected:
    FakeTool *addTool(const std::string &name, FakeTool::Behaviour behaviour, bool admin = false)
    {
        auto tool = std::make_unique<FakeTool>(name, std::move(behaviour), admin);
        FakeTool *raw = tool.get();
        registry.registerTool(std::move(tool));
        return raw;
    }

    std::vector<ChatMessage> freshHistory() const { return {{"user", "你好"}}; }

    std::string usedIn(std::vector<ChatResponse> script, ToolLoopHooks hooks = {})
    {
        ScriptedModel model(std::move(script));
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        ChatResponse first = hooks.request(history);
        return toolsJson(runToolLoop(history, std::move(first), &registry, context, hooks).toolsUsed);
    }

    ToolRegistry registry;
    const ToolContext context{42, 7, "原话", 9};
};
} // namespace

TEST_F(ToolLoopTest, SingleCallAppendsAssistantAndToolMessageThenReRequests)
{
    FakeTool *echo = addTool("echo", [](const std::string &, const ToolContext &)
                             { return textResult("回声"); });
    ScriptedModel model({textResponse("最终回答")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("c1", "echo", R"({"q":"x"})")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    EXPECT_EQ(result.response.content, "最终回答");
    EXPECT_EQ(result.rounds, 1);
    ASSERT_EQ(echo->receivedArgs.size(), 1u);
    EXPECT_EQ(echo->receivedArgs[0], R"({"q":"x"})") << "对话路径默认原样交给工具";
    EXPECT_EQ(echo->receivedContexts[0].user_id, 42u);
    EXPECT_EQ(echo->receivedContexts[0].user_message_id, 7);
    EXPECT_EQ(echo->receivedContexts[0].user_text, "原话");
    EXPECT_EQ(echo->receivedContexts[0].shared_scope_id, 9u);

    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[1].role, "assistant");
    ASSERT_EQ(history[1].tool_calls.size(), 1u);
    EXPECT_EQ(history[1].tool_calls[0].id, "c1");
    EXPECT_EQ(history[1].tool_calls[0].name, "echo");
    EXPECT_EQ(history[1].tool_calls[0].arguments, normalizeToolArguments(R"({"q":"x"})"));
    EXPECT_EQ(history[2].role, "tool");
    EXPECT_EQ(history[2].tool_call_id, "c1");
    EXPECT_EQ(history[2].content, "回声");
    ASSERT_EQ(model.calls(), 1u);
    EXPECT_EQ(model.historySizes[0], 3u) << "再请求时带着加长的 history";
}

TEST_F(ToolLoopTest, MultipleCallsInOneResponseShareOneAssistantMessage)
{
    addTool("a", [](const std::string &, const ToolContext &) { return textResult("A"); });
    addTool("b", [](const std::string &, const ToolContext &) { return textResult("B"); });
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(
        history, toolResponse({call("1", "a"), call("2", "b")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    ASSERT_EQ(history.size(), 4u);
    ASSERT_EQ(history[1].tool_calls.size(), 2u);
    EXPECT_EQ(history[2].tool_call_id, "1");
    EXPECT_EQ(history[2].content, "A");
    EXPECT_EQ(history[3].tool_call_id, "2");
    EXPECT_EQ(history[3].content, "B");
    EXPECT_EQ(model.calls(), 1u);
}

TEST_F(ToolLoopTest, UnknownToolGetsErrorTextAndLoopContinues)
{
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "nope")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[2].content, "错误：未知工具 nope");
    EXPECT_EQ(model.calls(), 1u);
}

TEST_F(ToolLoopTest, NotPermittedToolIsDeniedAsTerminalWithoutExecuting)
{
    FakeTool *admin = addTool("admin_only", [](const std::string &, const ToolContext &)
                              { return textResult("不该执行"); }, true);
    ScriptedModel model({textResponse("不该请求")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.permitted = [](const Tool &tool) { return !tool.requiresAdmin(); };

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "admin_only")}), &registry, context, hooks);

    EXPECT_TRUE(admin->receivedArgs.empty());
    EXPECT_EQ(result.stop, ToolLoopStop::Terminal);
    EXPECT_EQ(result.terminal_content, "权限不足：该操作仅限管理员。");
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[2].content, "权限不足：该操作仅限管理员。");
    EXPECT_EQ(model.calls(), 0u);
}

TEST_F(ToolLoopTest, ToolExceptionBecomesErrorTextAndLoopContinues)
{
    addTool("boom", [](const std::string &, const ToolContext &) -> ToolResult
            { throw std::runtime_error("炸了"); });
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "boom")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[2].content, "错误：工具执行时出错。") << "异常原文只进日志";
    EXPECT_EQ(model.calls(), 1u);
}

TEST_F(ToolLoopTest, CancelledModelResponseStopsImmediately)
{
    ScriptedModel model(std::vector<ChatResponse>{});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    ChatResponse cancelled = toolResponse({call("1", "echo")});
    cancelled.cancelled = true;
    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(history, cancelled, &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Cancelled);
    EXPECT_EQ(history.size(), 1u);
    EXPECT_EQ(model.calls(), 0u);

    // 再请求时被取消同样立即停止
    addTool("echo", [](const std::string &, const ToolContext &) { return textResult("x"); });
    ChatResponse later;
    later.cancelled = true;
    ScriptedModel cancelling({later});
    hooks.request = cancelling.fn();
    std::vector<ChatMessage> second = freshHistory();
    const ToolLoopResult secondResult =
        runToolLoop(second, toolResponse({call("1", "echo")}), &registry, context, hooks);
    EXPECT_EQ(secondResult.stop, ToolLoopStop::Cancelled);
    EXPECT_EQ(cancelling.calls(), 1u);
}

TEST_F(ToolLoopTest, CancelledToolResultStopsWithoutAppendingOrRequesting)
{
    FakeTool *second = addTool("second", [](const std::string &, const ToolContext &)
                               { return textResult("不该执行"); });
    addTool("halt", [](const std::string &, const ToolContext &)
            {
                ToolResult result;
                result.cancelled = true;
                return result;
            });
    ScriptedModel model({textResponse("不该请求")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(
        history, toolResponse({call("1", "halt"), call("2", "second")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::ToolCancelled);
    EXPECT_TRUE(second->receivedArgs.empty());
    ASSERT_EQ(history.size(), 2u) << "只有 assistant 消息，取消的调用不追加 tool 消息";
    EXPECT_EQ(model.calls(), 0u);
}

TEST_F(ToolLoopTest, TerminalToolStopsLoopAndSkipsLaterCalls)
{
    addTool("finish", [](const std::string &, const ToolContext &)
            {
                ToolResult result;
                result.model_content = "图已发出";
                result.terminal = true;
                result.suppress_text_reply = true;
                result.context_content = "[注记]";
                return result;
            });
    FakeTool *after = addTool("after", [](const std::string &, const ToolContext &)
                              { return textResult("不该执行"); });
    ScriptedModel model({textResponse("不该请求")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(
        history, toolResponse({call("1", "finish"), call("2", "after")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Terminal);
    EXPECT_EQ(result.terminal_content, "图已发出");
    EXPECT_TRUE(result.suppress_text_reply);
    ASSERT_EQ(result.context_annotations.size(), 1u);
    EXPECT_EQ(result.context_annotations[0], "[注记]");
    EXPECT_TRUE(after->receivedArgs.empty());
    EXPECT_EQ(history.size(), 3u);
    EXPECT_EQ(model.calls(), 0u);
}

TEST_F(ToolLoopTest, OutboundWithoutTerminalFlagStillEndsTheRoundWhenHonoured)
{
    addTool("send", [](const std::string &, const ToolContext &)
            {
                ToolResult result;
                result.model_content = "已发送";
                result.outbound_messages.push_back(TextMessage{"图"});
                return result;
            });
    ScriptedModel model({textResponse("不该请求")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "send")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Terminal);
    ASSERT_EQ(result.outbound_messages.size(), 1u);
    EXPECT_EQ(model.calls(), 0u);
}

TEST_F(ToolLoopTest, OutboundIsForwardedImmediatelyAndCollected)
{
    addTool("send", [](const std::string &, const ToolContext &)
            {
                ToolResult result;
                result.model_content = "已发送";
                result.terminal = true;
                result.outbound_messages.push_back(TextMessage{"第一张"});
                result.outbound_messages.push_back(TextMessage{"第二张"});
                return result;
            });
    ScriptedModel model({textResponse("发好了")});
    std::vector<std::string> forwardedTools;
    std::size_t forwardedCount = 0;
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.honourTerminal = false; // 会话轮：图当场发出后继续定案
    hooks.onOutbound = [&](const std::string &toolName, const std::vector<OutboundMessage> &messages)
    {
        forwardedTools.push_back(toolName);
        forwardedCount += messages.size();
    };

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "send")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    EXPECT_EQ(result.response.content, "发好了");
    ASSERT_EQ(forwardedTools.size(), 1u);
    EXPECT_EQ(forwardedTools[0], "send");
    EXPECT_EQ(forwardedCount, 2u);
    ASSERT_EQ(result.outbound_messages.size(), 2u);
    EXPECT_EQ(std::get<TextMessage>(result.outbound_messages[0]).content, "第一张");
    EXPECT_EQ(model.calls(), 1u);
}

TEST_F(ToolLoopTest, RoundLimitWithoutWrapUpStopsAfterMaxRounds)
{
    addTool("again", [](const std::string &, const ToolContext &) { return textResult("再来"); });
    ScriptedModel model({toolResponse({call("2", "again")}), toolResponse({call("3", "again")}),
                         toolResponse({call("4", "again")})});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.maxRounds = 2;

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "again")}), &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::RoundLimit);
    EXPECT_EQ(result.rounds, 2);
    EXPECT_EQ(model.calls(), 2u);
    EXPECT_FALSE(result.response.tool_calls.empty()) << "最后一次响应仍在要工具";
    EXPECT_EQ(history.size(), 5u);
}

TEST_F(ToolLoopTest, RoundLimitWrapUpRunsOnceAndCanComplete)
{
    addTool("again", [](const std::string &, const ToolContext &) { return textResult("再来"); });

    // 收尾请求给出文字 → Completed
    {
        ScriptedModel model({toolResponse({call("2", "again")})});
        int wrapUps = 0;
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        hooks.maxRounds = 1;
        hooks.onRoundLimit = [&](std::vector<ChatMessage> &history)
        {
            ++wrapUps;
            history.push_back({"user", "[系统注] 收尾"});
            return textResponse("基于已有证据作答");
        };
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "again")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::Completed);
        EXPECT_EQ(result.response.content, "基于已有证据作答");
        EXPECT_EQ(wrapUps, 1);
        EXPECT_EQ(result.rounds, 1);
        ASSERT_EQ(history.size(), 4u);
        EXPECT_EQ(history.back().content, "[系统注] 收尾");
    }

    // 收尾请求仍要工具 → RoundLimit，收尾至多一次
    {
        ScriptedModel model({toolResponse({call("2", "again")})});
        int wrapUps = 0;
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        hooks.maxRounds = 1;
        hooks.onRoundLimit = [&](std::vector<ChatMessage> &)
        {
            ++wrapUps;
            return toolResponse({call("3", "again")});
        };
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "again")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::RoundLimit);
        EXPECT_EQ(wrapUps, 1);
        EXPECT_EQ(result.rounds, 1);
    }
}

TEST_F(ToolLoopTest, StopsBeforeExecutingAnythingWhenDefinitiveCallPresent)
{
    FakeTool *lookup = addTool("lookup", [](const std::string &, const ToolContext &)
                               { return textResult("不该执行"); });
    ScriptedModel model(std::vector<ChatResponse>{});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.requireToolCallsFinishReason = false;
    hooks.stopsBeforeExecution = [](const ResponseToolCall &c) { return c.name == "group_say"; };

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(
        history, toolResponse({call("1", "lookup"), call("2", "group_say", R"({"text":"嗨"})")}, "stop"),
        &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::StoppedBeforeExecution);
    EXPECT_TRUE(lookup->receivedArgs.empty());
    EXPECT_EQ(history.size(), 1u);
    EXPECT_EQ(model.calls(), 0u);
    ASSERT_EQ(result.response.tool_calls.size(), 2u) << "调用方据最后响应解读定案动作";
}

TEST_F(ToolLoopTest, LocalToolRunsThroughHookWithoutRegistry)
{
    std::vector<std::string> localCalls;
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.localToolNames = {"recall_context"};
    hooks.runLocalTool = [&](const ResponseToolCall &c)
    {
        localCalls.push_back(c.arguments);
        return textResult("召回结果");
    };

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(
        history, toolResponse({call("1", "recall_context", R"({"keywords":["a"]})")}), nullptr, context,
        hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    ASSERT_EQ(localCalls.size(), 1u);
    EXPECT_EQ(localCalls[0], R"({"keywords":["a"]})");
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[2].content, "召回结果");
}

// 可追溯（S3d，ADR-039）：每个工具结果报出的召回条目合并进循环结果，跨趟去重
TEST_F(ToolLoopTest, CollectsWhatToolsRecalledAcrossRounds)
{
    ScriptedModel model({toolResponse({call("2", "recall_context")}), textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.maxRounds = 3;
    hooks.localToolNames = {"recall_context"};
    int calls = 0;
    hooks.runLocalTool = [&](const ResponseToolCall &)
    {
        ToolResult result = textResult("召回结果");
        result.recalled.groupMessages =
            calls++ == 0 ? std::vector<std::int64_t>{5, 6} : std::vector<std::int64_t>{6, 9};
        return result;
    };

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "recall_context")}), nullptr, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(result.recalled.groupMessages, (std::vector<std::int64_t>{5, 6, 9}));
}

TEST_F(ToolLoopTest, OfferedFilterAndNoKnownToolStop)
{
    FakeTool *openTool = addTool("open", [](const std::string &, const ToolContext &)
                             { return textResult("开放的"); });
    FakeTool *hidden = addTool("hidden", [](const std::string &, const ToolContext &)
                               { return textResult("不该执行"); });
    ToolLoopHooks hooks;
    hooks.requireToolCallsFinishReason = false;
    hooks.offered = [](const std::string &name) { return name == "open"; };
    hooks.stopWhenNoKnownTool = true;

    // 只有未开放/未注册工具：不执行、不再请求
    {
        ScriptedModel model(std::vector<ChatResponse>{});
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result = runToolLoop(
            history, toolResponse({call("1", "hidden"), call("2", "ghost")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::NoKnownTool);
        EXPECT_EQ(history.size(), 1u);
        EXPECT_EQ(model.calls(), 0u);
    }

    // 混合：开放的执行，未开放的回灌"未知工具"
    {
        ScriptedModel model({textResponse("好")});
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result = runToolLoop(
            history, toolResponse({call("1", "open"), call("2", "hidden")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::Completed);
        ASSERT_EQ(history.size(), 4u);
        EXPECT_EQ(history[2].content, "开放的");
        EXPECT_EQ(history[3].content, "错误：未知工具 hidden");
        EXPECT_EQ(openTool->receivedArgs.size(), 1u);
        EXPECT_TRUE(hidden->receivedArgs.empty());
    }
}

// L2.a：注册了但当前不可用的工具（Tool::available，如关掉的联网工具）按“未开放”拒绝，
// 不执行；开放名单里有它也一样（重载可能在两趟之间把它关掉）。注册表列名字时也不含它
TEST_F(ToolLoopTest, UnavailableToolIsRejectedAsNotOfferedEvenWhenListed)
{
    FakeTool *web = addTool("web", [](const std::string &, const ToolContext &)
                            { return textResult("不该执行"); });
    web->isAvailable = false;
    EXPECT_TRUE(registry.names().empty());
    EXPECT_TRUE(registry.allSchemas().empty());

    // 对话路径的形态：没有开放名单
    {
        ScriptedModel model({textResponse("好")});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "web")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::Completed);
        ASSERT_EQ(history.size(), 3u);
        EXPECT_EQ(history[2].content, "错误：未知工具 web");
    }
    // 会话轮的形态：开放名单里点了名，仍按未开放处理，且不算“已知工具”
    {
        ScriptedModel model(std::vector<ChatResponse>{});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        hooks.requireToolCallsFinishReason = false;
        hooks.offered = [](const std::string &name) { return name == "web"; };
        hooks.stopWhenNoKnownTool = true;
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "web")}), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::NoKnownTool);
        EXPECT_EQ(model.calls(), 0u);
    }
    EXPECT_TRUE(web->receivedArgs.empty());

    // 重新可用：下一次就执行
    web->isAvailable = true;
    {
        ScriptedModel model({textResponse("好")});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        runToolLoop(history, toolResponse({call("1", "web")}), &registry, context, hooks);
        EXPECT_EQ(web->receivedArgs.size(), 1u);
    }
}

TEST_F(ToolLoopTest, FinishReasonRequirementAndArgumentNormalization)
{
    FakeTool *echo = addTool("echo", [](const std::string &, const ToolContext &)
                             { return textResult("x"); });
    const std::string broken = R"({"a":1}{"b":2})"; // 网关拼接损坏的参数

    // 对话路径：finish_reason 不是 tool_calls 时不执行
    {
        ScriptedModel model(std::vector<ChatResponse>{});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "echo")}, "stop"), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::Completed);
        EXPECT_TRUE(echo->receivedArgs.empty());
        EXPECT_EQ(history.size(), 1u);
    }

    // 会话轮：有 tool_calls 即执行，参数先归一化
    {
        ScriptedModel model({textResponse("好")});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        hooks.requireToolCallsFinishReason = false;
        hooks.normalizeExecutionArguments = true;
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result = runToolLoop(
            history, toolResponse({call("1", "echo", broken)}, "stop"), &registry, context, hooks);
        EXPECT_EQ(result.stop, ToolLoopStop::Completed);
        ASSERT_EQ(echo->receivedArgs.size(), 1u);
        EXPECT_EQ(echo->receivedArgs[0], normalizeToolArguments(broken));
        EXPECT_EQ(history[1].tool_calls[0].arguments, normalizeToolArguments(broken));
    }
}

TEST_F(ToolLoopTest, FailedModelResponseIsReturnedForCallerToInterpret)
{
    ScriptedModel model(std::vector<ChatResponse>{});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    ChatResponse failed = toolResponse({call("1", "echo")});
    failed.code = 500;

    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(history, failed, &registry, context, hooks);
    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    EXPECT_EQ(result.response.code, 500);
    EXPECT_EQ(history.size(), 1u);
}

// ===== 工具出错（#26）：错误交给模型，循环继续；异常原文只进日志 =====
namespace
{
class SwitchAction final : public Action
{
public:
    const ActionDescriptor &descriptor() const override
    {
        static const ActionDescriptor value{"switch_it", "fake", {{"type", "object"}}, true, false};
        return value;
    }
    ActionResult execute(const nlohmann::json &arguments, const ActionContext &) override
    {
        received.push_back(arguments);
        if (arguments.empty())
            return {"没有参数也行", {}, {}, true};
        return {arguments.at("enabled").get<bool>() ? "开了" : "关了", {}, {}, true};
    }
    std::vector<nlohmann::json> received;
};

std::string outputOf(const std::function<void()> &action)
{
    testing::internal::CaptureStdout();
    testing::internal::CaptureStderr();
    action();
    const std::string output = testing::internal::GetCapturedStdout();
    return output + testing::internal::GetCapturedStderr();
}

bool has(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}
} // namespace

TEST_F(ToolLoopTest, WrongArgumentsGoBackToTheModelWhichCanTryAgain)
{
    const std::vector<std::pair<std::string, std::string>> cases{
        {R"({"enabled":tru)", "错误：参数不是合法的 JSON，工具没有执行。"},
        {R"({"enabled":true}garbage)", "错误：参数不是合法的 JSON，工具没有执行。"},
        {R"({"enabled":"是"})", "错误：参数缺失或类型不对，工具没有完成。"},
        {R"({"other":1})", "错误：参数缺失或类型不对，工具没有完成。"},
        {R"([1])", "错误：参数缺失或类型不对，工具没有完成。"},
    };
    SwitchAction action;
    registry.registerTool(std::make_unique<ActionTool>(action));
    for (const auto &[arguments, told] : cases)
    {
        SCOPED_TRACE(arguments);
        ScriptedModel model({toolResponse({call("2", "switch_it", R"({"enabled":true})")})});
        ToolLoopHooks hooks;
        hooks.request = model.fn();
        std::vector<ChatMessage> history = freshHistory();
        const ToolLoopResult result =
            runToolLoop(history, toolResponse({call("1", "switch_it", arguments)}), &registry, context, hooks);

        ASSERT_EQ(history.size(), 5u) << "第一次出错没有结束这一轮";
        EXPECT_EQ(history[2].content, told);
        EXPECT_EQ(history[4].content, "开了");
        EXPECT_EQ(result.stop, ToolLoopStop::Terminal) << "成功的终态结果照旧结束循环";
        EXPECT_EQ(result.terminal_content, "开了");
    }
}

// 一直写错也只能错到轮数上限为止
TEST_F(ToolLoopTest, RepeatedWrongArgumentsStopAtTheRoundLimit)
{
    SwitchAction action;
    registry.registerTool(std::make_unique<ActionTool>(action));
    const ChatResponse wrong = toolResponse({call("1", "switch_it", "not-json")});
    ScriptedModel model(std::vector<ChatResponse>(10, wrong));
    ToolLoopHooks hooks;
    hooks.maxRounds = 3;
    hooks.request = model.fn();
    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result = runToolLoop(history, wrong, &registry, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::RoundLimit);
    EXPECT_EQ(result.rounds, 3);
    EXPECT_TRUE(action.received.empty());
}

// 有的网关把无参数工具的参数传成空串：照常执行，回灌给网关的也是合法 JSON
TEST_F(ToolLoopTest, EmptyArgumentsCountAsAnEmptyObject)
{
    SwitchAction action;
    registry.registerTool(std::make_unique<ActionTool>(action));
    for (const bool normalize : {false, true})
        for (const char *arguments : {"", " \n"})
        {
            ScriptedModel model(std::vector<ChatResponse>{});
            ToolLoopHooks hooks;
            hooks.request = model.fn();
            hooks.normalizeExecutionArguments = normalize;
            std::vector<ChatMessage> history = freshHistory();
            const ToolLoopResult result =
                runToolLoop(history, toolResponse({call("1", "switch_it", arguments)}), &registry, context, hooks);
            EXPECT_EQ(result.terminal_content, "没有参数也行");
            EXPECT_EQ(history[1].tool_calls[0].arguments, "{}");
        }
}

TEST_F(ToolLoopTest, ExceptionTextGoesOnlyToTheLogWithSecretsHidden)
{
    addTool("boom", [](const std::string &, const ToolContext &) -> ToolResult
            { throw std::runtime_error("account overdue, key sk-test0123456789abcdef"); });
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    std::vector<ChatMessage> history = freshHistory();
    const std::string log = outputOf(
        [&] { runToolLoop(history, toolResponse({call("1", "boom")}), &registry, context, hooks); });

    EXPECT_EQ(history[2].content, "错误：工具执行时出错。");
    EXPECT_TRUE(has(log, "boom 执行异常：account overdue")) << log;
    EXPECT_FALSE(has(log, "sk-test")) << log;
}

// 本地工具（会话轮的 recall_context）也一样：参数坏了不让整轮中断
TEST_F(ToolLoopTest, LocalToolFailureIsHandledTheSameWay)
{
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    hooks.localToolNames = {"local"};
    hooks.runLocalTool = [](const ResponseToolCall &localCall)
    { return textResult(parseToolArguments(localCall.arguments).dump()); };
    std::vector<ChatMessage> history = freshHistory();
    const ToolLoopResult result =
        runToolLoop(history, toolResponse({call("1", "local", "not-json")}), nullptr, context, hooks);

    EXPECT_EQ(result.stop, ToolLoopStop::Completed);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_EQ(history[2].content, "错误：参数不是合法的 JSON，工具没有执行。");
}

// 工具自己写好的原因原样告诉模型，细节只进日志
TEST_F(ToolLoopTest, ReasonWrittenByTheToolReachesTheModel)
{
    addTool("search", [](const std::string &, const ToolContext &) -> ToolResult
            { throw ToolFailure("搜索失败：服务响应超时", "upstream said sk-test0123456789abcdef no"); });
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();
    std::vector<ChatMessage> history = freshHistory();
    const std::string log = outputOf(
        [&] { runToolLoop(history, toolResponse({call("1", "search")}), &registry, context, hooks); });

    EXPECT_EQ(history[2].content, "错误：搜索失败：服务响应超时。");
    EXPECT_TRUE(has(log, "upstream said")) << log;
    EXPECT_FALSE(has(log, "sk-test")) << log;
}

// 工具结果是外部内容：坏字节在这里换掉，不带进之后的请求；工具抛出的原因同样
TEST_F(ToolLoopTest, ToolResultsReachTheModelAsValidUtf8)
{
    addTool("broken", [](const std::string &, const ToolContext &) { return textResult("半\xE4\xBD"); });
    addTool("throws", [](const std::string &, const ToolContext &) -> ToolResult
            { throw ToolFailure("坏\xE4\xBD"); });
    ScriptedModel model({textResponse("好")});
    ToolLoopHooks hooks;
    hooks.request = model.fn();

    std::vector<ChatMessage> history = freshHistory();
    runToolLoop(history, toolResponse({call("c1", "broken"), call("c2", "throws")}), &registry, context, hooks);

    ASSERT_EQ(history.size(), 4U);
    EXPECT_EQ(history[2].content, "半\xEF\xBF\xBD");
    EXPECT_EQ(history[3].content, "错误：坏\xEF\xBF\xBD。");
}

namespace
{
// 说自己要留的工具：查的是参数里的 q
class LookupTool : public FakeTool
{
public:
    using FakeTool::FakeTool;
    std::string lookedUp(const std::string &args) const override
    {
        return "查了" + parseToolArguments(args).at("q").get<std::string>();
    }
};
} // namespace

TEST_F(ToolLoopTest, OnlyCallsThatReallyRanAndSaySoAreKept)
{
    const auto add = [this](const std::string &name, FakeTool::Behaviour behaviour, bool admin = false)
    { registry.registerTool(std::make_unique<LookupTool>(name, std::move(behaviour), admin)); };
    const auto answers = [](const std::string &, const ToolContext &) { return textResult("结果\xFF"); };
    add("search", answers);
    add("broken", [](const std::string &, const ToolContext &) -> ToolResult { throw ToolFailure("连不上"); });
    add("closed", answers);
    add("admin", answers, true);
    addTool("silent", answers);

    ToolLoopHooks hooks;
    hooks.request = [](const std::vector<ChatMessage> &) { return textResponse("好了"); };
    hooks.offered = [](const std::string &name) { return name != "closed"; };
    hooks.permitted = [](const Tool &tool) { return !tool.requiresAdmin(); };
    hooks.honourTerminal = false;
    std::vector<ChatMessage> history = freshHistory();
    const std::string arguments = R"({"q":"甲"})";
    const ToolLoopResult result = runToolLoop(
        history,
        toolResponse({call("1", "search", arguments), call("2", "silent", arguments), call("3", "closed", arguments),
                      call("4", "missing", arguments), call("5", "admin", arguments), call("6", "broken", arguments),
                      call("7", "search", "{}")}),
        &registry, context, hooks);
    ASSERT_EQ(result.lookups.size(), 2u) << "没说要留、没开放、没注册、没权限、说不出查了什么的都不留";
    EXPECT_EQ(result.lookups[0].what, "查了甲");
    EXPECT_EQ(result.lookups[0].result, history[2].content) << "留的就是回灌给模型的那段";
    EXPECT_EQ(result.lookups[1].result, "错误：连不上。");
}

// 用过的工具（#5）：调一次记一条，按先后，几趟连着记；抛异常与自己说没办成的都算失败
TEST_F(ToolLoopTest, EveryUseIsNotedInOrderWithHowItWent)
{
    addTool("good", [](const std::string &, const ToolContext &) { return textResult("好"); });
    addTool("says_failed", [](const std::string &, const ToolContext &) { return failedToolResult("错误：没成。"); });
    addTool("throws", [](const std::string &, const ToolContext &) -> ToolResult { throw std::runtime_error("坏了"); });
    ToolLoopHooks hooks;
    hooks.localToolNames = {"local"};
    hooks.runLocalTool = [](const ResponseToolCall &) { return textResult("就地"); };
    EXPECT_EQ(usedIn({toolResponse({call("1", "good"), call("2", "good"), call("3", "says_failed")}),
                      toolResponse({call("4", "throws"), call("5", "local")}), textResponse("好了")},
                     hooks),
              R"([{"name":"good","result":"ok"},{"name":"good","result":"ok"},{"name":"says_failed","result":"failed"},)"
              R"({"name":"throws","result":"failed"},{"name":"local","result":"ok"}])");
    EXPECT_EQ(usedIn({textResponse("直接说")}), "[]");
}

TEST_F(ToolLoopTest, RefusedCallsAreNotedButMadeUpNamesAreNot)
{
    addTool("closed", [](const std::string &, const ToolContext &) { return textResult("不该执行"); });
    addTool("admin_only", [](const std::string &, const ToolContext &) { return textResult("不该执行"); }, true);
    ToolLoopHooks hooks;
    hooks.offered = [](const std::string &name) { return name != "closed"; };
    hooks.permitted = [](const Tool &tool) { return !tool.requiresAdmin(); };
    EXPECT_EQ(usedIn({toolResponse({call("1", "closed"), call("2", "他说的一句私事"), call("3", "admin_only"),
                                    call("4", "closed")})},
                     hooks),
              R"([{"name":"closed","result":"not_offered"},{"name":"admin_only","result":"denied"}])")
        << "没有的工具，名字是模型编的，不记；权限被拒就停了，后面的没轮到";
}

// 半路停下：已经用过的都在，没轮到的不算
TEST_F(ToolLoopTest, WhatWasUsedSurvivesACutShortLoop)
{
    addTool("good", [](const std::string &, const ToolContext &) { return textResult("好"); });
    addTool("stopping", [](const std::string &, const ToolContext &)
            {
                ToolResult result;
                result.cancelled = true;
                return result;
            });
    EXPECT_EQ(usedIn({toolResponse({call("1", "good"), call("2", "stopping"), call("3", "good")})}),
              R"([{"name":"good","result":"ok"},{"name":"stopping","result":"cancelled"}])");

    ChatResponse failed;
    failed.code = 500;
    ChatResponse cancelled;
    cancelled.cancelled = true;
    for (const ChatResponse &ending : {failed, cancelled})
        EXPECT_EQ(usedIn({toolResponse({call("1", "good")}), ending}), R"([{"name":"good","result":"ok"}])");
}

TEST(ActionToolTest, AnActionThatDidNotWorkIsAFailedToolResult)
{
    class TwoWays final : public Action
    {
    public:
        const ActionDescriptor &descriptor() const override { return described; }
        ActionResult execute(const nlohmann::json &arguments, const ActionContext &) override
        {
            return arguments.empty() ? failedActionResult("没成") : ActionResult{"成了", {}, {}, false};
        }

    private:
        const ActionDescriptor described{"two_ways", "测试用", nlohmann::json::object()};
    } action;
    ActionTool tool(action);
    const ToolResult failed = tool.execute("{}", {});
    EXPECT_TRUE(failed.failed);
    EXPECT_FALSE(failed.terminal) << "她还能改了再试";
    EXPECT_EQ(failed.model_content, "没成");
    EXPECT_FALSE(tool.execute(R"({"a":1})", {}).failed);
}
