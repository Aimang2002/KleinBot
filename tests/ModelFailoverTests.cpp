#include <gtest/gtest.h>

#include "Memory/MemoryExtractor.h"
#include "ModelApiCaller/ModelFailover.h"
#include "ModelRegistry/ModelRegistry.h"
#include "TestTempPath.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

// 按顺序换模型（ADR-037）：首选没成或超时就改用下一个；取消立即停；长期记忆提取用同一套

namespace
{
LabeledEndpoint target(const std::string &model)
{
    return {ModelEndpointOptions{model, "https://" + model + ".example.com", "key", "OpenAI"}, model};
}

ChatResponse answered(const std::string &content)
{
    ChatResponse response;
    response.code = 200;
    response.content = content;
    return response;
}

ChatResponse failed(int code)
{
    ChatResponse response;
    response.code = code;
    return response;
}

class EmptyRegistry
{
public:
    EmptyRegistry() : path(testTempPath("failover-registry.json"))
    {
        std::ofstream(path) << R"({"Models":[]})";
    }
    ~EmptyRegistry()
    {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
    std::string string() const { return path.string(); }

private:
    std::filesystem::path path;
};

const char *kExtraction =
    R"({"memories":[{"action":"upsert","memory_key":"preference.favorite_game","memory_type":"preference",)"
    R"("canonical_text":"用户最喜欢玩原神","search_text":"原神 游戏 喜欢","importance":0.6,"confidence":0.9}]})";
} // namespace

TEST(ModelFailoverTest, StopsAtTheFirstModelThatAnswers)
{
    std::vector<std::string> called;
    const FailoverResult result = requestInOrder({target("a"), target("b")}, "测试",
                                                 [&called](const ModelEndpointOptions &endpoint)
                                                 {
                                                     called.push_back(endpoint.model);
                                                     return answered("好");
                                                 });
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.modelLabel, "a");
    EXPECT_EQ(result.attempts, 1u);
    EXPECT_EQ(called, std::vector<std::string>{"a"});
}

TEST(ModelFailoverTest, ErrorTimeoutOrEmptyReplyMovesToTheNextModel)
{
    std::vector<std::string> called;
    const FailoverResult result = requestInOrder({target("a"), target("b"), target("c"), target("d")}, "测试",
                                                 [&called](const ModelEndpointOptions &endpoint)
                                                 {
                                                     called.push_back(endpoint.model);
                                                     if (endpoint.model == "a")
                                                         return failed(502);
                                                     if (endpoint.model == "b")
                                                         return failed(504); // 超时
                                                     if (endpoint.model == "c")
                                                         return answered(""); // 空回复
                                                     return answered("{}");
                                                 });
    EXPECT_TRUE(result.ok());
    EXPECT_EQ(result.modelLabel, "d");
    EXPECT_EQ(result.attempts, 4u);
    EXPECT_EQ(called, (std::vector<std::string>{"a", "b", "c", "d"}));
}

TEST(ModelFailoverTest, AllFailedKeepsTheLastReplyAndCancelStopsAtOnce)
{
    const FailoverResult all = requestInOrder({target("a"), target("b")}, "测试",
                                              [](const ModelEndpointOptions &endpoint)
                                              { return failed(endpoint.model == "a" ? 502 : 401); });
    EXPECT_FALSE(all.ok());
    EXPECT_EQ(all.attempts, 2u);
    EXPECT_EQ(all.modelLabel, "b");
    EXPECT_EQ(all.response.code, 401);

    // 关机取消：不换下一个
    std::size_t calls = 0;
    const FailoverResult cancelled = requestInOrder({target("a"), target("b")}, "测试",
                                                    [&calls](const ModelEndpointOptions &)
                                                    {
                                                        ++calls;
                                                        ChatResponse response;
                                                        response.cancelled = true;
                                                        return response;
                                                    });
    EXPECT_FALSE(cancelled.ok());
    EXPECT_TRUE(cancelled.response.cancelled);
    EXPECT_EQ(calls, 1u);

    // 没有可调的：什么都不调
    const FailoverResult none = requestInOrder({}, "测试",
                                               [&calls](const ModelEndpointOptions &)
                                               {
                                                   ++calls;
                                                   return answered("不该调到");
                                               });
    EXPECT_FALSE(none.ok());
    EXPECT_EQ(none.attempts, 0u);
    EXPECT_EQ(calls, 1u);
}

// 长期记忆提取：首选没成就改用下一个，提取结果照常；都没成时算没成（这次的请求存进学习积压，见 LearningBacklogTests）
TEST(ModelFailoverTest, MemoryExtractionMovesToTheNextModelWhenThePreferredOneFails)
{
    EmptyRegistry file;
    ModelRegistry registry(file.string());
    MemoryTurn turn;
    turn.user_text = "我最喜欢玩原神";
    turn.assistant_text = "记住了";
    turn.source_start_id = 1;
    turn.source_end_id = 2;
    const EndpointChain chain{target("first"), target("second")};

    std::vector<std::string> called;
    MemoryExtractor extractor(
        [&called](const ModelEndpointOptions &endpoint, const ChatRequest &)
        {
            called.push_back(endpoint.model);
            return endpoint.model == "first" ? failed(502) : answered(kExtraction);
        },
        registry);
    const ExtractionOutcome outcome = extractor.extract(10, {turn}, chain);
    EXPECT_EQ(called, (std::vector<std::string>{"first", "second"}));
    EXPECT_EQ(outcome.status, ExtractionOutcome::Status::Done);
    ASSERT_EQ(outcome.mutations.size(), 1u);
    EXPECT_EQ(outcome.mutations.front().item.memory_key, "preference.favorite_game");
    EXPECT_EQ(outcome.mutations.front().item.user_id, 10u);

    called.clear();
    MemoryExtractor failing(
        [&called](const ModelEndpointOptions &endpoint, const ChatRequest &)
        {
            called.push_back(endpoint.model);
            return failed(504);
        },
        registry);
    const ExtractionOutcome none = failing.extract(10, {turn}, chain);
    EXPECT_EQ(none.status, ExtractionOutcome::Status::Failed) << "都没成：这批该存进积压";
    EXPECT_TRUE(none.mutations.empty());
    EXPECT_EQ(called.size(), 2u);

    // 关机取消：单独一种
    MemoryExtractor cancelled(
        [](const ModelEndpointOptions &, const ChatRequest &)
        {
            ChatResponse response;
            response.cancelled = true;
            return response;
        },
        registry);
    EXPECT_EQ(cancelled.extract(10, {turn}, chain).status, ExtractionOutcome::Status::Cancelled);
}

// Issue #21：几条里坏一条只丢那一条；整份读不出是单独一种结果
TEST(ModelFailoverTest, MemoryExtractionDropsOnlyTheBadEntryAndRecordsNothingFromUnreadableReplies)
{
    EmptyRegistry file;
    ModelRegistry registry(file.string());
    MemoryTurn turn;
    turn.user_text = "我养了一只猫，最近搬家了";
    turn.assistant_text = "记住了";
    const auto extract = [&](const std::string &reply)
    {
        MemoryExtractor extractor([&reply](const ModelEndpointOptions &, const ChatRequest &) { return answered(reply); },
                                  registry);
        return extractor.extract(10, {turn}, EndpointChain{target("only")});
    };

    const ExtractionOutcome partial = extract(R"({"memories":[
        {"memory_key":"pet.cat","canonical_text":"用户养了一只猫","search_text":null,"importance":null,"confidence":"高"},
        {"memory_key":null,"canonical_text":"没有 key 的一条"},
        {"memory_key":"event.move","canonical_text":"用户最近搬家了","action":null,"subject_key":null,"importance":0.8}]})");
    EXPECT_EQ(partial.status, ExtractionOutcome::Status::Done);
    ASSERT_EQ(partial.mutations.size(), 2u);
    EXPECT_EQ(partial.mutations[0].item.memory_key, "pet.cat");
    EXPECT_EQ(partial.mutations[0].item.search_text, "用户养了一只猫") << "没有检索词时沿用正文";
    EXPECT_DOUBLE_EQ(partial.mutations[0].item.importance, 0.5);
    EXPECT_DOUBLE_EQ(partial.mutations[0].item.confidence, 0.5);
    EXPECT_EQ(partial.mutations[1].item.memory_key, "event.move");
    EXPECT_EQ(partial.mutations[1].action, "upsert");
    EXPECT_DOUBLE_EQ(partial.mutations[1].item.importance, 0.8);

    const ExtractionOutcome nothing = extract(R"({"memories":[]})");
    EXPECT_EQ(nothing.status, ExtractionOutcome::Status::Done) << "没什么可记是正常的回答";
    EXPECT_TRUE(nothing.mutations.empty());

    for (const char *unreadable : {"不是 JSON", R"({"memories":[{"memory_key":"pet.cat"},{"memory_key":"ev)", "{}",
                                   R"({"memories":null})", R"([{"memory_key":"pet.cat"}])"})
    {
        const ExtractionOutcome outcome = extract(unreadable);
        EXPECT_EQ(outcome.status, ExtractionOutcome::Status::Unreadable) << unreadable;
        EXPECT_TRUE(outcome.mutations.empty()) << unreadable;
    }
}

// 整份读不出时原样再问一次，至多一次；第二次按它自己的结果算
TEST(ModelFailoverTest, UnreadableExtractionIsAskedOnceMoreWithTheSameRequest)
{
    EmptyRegistry file;
    ModelRegistry registry(file.string());
    MemoryTurn turn;
    turn.user_text = "我最喜欢玩原神";
    turn.assistant_text = "记住了";
    ChatResponse cancelled;
    cancelled.cancelled = true;
    using Status = ExtractionOutcome::Status;
    const std::vector<std::pair<ChatResponse, Status>> secondAnswers{
        {answered(kExtraction), Status::Done}, {answered("还是读不出"), Status::Unreadable},
        {failed(504), Status::Failed}, {cancelled, Status::Cancelled}};
    for (const auto &[second, expected] : secondAnswers)
    {
        std::vector<ChatRequest> received;
        MemoryExtractor extractor(
            [&received, &second = second](const ModelEndpointOptions &, const ChatRequest &request)
            {
                received.push_back(request);
                return received.size() == 1 ? answered("读不出") : second;
            },
            registry);
        const ExtractionOutcome outcome = extractor.extract(10, {turn}, EndpointChain{target("only")});
        EXPECT_EQ(outcome.status, expected);
        EXPECT_EQ(outcome.mutations.size(), expected == Status::Done ? 1U : 0U);
        ASSERT_EQ(received.size(), 2U);
        EXPECT_EQ(received[1].system_prompt, received[0].system_prompt);
        EXPECT_EQ(received[1].history.back().content, received[0].history.back().content);
    }
}

// 存进学习积压的就是发给模型的那一份（ADR-037）：按存下的提示词原样重发，模型收到的一字不差，结果照常解析
TEST(ModelFailoverTest, MemoryExtractionRequestCanBeStoredAndSentAgainVerbatim)
{
    EmptyRegistry file;
    ModelRegistry registry(file.string());
    MemoryTurn turn;
    turn.user_text = "我最喜欢玩原神";
    turn.assistant_text = "记住了";
    turn.source_start_id = 7;
    turn.source_end_id = 8;

    std::vector<ChatRequest> received;
    MemoryExtractor extractor(
        [&received](const ModelEndpointOptions &endpoint, const ChatRequest &request)
        {
            received.push_back(request);
            return endpoint.model == "down" ? failed(502) : answered(kExtraction);
        },
        registry, [](ConversationKind kind, std::uint64_t number)
        { return (kind == ConversationKind::Direct ? "一对一-" : "多人-") + std::to_string(number); });
    const ExtractionRequest request = extractor.buildRequest(10, {turn});
    EXPECT_EQ(request.sourceStartId, 7);
    EXPECT_EQ(request.sourceEndId, 8);
    EXPECT_EQ(extractor.send(10, request, EndpointChain{target("down")}).status, ExtractionOutcome::Status::Failed);

    // 之后原样重发：只用存下的四样东西
    const ExtractionRequest stored{request.systemPrompt, request.userPrompt, request.sourceStartId, request.sourceEndId};
    const ExtractionOutcome outcome = extractor.send(10, stored, EndpointChain{target("up")});
    ASSERT_EQ(received.size(), 2u);
    EXPECT_EQ(received[1].system_prompt, received[0].system_prompt);
    ASSERT_EQ(received[1].history.size(), 1u);
    EXPECT_EQ(received[1].history[0].content, received[0].history[0].content);
    EXPECT_EQ(received[0].usage_label, "长期记忆提取");
    EXPECT_EQ(received[0].conversation_id, "一对一-10");
    EXPECT_EQ(outcome.status, ExtractionOutcome::Status::Done);
    ASSERT_EQ(outcome.mutations.size(), 1u);
    EXPECT_EQ(outcome.mutations.front().item.source_start_id, 7);
    EXPECT_EQ(outcome.mutations.front().item.source_end_id, 8);
}
