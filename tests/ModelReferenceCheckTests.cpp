#include <gtest/gtest.h>

#include "Configuration/ModelReferenceCheck.h"

#include <algorithm>
#include <string>
#include <vector>

namespace
{
SchemaConfig baseConfig()
{
    SchemaConfig config;
    config.chat.defaultModel = "chat-default";
    // 没写 memory.model 时加载阶段会填成 chat.default_model，这里按加载后的形态
    config.memory.model = config.chat.defaultModel;
    return config;
}

const ConfigDiagnostic *findByPath(const std::vector<ConfigDiagnostic> &diagnostics,
                                   const std::string &path)
{
    const auto found = std::find_if(
        diagnostics.begin(), diagnostics.end(),
        [&path](const ConfigDiagnostic &diagnostic) { return diagnostic.path == path; });
    return found == diagnostics.end() ? nullptr : &*found;
}
}

// 硬引用（chat.default_model）不在注册表：Error，消息里带模型名与修法
TEST(ModelReferenceCheckTest, MissingHardReferenceIsAnError)
{
    SchemaConfig config = baseConfig();
    config.chat.defaultModel = "missing-default";
    config.memory.model = "missing-default";

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"other-model"});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "chat.default_model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Error);
    EXPECT_NE(diagnostics[0].message.find("missing-default"), std::string::npos);
    EXPECT_NE(diagnostics[0].message.find("当前模型未注册"), std::string::npos);
}

// 注册表为空时纯函数仍按引用性质给出 Error；首次部署的降级由调用方（面板保存配置）决定
TEST(ModelReferenceCheckTest, EmptyRegistryKeepsHardReferenceAsError)
{
    SchemaConfig config = baseConfig();
    const std::vector<ConfigDiagnostic> diagnostics = checkModelReferences(config, {});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "chat.default_model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Error);
}

// 软引用（memory.model / affect.judge_model / models.worker.model）缺失：Warning
TEST(ModelReferenceCheckTest, MissingSoftReferencesAreWarnings)
{
    SchemaConfig config = baseConfig();
    config.memory.model = "memory-missing";
    config.affect.enabled = true;
    config.affect.policy = "judge";
    config.affect.judgeModel = "judge-missing";
    config.models.worker.model = "worker-missing";

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"});
    ASSERT_EQ(diagnostics.size(), 3U);
    for (const char *path : {"memory.model", "affect.judge_model", "models.worker.model"})
    {
        const ConfigDiagnostic *diagnostic = findByPath(diagnostics, path);
        ASSERT_NE(diagnostic, nullptr) << path;
        EXPECT_EQ(diagnostic->severity, ConfigSeverity::Warning) << path;
    }
    EXPECT_NE(findByPath(diagnostics, "affect.judge_model")->message.find("judge-missing"),
              std::string::npos);
}

// judge_model 只在 affect 打开且策略选 judge 时才用：用不到就不检查，别刷噪音
TEST(ModelReferenceCheckTest, JudgeModelOnlyCheckedWhenJudgeIsInUse)
{
    SchemaConfig config = baseConfig();
    config.affect.judgeModel = "judge-missing";
    EXPECT_TRUE(checkModelReferences(config, {"chat-default"}).empty()) << "affect 关着";

    config.affect.enabled = true; // 策略仍是 baseline
    EXPECT_TRUE(checkModelReferences(config, {"chat-default"}).empty()) << "策略是 baseline";

    config.affect.policy = "judge";
    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "affect.judge_model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Warning);
}

// memory.model 由长期记忆与回想共用（回想是否运行看 affect.enabled）：两个都关着才不查
TEST(ModelReferenceCheckTest, MemoryModelCheckedWhenMemoryOrReflectionUsesIt)
{
    SchemaConfig config = baseConfig();
    config.memory.model = "memory-missing";
    config.affect.enabled = false;
    ASSERT_EQ(checkModelReferences(config, {"chat-default"}).size(), 1U);

    config.memory.enabled = false;
    EXPECT_TRUE(checkModelReferences(config, {"chat-default"}).empty());

    config.affect.enabled = true;
    EXPECT_EQ(checkModelReferences(config, {"chat-default"}).size(), 1U);
}

// 空字符串 = 没配置，不算引用
TEST(ModelReferenceCheckTest, EmptyModelNamesAreNotReferences)
{
    SchemaConfig config;
    EXPECT_TRUE(checkModelReferences(config, {"chat-default"}).empty());
    EXPECT_TRUE(checkModelReferences(config, {}).empty());
}

// 注册表里全都有：没有诊断
TEST(ModelReferenceCheckTest, AllReferencesRegisteredProduceNoDiagnostics)
{
    SchemaConfig config = baseConfig();
    config.memory.model = "memory-model";
    config.affect.enabled = true;
    config.affect.policy = "judge";
    config.affect.judgeModel = "judge-model";
    config.models.worker.model = "worker-model";
    config.models.vision.model = "vision-model";
    config.models.drawing.model = "drawing-model";

    EXPECT_TRUE(checkModelReferences(config,
                                     {"chat-default", "memory-model", "judge-model",
                                      "worker-model", "vision-model", "drawing-model"})
                    .empty());
}

// 显式填了 endpoint 的直连旧形态不查注册表，模型名不在表里也不报
TEST(ModelReferenceCheckTest, DirectEndpointFormsAreNotRegistryReferences)
{
    SchemaConfig config = baseConfig();
    config.models.worker.model = "direct-worker";
    config.models.worker.endpoint = "https://worker.example.test/v1";
    config.models.vision.model = "direct-vision";
    config.models.vision.endpoint = "https://vision.example.test/v1";
    config.models.drawing.model = "direct-drawing";
    config.models.drawing.endpoint = "https://drawing.example.test/v1";

    EXPECT_TRUE(checkModelReferences(config, {"chat-default"}).empty());
}

// 视觉/生图的注册表形态（只填 model）缺模型：没有回退，Error
TEST(ModelReferenceCheckTest, MissingVisionAndDrawingReferencesAreErrors)
{
    SchemaConfig config = baseConfig();
    config.models.vision.model = "vision-missing";
    config.models.drawing.model = "drawing-missing";

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"});
    ASSERT_EQ(diagnostics.size(), 2U);
    for (const char *path : {"models.vision.model", "models.drawing.model"})
    {
        const ConfigDiagnostic *diagnostic = findByPath(diagnostics, path);
        ASSERT_NE(diagnostic, nullptr) << path;
        EXPECT_EQ(diagnostic->severity, ConfigSeverity::Error) << path;
    }
}

// 保存注册表：保存前还在表里的硬引用被本次保存删掉 → Error（本次弄坏的），
// 视觉的注册表形态同样算
TEST(ModelReferenceCheckTest, SaveRegistryRemovingReferencedModelIsAnError)
{
    SchemaConfig config = baseConfig();
    config.models.vision.model = "vision-model";
    const std::vector<std::string> previous = {"chat-default", "vision-model"};

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"}, {nullptr, &previous});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "models.vision.model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Error);
    EXPECT_NE(diagnostics[0].message.find("本次保存把它删掉了"), std::string::npos);
}

// 保存注册表：保存前就已失效的硬引用不是本次弄坏的 → 降为 Warning，旧的故障不挡住修复
TEST(ModelReferenceCheckTest, SaveRegistryKeepingAlreadyBrokenReferenceWarns)
{
    SchemaConfig config = baseConfig();
    const std::vector<std::string> previous = {"other-model"};
    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"fresh-model"}, {nullptr, &previous});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "chat.default_model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Warning);
    EXPECT_NE(diagnostics[0].message.find("本次保存前就已失效"), std::string::npos);
    EXPECT_NE(diagnostics[0].message.find("chat-default"), std::string::npos);
}

// 保存注册表：保存前注册表是空的（首次部署），硬引用缺模型同样只告警
TEST(ModelReferenceCheckTest, SaveRegistryOnEmptyPreviousRegistryWarns)
{
    SchemaConfig config = baseConfig();
    const std::vector<std::string> previous;
    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {}, {nullptr, &previous});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Warning);
}

// 保存配置：硬引用原本就失效、这次没动它 → Warning，不挡住改温度这类无关保存
TEST(ModelReferenceCheckTest, SaveConfigUnchangedBrokenReferenceWarns)
{
    SchemaConfig previous = baseConfig();
    previous.models.vision.model = "old-vision";
    SchemaConfig config = previous;
    config.chat.temperature = 0.5; // 改的是无关项

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"}, {&previous, nullptr});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "models.vision.model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Warning);
    EXPECT_NE(diagnostics[0].message.find("本次保存前就已失效"), std::string::npos);
}

// 保存配置：把硬引用改成未注册的名字（含从空到有）→ Error
TEST(ModelReferenceCheckTest, SaveConfigChangingReferenceToUnregisteredIsAnError)
{
    SchemaConfig previous = baseConfig();
    previous.models.vision.model.clear(); // 旧值空 = 没配置
    SchemaConfig config = previous;
    config.chat.defaultModel = "new-missing";
    config.memory.model = "new-missing";
    config.models.vision.model = "vision-missing";

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"}, {&previous, nullptr});
    ASSERT_EQ(diagnostics.size(), 2U);

    const ConfigDiagnostic *defaultModel = findByPath(diagnostics, "chat.default_model");
    ASSERT_NE(defaultModel, nullptr);
    EXPECT_EQ(defaultModel->severity, ConfigSeverity::Error);
    EXPECT_NE(defaultModel->message.find("本次保存改动了它"), std::string::npos);

    const ConfigDiagnostic *vision = findByPath(diagnostics, "models.vision.model");
    ASSERT_NE(vision, nullptr);
    EXPECT_EQ(vision->severity, ConfigSeverity::Error) << "从空到有同样算本次改动";
}

// 保存配置：把失效的硬引用改成注册表里的模型 → 修好了，不再报
TEST(ModelReferenceCheckTest, SaveConfigFixingBrokenReferenceProducesNoDiagnostics)
{
    SchemaConfig previous = baseConfig();
    previous.chat.defaultModel = "broken";
    previous.memory.model = "broken";
    SchemaConfig config = previous;
    config.chat.defaultModel = "chat-default";
    config.memory.model = "chat-default";

    EXPECT_TRUE(
        checkModelReferences(config, {"chat-default"}, {&previous, nullptr}).empty());
}

// 保存配置：把视觉从直连形态（填了 endpoint）改成注册表形态、而这个名字没注册，
// 同样是本次改动造成的失效 → Error（不能因为模型名没变就当“原本就失效”放过）
TEST(ModelReferenceCheckTest, SaveConfigSwitchingDirectVisionToBrokenRegistryFormIsAnError)
{
    SchemaConfig previous = baseConfig();
    previous.models.vision.model = "vision-model";
    previous.models.vision.endpoint = "https://vision.example.test/v1";
    previous.models.vision.apiStandard = "OpenAI";

    SchemaConfig config = previous;
    config.models.vision.endpoint.clear();
    config.models.vision.apiStandard.clear();

    const std::vector<ConfigDiagnostic> diagnostics =
        checkModelReferences(config, {"chat-default"}, {&previous, nullptr});
    ASSERT_EQ(diagnostics.size(), 1U);
    EXPECT_EQ(diagnostics[0].path, "models.vision.model");
    EXPECT_EQ(diagnostics[0].severity, ConfigSeverity::Error);
}
