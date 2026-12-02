#include <gtest/gtest.h>

#include "Memory/MemoryExtractor.h"
#include "ModelApiCaller/ModelFailover.h"
#include "ModelRegistry/ModelRegistry.h"

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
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
    EmptyRegistry() : path(std::filesystem::temp_directory_path() / "kleinbot-failover-registry.json")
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

// 长期记忆提取：首选没成就改用下一个，提取结果照常；都没成时什么都不提取（这一批不写）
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
    const std::vector<MemoryMutation> mutations = extractor.extract(10, {turn}, chain);
    EXPECT_EQ(called, (std::vector<std::string>{"first", "second"}));
    ASSERT_EQ(mutations.size(), 1u);
    EXPECT_EQ(mutations.front().item.memory_key, "preference.favorite_game");
    EXPECT_EQ(mutations.front().item.user_id, 10u);

    called.clear();
    MemoryExtractor failing(
        [&called](const ModelEndpointOptions &endpoint, const ChatRequest &)
        {
            called.push_back(endpoint.model);
            return failed(504);
        },
        registry);
    EXPECT_TRUE(failing.extract(10, {turn}, chain).empty());
    EXPECT_EQ(called.size(), 2u);
}
