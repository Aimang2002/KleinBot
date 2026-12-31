#ifndef CONFIG_DIAGNOSTIC_H
#define CONFIG_DIAGNOSTIC_H

#include <string>

enum class ConfigSeverity
{
    Info,
    Warning,
    FeatureDisabled,
    Error,
    Fatal
};

enum class ConfigErrorCategory
{
    Source,
    Syntax,
    Version,
    Missing,
    Type,
    Range,
    Unknown,
    Security,
    Dependency
};

struct ConfigDiagnostic
{
    ConfigSeverity severity = ConfigSeverity::Info;
    ConfigErrorCategory category = ConfigErrorCategory::Source;
    std::string path;
    std::string message;
    // 由 Configuration/ModelReferenceCheck 产出的“配置引用的模型不在注册表”诊断：
    // 面板据此把它从其它同 category 的诊断里挑出来，保存成功时也显示
    bool modelReference = false;
};

std::string configSeverityName(ConfigSeverity severity);
std::string configErrorCategoryName(ConfigErrorCategory category);

#endif
