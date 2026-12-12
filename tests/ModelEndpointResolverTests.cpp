#include <gtest/gtest.h>

#include "ModelApiCaller/ModelEndpointOptions.h"
#include "ModelApiCaller/EndpointChatModel.h"
#include "ModelApiCaller/ModelEndpointResolver.h"
#include "ModelRegistry/ModelRegistry.h"
#include "utils/Live.h"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

namespace
{
std::filesystem::path writeRegistryFile(const std::string &name, const std::string &content)
{
    const std::filesystem::path path = std::filesystem::temp_directory_path() / name;
    std::ofstream output(path);
    output << content;
    return path;
}

class RegistryFile
{
public:
    RegistryFile(const std::string &name, const std::string &content)
        : path(writeRegistryFile(name, content)) {}
    ~RegistryFile()
    {
        std::error_code ignoredError;
        std::filesystem::remove(path, ignoredError);
    }
    void rewrite(const std::string &content) const { writeRegistryFile(path.filename().string(), content); }
    std::string string() const { return path.string(); }

private:
    std::filesystem::path path;
};

const char *kRegistry = R"({
    "Models": [
        {"ModelName": ["vision-model", "vision-model-mini"], "api_key": "key-v",
         "api_endpoint": "https://vision.example.com", "APIStandard": "OpenAI"},
        {"ModelName": ["claude-x"], "api_key": "key-a",
         "api_endpoint": "https://anthropic.example.com", "APIStandard": "Anthropic"}
    ]
})";
} // namespace

TEST(ModelEndpointResolverTest, FillsEndpointKeyAndStandardFromRegistryWhenOnlyModelConfigured)
{
    RegistryFile file("kleinbot-resolver-fill.json", kRegistry);
    ModelRegistry registry(file.string());

    ModelEndpointOptions configured;
    configured.model = "vision-model-mini";
    const ModelEndpointOptions resolved = resolveEndpoint(configured, registry);

    EXPECT_EQ(resolved.model, "vision-model-mini");
    EXPECT_EQ(resolved.endpoint, "https://vision.example.com");
    EXPECT_EQ(resolved.apiKey, "key-v");
    EXPECT_EQ(resolved.apiStandard, "OpenAI");
    EXPECT_TRUE(resolved.configured());
    EXPECT_TRUE(modelEndpointReadinessText(resolved, "视觉", "models.vision").empty())
        << "就绪检查跑在解析结果上：注册表形态不应被报未配置";
}

TEST(ModelEndpointResolverTest, KeepsExplicitEndpointUntouched)
{
    RegistryFile file("kleinbot-resolver-explicit.json", kRegistry);
    ModelRegistry registry(file.string());

    // 名字在注册表里也一样：显式端点优先，原样直连
    const ModelEndpointOptions configured{"vision-model", "https://direct.example.com", "sk-direct", "Anthropic"};
    const ModelEndpointOptions resolved = resolveEndpoint(configured, registry);

    EXPECT_EQ(resolved.model, "vision-model");
    EXPECT_EQ(resolved.endpoint, "https://direct.example.com");
    EXPECT_EQ(resolved.apiKey, "sk-direct");
    EXPECT_EQ(resolved.apiStandard, "Anthropic");
}

TEST(ModelEndpointResolverTest, UnknownOrEmptyModelStaysUnresolved)
{
    RegistryFile file("kleinbot-resolver-unknown.json", kRegistry);
    ModelRegistry registry(file.string());

    ModelEndpointOptions unknown;
    unknown.model = "not-registered";
    const ModelEndpointOptions resolved = resolveEndpoint(unknown, registry);
    EXPECT_EQ(resolved.model, "not-registered");
    EXPECT_TRUE(resolved.endpoint.empty());
    EXPECT_TRUE(resolved.apiKey.empty());
    EXPECT_TRUE(resolved.apiStandard.empty());
    EXPECT_FALSE(resolved.configured());
    EXPECT_FALSE(modelEndpointReadinessText(resolved, "视觉", "models.vision").empty());

    const ModelEndpointOptions empty = resolveEndpoint(ModelEndpointOptions{}, registry);
    EXPECT_TRUE(empty.model.empty());
    EXPECT_TRUE(empty.endpoint.empty());
}

TEST(ModelEndpointResolverTest, RegistryProviderResolvesAtCallTime)
{
    RegistryFile file("kleinbot-resolver-provider.json", R"({"Models": []})");
    ModelRegistry registry(file.string());

    ModelEndpointOptions configured;
    configured.model = "late-model";
    const EndpointProvider provider = registryEndpoint(configured, registry);
    EXPECT_TRUE(provider().endpoint.empty()) << "未注册时保持空端点";

    // 注册表热重载后，同一个 provider 下一次调用即拿到新端点
    file.rewrite(R"({
        "Models": [
            {"ModelName": ["late-model"], "api_key": "key-late",
             "api_endpoint": "https://late.example.com", "APIStandard": "OpenAI"}
        ]
    })");
    ASSERT_TRUE(registry.reload());
    EXPECT_EQ(provider().endpoint, "https://late.example.com");
    EXPECT_EQ(provider().apiKey, "key-late");
}

// 配置实时生效（L1.b）：provider 每次调用先取活值的快照再按注册表解析，
// 配置换了下一次调用即用新值；换值之前拿到的结果不变
TEST(ModelEndpointResolverTest, LiveProviderReadsConfigurationAtEachCall)
{
    RegistryFile file("kleinbot-resolver-live.json", kRegistry);
    ModelRegistry registry(file.string());

    ModelEndpointOptions initial;
    initial.model = "vision-model";
    Live<ModelEndpointOptions> configured(initial);
    const EndpointProvider provider = registryEndpoint(configured, registry);
    const ModelEndpointOptions before = provider();
    EXPECT_EQ(before.endpoint, "https://vision.example.com");
    EXPECT_EQ(before.apiKey, "key-v");

    // 注册表形态换成另一个注册名：下一次调用按新名字解析
    ModelEndpointOptions renamed;
    renamed.model = "claude-x";
    configured.set(renamed);
    const ModelEndpointOptions after = provider();
    EXPECT_EQ(after.model, "claude-x");
    EXPECT_EQ(after.endpoint, "https://anthropic.example.com");
    EXPECT_EQ(after.apiKey, "key-a");
    EXPECT_EQ(after.apiStandard, "Anthropic");
    EXPECT_EQ(before.endpoint, "https://vision.example.com") << "换值之前拿到的结果不变";

    // 换成全配形态：原样直连
    configured.set(ModelEndpointOptions{"vision-model", "https://direct.example.com", "sk-direct", "OpenAI"});
    EXPECT_EQ(provider().endpoint, "https://direct.example.com");
    EXPECT_EQ(provider().apiKey, "sk-direct");

    // 清空：未配置，由调用方的就绪检查处理
    configured.set(ModelEndpointOptions{});
    EXPECT_FALSE(provider().configured());
}

TEST(ModelEndpointResolverTest, FixedAndEmptyProviders)
{
    const ModelEndpointOptions options{"m", "https://e.example.com", "k", "OpenAI"};
    const EndpointProvider fixed = fixedEndpoint(options);
    EXPECT_EQ(currentEndpoint(fixed).endpoint, "https://e.example.com");
    EXPECT_EQ(currentEndpoint(fixed).model, "m");

    const EndpointProvider none;
    EXPECT_FALSE(currentEndpoint(none).configured());
}

TEST(ModelEndpointResolverTest, ToChatModelMapsConnectionFields)
{
    const ModelEndpointOptions options{"model-name", "https://e.example.com", "sk-1", "Anthropic"};
    const ChatModel model = toChatModel(options);
    EXPECT_EQ(model.endpoint, "https://e.example.com");
    EXPECT_EQ(model.api_key, "sk-1");
    EXPECT_EQ(model.api_standard, "Anthropic");
    EXPECT_TRUE(model.modelList.empty()) << "模型名不进 ChatModel，单独作 model_name 传给 Dock";
    EXPECT_TRUE(model.visionModels.empty());
}

// 配置实时生效 L2.c：judge 每次决策解析一次，调用的端点与记录的模型名出自同一次解析。
// 指定模型注册了就用它；没注册（或没写）就用 worker 端点、记 worker 的名字；worker 也没写
// 模型名时端点未配置（调用方回退默认模型），名字记默认模型
TEST(ModelEndpointResolverTest, LabeledEndpointPairsCalledModelWithRecordedLabel)
{
    RegistryFile file("kleinbot-resolver-labeled.json", kRegistry);
    ModelRegistry registry(file.string());
    ModelEndpointOptions worker;
    worker.model = "vision-model";

    const LabeledEndpoint preferred = resolveLabeledEndpoint("claude-x", worker, "chat-default", registry);
    EXPECT_EQ(preferred.modelLabel, "claude-x");
    EXPECT_EQ(preferred.endpoint.model, "claude-x");
    EXPECT_EQ(preferred.endpoint.endpoint, "https://anthropic.example.com");

    const LabeledEndpoint unregistered =
        resolveLabeledEndpoint("not-registered", worker, "chat-default", registry);
    EXPECT_EQ(unregistered.modelLabel, "vision-model");
    EXPECT_EQ(unregistered.endpoint.model, "vision-model");
    EXPECT_EQ(unregistered.endpoint.endpoint, "https://vision.example.com");

    const LabeledEndpoint followsWorker = resolveLabeledEndpoint("", worker, "chat-default", registry);
    EXPECT_EQ(followsWorker.modelLabel, followsWorker.endpoint.model);

    const LabeledEndpoint fallsBack =
        resolveLabeledEndpoint("", ModelEndpointOptions{}, "chat-default", registry);
    EXPECT_FALSE(fallsBack.endpoint.configured());
    EXPECT_EQ(fallsBack.modelLabel, "chat-default");
}

// 按顺序换模型（ADR-037）：按给定顺序解析，解析不出的跳过，同一个模型只留一次，全配形态原样直连
TEST(ModelEndpointResolverTest, EndpointChainKeepsOrderSkipsUnresolvedAndDropsDuplicates)
{
    RegistryFile file("kleinbot-resolver-chain.json", kRegistry);
    ModelRegistry registry(file.string());
    const ModelEndpointOptions direct{"direct-model", "https://direct.example.com", "key-d", "OpenAI"};

    const EndpointChain chain = resolveEndpointChain({ModelEndpointOptions{"claude-x"},
                                                      ModelEndpointOptions{"not-registered"},
                                                      ModelEndpointOptions{},
                                                      ModelEndpointOptions{"vision-model"},
                                                      ModelEndpointOptions{"vision-model"},
                                                      direct,
                                                      ModelEndpointOptions{"claude-x"}},
                                                     registry);
    ASSERT_EQ(chain.size(), 3u);
    EXPECT_EQ(chain[0].modelLabel, "claude-x");
    EXPECT_EQ(chain[0].endpoint.endpoint, "https://anthropic.example.com");
    EXPECT_EQ(chain[0].endpoint.apiStandard, "Anthropic");
    EXPECT_EQ(chain[1].modelLabel, "vision-model");
    EXPECT_EQ(chain[1].endpoint.apiKey, "key-v");
    EXPECT_EQ(chain[2].modelLabel, "direct-model");
    EXPECT_EQ(chain[2].endpoint.endpoint, "https://direct.example.com");

    EXPECT_TRUE(resolveEndpointChain({ModelEndpointOptions{"not-registered"}}, registry).empty());
}

// 来源跟着地址与密钥走：按注册表补齐的换成注册表那一项，直连的保留配置路径；
// toChatModel 原样带过去，Dock 上报时才能指到真正要改的那一处
TEST(ModelEndpointResolverTest, SourceFollowsWhereEndpointAndKeyCameFrom)
{
    RegistryFile file("kleinbot-resolver-source.json", kRegistry);
    ModelRegistry registry(file.string());

    ModelEndpointOptions registryForm;
    registryForm.model = "vision-model";
    registryForm.source = "配置 models.vision";
    const ModelEndpointOptions fromRegistry = resolveEndpoint(registryForm, registry);
    EXPECT_EQ(fromRegistry.source, "模型注册表里 vision.example.com 那一项");
    EXPECT_EQ(toChatModel(fromRegistry).source, fromRegistry.source);

    ModelEndpointOptions direct;
    direct.model = "vision-model";
    direct.endpoint = "https://direct.example.com/v1";
    direct.apiStandard = "OpenAI";
    direct.source = "配置 models.vision";
    EXPECT_EQ(resolveEndpoint(direct, registry).source, "配置 models.vision");

    ModelEndpointOptions unknown;
    unknown.model = "not-registered";
    unknown.source = "配置 models.vision";
    EXPECT_EQ(resolveEndpoint(unknown, registry).source, "配置 models.vision")
        << "注册表里找不到时没有换地址，来源也不该换";
}

TEST(ModelEndpointResolverTest, RegistryEntrySourceNamesOnlyTheHost)
{
    EXPECT_EQ(registryEntrySource("https://api.deepseek.com/v1/chat/completions", 0),
              "模型注册表里 api.deepseek.com 那一项");
    EXPECT_EQ(registryEntrySource("relay.example.com:8443/v1", 1),
              "模型注册表里 relay.example.com 那一项");
    const std::string withAccount =
        registryEntrySource("https://someone:secret@relay.example.com:8443/v1?x=1", 2);
    EXPECT_EQ(withAccount, "模型注册表里 relay.example.com 那一项");
    EXPECT_EQ(withAccount.find("secret"), std::string::npos) << "账号不能带进日志";
    EXPECT_EQ(registryEntrySource("", 2), "模型注册表第 3 项");
}

TEST(ModelEndpointResolverTest, RegistryReloadFillsEachEntrySource)
{
    RegistryFile file("kleinbot-resolver-reload-source.json", kRegistry);
    ModelRegistry registry(file.string());
    const std::optional<ChatModel> found = registry.find("claude-x");
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->source, "模型注册表里 anthropic.example.com 那一项");
}

TEST(ModelEndpointResolverTest, EndpointHostHandlesTrickyAddresses)
{
    EXPECT_EQ(endpointHost("relay.example.com/v1?u=https://other.example.com"), "relay.example.com")
        << "查询串里夹带的 :// 不能当成协议分隔";
    EXPECT_EQ(endpointHost("http://[::1]:8080/v1"), "[::1]");
    EXPECT_EQ(endpointHost("https://a:b@[2001:db8::1]:443/x"), "[2001:db8::1]");
    EXPECT_EQ(endpointHost("https://host.example.com"), "host.example.com");
    EXPECT_EQ(endpointHost(""), "");
}

// 同一主机名出现在不止一项（同一供应商的两把密钥）：带上序号才分得清是哪一项
TEST(ModelEndpointResolverTest, SharedHostEntriesAreNumbered)
{
    RegistryFile file("kleinbot-resolver-shared-host.json", R"({
        "Models": [
            {"ModelName": ["a-model"], "api_key": "key-1",
             "api_endpoint": "https://same.example.com/v1", "APIStandard": "OpenAI"},
            {"ModelName": ["b-model"], "api_key": "key-2",
             "api_endpoint": "https://same.example.com/v1", "APIStandard": "OpenAI"},
            {"ModelName": ["c-model"], "api_key": "key-3",
             "api_endpoint": "https://other.example.com/v1", "APIStandard": "OpenAI"}
        ]
    })");
    ModelRegistry registry(file.string());
    EXPECT_EQ(registry.find("a-model")->source, "模型注册表第 1 项（same.example.com）");
    EXPECT_EQ(registry.find("b-model")->source, "模型注册表第 2 项（same.example.com）");
    EXPECT_EQ(registry.find("c-model")->source, "模型注册表里 other.example.com 那一项");
}
