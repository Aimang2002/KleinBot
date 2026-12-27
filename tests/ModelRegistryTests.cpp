#include <gtest/gtest.h>

#include "ModelRegistry/ModelRegistry.h"
#include "../Library/nlohmann/json.hpp"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace
{
std::filesystem::path writeRegistryFile(const std::string &name, const std::string &content)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
    std::ofstream output(path);
    output << content;
    return path;
}
}

TEST(ModelRegistryHotReloadTest, ReloadPicksUpNewModelsAndKeepsOldTableOnFailure)
{
    const auto path = writeRegistryFile("kleinbot-registry-hot-reload.json", R"({
        "Models": [
            {"ModelName": ["model-a"], "api_key": "key-a",
             "api_endpoint": "https://a.example.com", "APIStandard": "OpenAI"}
        ]
    })");

    ModelRegistry registry(path.string());
    ASSERT_TRUE(registry.find("model-a").has_value());
    EXPECT_FALSE(registry.find("model-b").has_value());

    // 加入新模型后热重载：进程内立即可见，无需重启
    writeRegistryFile("kleinbot-registry-hot-reload.json", R"({
        "Models": [
            {"ModelName": ["model-a"], "api_key": "key-a",
             "api_endpoint": "https://a.example.com", "APIStandard": "OpenAI"},
            {"ModelName": ["model-b"], "api_key": "key-b",
             "api_endpoint": "https://b.example.com", "APIStandard": "OpenAI"}
        ]
    })");
    EXPECT_TRUE(registry.reload());
    ASSERT_TRUE(registry.find("model-b").has_value());
    EXPECT_EQ(registry.find("model-b")->api_key, "key-b");
    EXPECT_EQ(registry.all().size(), 2u);

    // 损坏的文件重载失败：返回 false，旧表原样保留继续服务
    writeRegistryFile("kleinbot-registry-hot-reload.json", "{ not valid json");
    EXPECT_FALSE(registry.reload());
    ASSERT_TRUE(registry.find("model-a").has_value());
    ASSERT_TRUE(registry.find("model-b").has_value());

    std::error_code ignoredError;
    std::filesystem::remove(path, ignoredError);
}

TEST(ModelRegistryHotReloadTest, FindReturnsACopyIndependentOfLaterReloads)
{
    const auto path = writeRegistryFile("kleinbot-registry-copy.json", R"({
        "Models": [
            {"ModelName": ["model-a"], "api_key": "key-a",
             "api_endpoint": "https://a.example.com", "APIStandard": "OpenAI"}
        ]
    })");

    ModelRegistry registry(path.string());
    const std::optional<ChatModel> fetched = registry.find("model-a");
    ASSERT_TRUE(fetched.has_value());

    // 改副本不影响注册表；重载换表后已取出的副本也保持有效
    ChatModel mutated = *fetched;
    mutated.api_key = "mutated";
    EXPECT_EQ(registry.find("model-a")->api_key, "key-a");

    std::error_code ignoredError;
    std::filesystem::remove(path, ignoredError);
}

// 注册表 JSON 取名字的规则只有一处（registryModelNames，ModelRegistry::reload 共用）：
// 有 ModelName 数组就只读它、忽略 name；否则读 name；去重并排序
TEST(ModelRegistryNameRuleTest, ModelNameWinsOverNameAndNamesAreDeduplicated)
{
    const nlohmann::json document = nlohmann::json::parse(R"({
        "Models": [
            {"ModelName": ["only-modelname"], "name": ["ignored-by-modelname"]},
            {"name": ["legacy-name"]},
            {"ModelName": ["only-modelname", "second"]},
            {"ModelName": "not-an-array", "name": ["fallback-from-name"]}
        ]
    })");
    const std::vector<std::string> names = registryModelNames(document);
    EXPECT_EQ(names, (std::vector<std::string>{"fallback-from-name", "legacy-name",
                                               "only-modelname", "second"}));

    // 非对象 / 没有 Models 数组：空
    EXPECT_TRUE(registryModelNames(nlohmann::json::parse(R"({"Models": {}})")).empty());
    EXPECT_TRUE(registryModelNames(nlohmann::json::array()).empty());
}

// reload 采用同一规则：同一条目里 ModelName 存在时不再读 name
TEST(ModelRegistryNameRuleTest, ReloadUsesTheSameRuleAsRegistryModelNames)
{
    const auto path = writeRegistryFile("kleinbot-registry-name-rule.json", R"({
        "Models": [
            {"ModelName": ["only-modelname"], "name": ["ignored-by-modelname"],
             "api_key": "key", "api_endpoint": "https://a.example.com",
             "APIStandard": "OpenAI"},
            {"name": ["legacy-name"], "api_key": "key",
             "api_endpoint": "https://b.example.com", "APIStandard": "OpenAI"}
        ]
    })");
    ModelRegistry registry(path.string());
    EXPECT_EQ(registry.modelNames(),
              (std::vector<std::string>{"legacy-name", "only-modelname"}));
    EXPECT_FALSE(registry.find("ignored-by-modelname").has_value());

    std::error_code ignoredError;
    std::filesystem::remove(path, ignoredError);
}

// Issue #21：手改注册表留下 null 或写错类型时照常加载，那一项按空处理并记 ERROR 指明是哪一项的哪个字段；
// 日志里不能出现字段的值
TEST(ModelRegistryTolerantLoadTest, WrongTypedFieldsAreBlankAndReportedWithoutTheirValues)
{
    const auto path = writeRegistryFile("kleinbot-registry-null-field.json", R"({
        "Models": [
            {"ModelName": ["good"], "api_key": "k", "api_endpoint": "https://a.example.test", "APIStandard": "OpenAI"},
            {"ModelName": [null, "null-key", "second"], "api_key": null,
             "api_endpoint": "https://b.example.test", "APIStandard": "OpenAI"},
            {"ModelName": ["wrong-type"], "api_key": ["fake-secret-value"], "api_endpoint": 5, "APIStandard": null},
            {"ModelName": ["missing-fields"]},
            null
        ]
    })");
    testing::internal::CaptureStderr();
    ModelRegistry registry(path.string());
    const std::string log = testing::internal::GetCapturedStderr();

    ASSERT_EQ(registry.all().size(), 5u);
    EXPECT_EQ(registry.find("good")->api_key, "k");
    ASSERT_TRUE(registry.find("null-key").has_value());
    EXPECT_TRUE(registry.find("null-key")->api_key.empty());
    EXPECT_EQ(registry.find("null-key")->endpoint, "https://b.example.test");
    ASSERT_TRUE(registry.find("wrong-type").has_value());
    EXPECT_TRUE(registry.find("wrong-type")->api_key.empty());
    EXPECT_TRUE(registry.find("wrong-type")->endpoint.empty());
    EXPECT_TRUE(registry.find("wrong-type")->api_standard.empty());

    EXPECT_NE(log.find("第 2 项（null-key）的 api_key"), std::string::npos) << log;
    EXPECT_NE(log.find("第 3 项（wrong-type）的 api_key"), std::string::npos) << log;
    EXPECT_NE(log.find("第 3 项（wrong-type）的 api_endpoint"), std::string::npos) << log;
    EXPECT_NE(log.find("第 3 项（wrong-type）的 APIStandard"), std::string::npos) << log;
    EXPECT_NE(log.find("第 5 项"), std::string::npos) << log;
    EXPECT_EQ(log.find("fake-secret-value"), std::string::npos);
    EXPECT_EQ(log.find("第 1 项"), std::string::npos);
    EXPECT_EQ(log.find("第 4 项"), std::string::npos) << "字段没写不算写错";

    std::error_code ignoredError;
    std::filesystem::remove(path, ignoredError);
}
