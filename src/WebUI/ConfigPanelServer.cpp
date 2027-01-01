#include "ConfigPanelServer.h"
#include "ModelCatalog.h"
#include "../Action/ChatUsage.h"
#include "../Affect/LearningReport.h"
#include "../Bootstrap/ConfigRules.h"
#include "../Configuration/ConfigLoader.h"
#include "../Configuration/ConfigWriter.h"
#include "../Configuration/ModelReferenceCheck.h"
#include "../Log/Log.h"
#include "../Log/LogText.h"
#include "../ModelRegistry/ModelRegistry.h"
#include "../Network/BearerAuth.h"
#include "../Network/OneBotApiChannel.h"
#include "../Network/TransportConfig.h"
#include "../Perception/GroupListService.h"
#include "../Persistence/ModelUsageStore.h"
#include "../UserSession/DefaultPersona.h"
#include "../Version/VersionInfo.h"
#include "../utils/Encoding.h"
#include "../utils/JsonRead.h"
#include "../utils/LocalDate.h"
#include "../utils/StepGuard.h"
#include "../../Library/httplib/httplib.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace
{
using json = nlohmann::json;

// 面板页面路径：相对进程工作目录，与 HelpCommand 读 help.txt 同一约定
const char *const kPanelPagePath = "panel.html";

// category 一并下发：面板据此把模型引用提示（dependency）从其它写回告警里挑出来
// 在成功保存时也显示出来（见 panel.html 的 modelReferenceNotices）
json diagnosticsToArray(const std::vector<ConfigDiagnostic> &diagnostics)
{
    json array = json::array();
    for (const ConfigDiagnostic &diagnostic : diagnostics)
    {
        array.push_back({{"severity", configSeverityName(diagnostic.severity)},
                         {"category", configErrorCategoryName(diagnostic.category)},
                         {"modelReference", diagnostic.modelReference},
                         {"path", diagnostic.path},
                         {"message", diagnostic.message}});
    }
    return array;
}

json diffToArray(const ConfigDiff &diff)
{
    json array = json::array();
    for (const ConfigChange &change : diff.changes())
        array.push_back({{"path", change.path},
                         {"impact", configChangeImpactName(change.impact)}});
    return array;
}

bool readJsonFile(const std::string &path, json &document,
                  std::vector<ConfigDiagnostic> &diagnostics)
{
    std::ifstream input(path);
    if (!input.is_open())
        return false;
    std::ostringstream buffer;
    buffer << input.rdbuf();
    try
    {
        document = json::parse(buffer.str());
    }
    catch (const std::exception &error)
    {
        diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Syntax,
                               path, "文件不是有效 JSON：" + log_text::reasonOf(error)});
        return false;
    }
    return true;
}

// 模型注册表结构校验：ModelRegistry 加载是宽容的，这里在写回前把问题挡下来
std::vector<ConfigDiagnostic> validateModelRegistry(const json &document)
{
    std::vector<ConfigDiagnostic> diagnostics;
    if (!document.is_object() || !document.contains("Models") || !document["Models"].is_array())
    {
        diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Missing,
                               "Models", "注册表必须是对象且包含 Models 数组"});
        return diagnostics;
    }

    std::set<std::string> seenNames;
    const json &models = document["Models"];
    for (std::size_t index = 0; index < models.size(); ++index)
    {
        const std::string base = "Models[" + std::to_string(index) + "]";
        const json &provider = models[index];
        if (!provider.is_object())
        {
            diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Type,
                                   base, "供应商必须是对象"});
            continue;
        }

        const json *names = provider.contains("ModelName") ? &provider["ModelName"] : nullptr;
        std::set<std::string> providerNames;
        if (names == nullptr || !names->is_array() || names->empty())
        {
            diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Missing,
                                   base + ".ModelName", "缺少模型名称列表（至少一个）"});
        }
        else
        {
            for (const json &name : *names)
            {
                if (!name.is_string() || name.get<std::string>().empty())
                {
                    diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Type,
                                           base + ".ModelName", "模型名称必须是非空字符串"});
                    continue;
                }
                const std::string modelName = name.get<std::string>();
                if (seenNames.count(modelName) != 0)
                    diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Dependency,
                                           base + ".ModelName",
                                           "模型名称重复：" + modelName});
                seenNames.insert(modelName);
                providerNames.insert(modelName);
            }
        }

        if (!provider.contains("api_endpoint") || !provider["api_endpoint"].is_string() ||
            provider["api_endpoint"].get<std::string>().empty())
        {
            diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Missing,
                                   base + ".api_endpoint", "缺少 API 端点"});
        }

        const std::string standard = provider.value("APIStandard", "");
        if (standard != "OpenAI" && standard != "Anthropic")
        {
            diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Dependency,
                                   base + ".APIStandard", "API 标准必须是 OpenAI 或 Anthropic"});
        }

        const json &apiKey = provider.contains("api_key") ? provider["api_key"] : json();
        const bool emptyKey = apiKey.is_string() && apiKey.get<std::string>().empty();
        if (emptyKey)
        {
            diagnostics.push_back({ConfigSeverity::Warning, ConfigErrorCategory::Security,
                                   base + ".api_key", "该供应商尚未配置 API Key，调用会失败"});
        }

        // Capabilities.vision 双形态：布尔（旧版整组开关）或字符串数组（按模型名单）；
        // 名单出现 ModelName 之外的名称提示疑似拼写错误
        const json *capabilities = nullptr;
        if (provider.contains("Capabilities") && provider["Capabilities"].is_object())
            capabilities = &provider["Capabilities"];
        else if (provider.contains("capabilities") && provider["capabilities"].is_object())
            capabilities = &provider["capabilities"];
        if (capabilities != nullptr && capabilities->contains("vision"))
        {
            const json &vision = (*capabilities)["vision"];
            if (vision.is_array())
            {
                std::set<std::string> listed;
                for (const json &entry : vision)
                {
                    if (!entry.is_string() || entry.get<std::string>().empty())
                    {
                        diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Type,
                                               base + ".Capabilities.vision",
                                               "vision 名单必须是非空字符串"});
                        continue;
                    }
                    listed.insert(entry.get<std::string>());
                }
                for (const std::string &name : listed)
                {
                    if (providerNames.count(name) == 0)
                        diagnostics.push_back({ConfigSeverity::Warning,
                                               ConfigErrorCategory::Dependency,
                                               base + ".Capabilities.vision",
                                               "vision 名单中的模型不在 ModelName 中：" + name});
                }
            }
            else if (!vision.is_boolean())
            {
                diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Type,
                                       base + ".Capabilities.vision",
                                       "vision 必须是布尔或字符串数组"});
            }
        }
    }
    return diagnostics;
}

bool hasModelReferenceErrors(const std::vector<ConfigDiagnostic> &diagnostics)
{
    return std::any_of(diagnostics.begin(), diagnostics.end(),
                       [](const ConfigDiagnostic &diagnostic)
                       {
                           return diagnostic.severity == ConfigSeverity::Error ||
                                  diagnostic.severity == ConfigSeverity::Fatal;
                       });
}

// 保存成功时返回给面板的模型引用提示也进一份日志：面板里是 toast，关掉就没了；
// 排障要看“保存后配置还引用着哪些没注册的模型”。一次保存一条，级别口径与启动检查一致
// （有 Error/Fatal 记 ERROR，否则 WARNING）
void logModelReferenceDiagnostics(const char *where,
                                  const std::vector<ConfigDiagnostic> &diagnostics)
{
    if (diagnostics.empty())
        return;
    bool hasError = false;
    std::string text;
    for (const ConfigDiagnostic &diagnostic : diagnostics)
    {
        if (!text.empty())
            text += "；";
        text += diagnostic.path + " - " + diagnostic.message;
        hasError = hasError || diagnostic.severity == ConfigSeverity::Error ||
                   diagnostic.severity == ConfigSeverity::Fatal;
    }
    if (hasError)
        LOG_ERROR(std::string(where) + "：" + text);
    else
        LOG_WARNING(std::string(where) + "：" + text);
}

// 兜底清理：current 缺失导致哨兵残留时替换为空值并给出警告
void sanitizeSentinels(json &document, std::vector<ConfigDiagnostic> &warnings)
{
    if (document.is_string() && document.get<std::string>() == kConfigMaskedSentinel)
    {
        document = "";
        warnings.push_back({ConfigSeverity::Warning, ConfigErrorCategory::Security,
                            "$", "密钥值未能从原文件恢复，已置空，请重新填写"});
        return;
    }
    if (document.is_object())
    {
        for (auto &entry : document.items())
            sanitizeSentinels(entry.value(), warnings);
    }
    else if (document.is_array())
    {
        for (json &item : document)
            sanitizeSentinels(item, warnings);
    }
}

std::string errorBody(const std::vector<ConfigDiagnostic> &diagnostics)
{
    return json({{"diagnostics", diagnosticsToArray(diagnostics)}}).dump();
}

bool sleepWhileRunning(const std::atomic<bool> &running, std::chrono::milliseconds duration)
{
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (running.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return running.load();
}

// 看门狗：running 置假后调 stop() 让阻塞中的 listen 返回。
// 停下与 join 放在析构里：监听中途抛异常也走得到，否则析构一个还没 join 的线程会让整个进程退出
class StopWatchdog
{
public:
    StopWatchdog(httplib::Server &server, const std::atomic<bool> &running)
        : server(server), thread([this, &running] {
              while (active.load() && running.load())
                  std::this_thread::sleep_for(std::chrono::milliseconds(200));
              if (!running.load())
                  this->server.stop();
          })
    {
    }
    ~StopWatchdog()
    {
        active.store(false);
        server.stop();
        thread.join();
    }
    StopWatchdog(const StopWatchdog &) = delete;
    StopWatchdog &operator=(const StopWatchdog &) = delete;

private:
    httplib::Server &server;
    std::atomic<bool> active{true};
    std::thread thread; // 用到上面两样，要最后构造
};

// 启动一次，监听到停止或中断为止
void serveOnce(const ConfigPanelServer::ServerFactory &makeServer, const std::string &bind, int port,
               const std::atomic<bool> &running)
{
    const std::string endpoint = bind + ":" + std::to_string(port);
    const std::unique_ptr<httplib::Server> server = makeServer();
    const StopWatchdog watchdog(*server, running);

    // “已启动”必须晚于 bind：旧顺序先打印成功再 listen，端口被占用时
    // 日志会自相矛盾（面板显示已启动，实际根本没有监听成功）
    if (!server->bind_to_port(bind, port))
    {
        if (running.load())
            LOG_ERROR("Web 配置面板监听失败（" + endpoint + "）：地址已被占用或无权绑定，10 秒后重试");
        return;
    }
    LOG_INFO("Web 配置面板已启动：http://" + endpoint + "/（访问令牌来自 webui.access_token）");
    server->listen_after_bind();
    if (running.load())
        LOG_ERROR("配置面板监听中断（" + endpoint + "），10 秒后重试");
}

// 供应商外呼接口共用的密钥解析：请求显式携带明文优先；
// 掩码哨兵/缺省时按 index 回退注册表中已保存的密钥
std::string resolveProviderApiKey(const json &body)
{
    std::string apiKey;
    if (body.contains("api_key") && body["api_key"].is_string())
        apiKey = body["api_key"].get<std::string>();
    if (!apiKey.empty() && apiKey != kConfigMaskedSentinel)
        return apiKey;

    const long index = body.contains("index") && body["index"].is_number_integer()
                           ? body["index"].get<long>()
                           : -1;
    if (index < 0)
        return {};
    const std::string registryPath = kModelRegistryPath;
    json registry;
    std::vector<ConfigDiagnostic> diagnostics;
    if (!readJsonFile(registryPath, registry, diagnostics) ||
        !registry.contains("Models") || !registry["Models"].is_array() ||
        index >= static_cast<long>(registry["Models"].size()))
        return {};
    const json &provider = registry["Models"][static_cast<std::size_t>(index)];
    if (provider.contains("api_key") && provider["api_key"].is_string())
        return provider["api_key"].get<std::string>();
    return {};
}
}

namespace
{
// 进程存活基准：静态初始化（进程加载）时刻，供基础信息页的运行时长展示；
// 与真实 main() 起点的误差在毫秒级，可忽略
const std::chrono::steady_clock::time_point kProcessStart = std::chrono::steady_clock::now();

// 协议端登录信息查询：get_login_info（QQ 号与昵称）+ get_stranger_info 自查
// （签名，实现端扩展字段，拿不到就省略）。任何失败都降级为 connected=false，
// 不抛异常、不阻塞超过约 2×timeout
json queryBotInfo(OneBotApiChannel *apiChannel)
{
    json info = {{"connected", false}};
    if (apiChannel == nullptr)
        return info;

    const OneBotApiResult login = apiChannel->call("get_login_info", json::object(),
                                                   std::chrono::milliseconds(3000));
    if (login.retcode != 0 || !login.data.is_object())
        return info;

    info["connected"] = true;
    info["user_id"] = json_read::valueOr(login.data, "user_id", 0ULL);
    info["nickname"] = json_read::valueOr(login.data, "nickname", "");

    const long long selfId = json_read::valueOr(login.data, "user_id", 0LL);
    if (selfId != 0)
    {
        const OneBotApiResult stranger = apiChannel->call(
            "get_stranger_info", json({{"user_id", selfId}}),
            std::chrono::milliseconds(3000));
        if (stranger.retcode == 0 && stranger.data.is_object() &&
            stranger.data.contains("signature") &&
            stranger.data["signature"].is_string())
        {
            const std::string signature = stranger.data["signature"].get<std::string>();
            if (!signature.empty())
                info["signature"] = signature;
        }
    }
    return info;
}

json buildBotInfoResponse(const ConfigSnapshotStore &store, OneBotApiChannel *apiChannel)
{
    const auto uptime = std::chrono::steady_clock::now() - kProcessStart;
    const RuntimeSettings &settings = store.current()->runtime;

    json response = {
        {"version", VersionInfo::versionString()},
        {"git_hash", VersionInfo::gitHash()},
        {"build_type", VersionInfo::buildType()},
        {"uptime_seconds",
         std::chrono::duration_cast<std::chrono::seconds>(uptime).count()},
        {"transport", transportModeName(settings.transport.mode)},
        {"connected", false}
    };
    const json botInfo = queryBotInfo(apiChannel);
    response["connected"] = json_read::valueOr(botInfo, "connected", false);
    if (botInfo.contains("user_id"))
        response["user_id"] = botInfo["user_id"];
    if (botInfo.contains("nickname"))
        response["nickname"] = botInfo["nickname"];
    if (botInfo.contains("signature"))
        response["signature"] = botInfo["signature"];
    return response;
}
}

namespace
{
constexpr int kDefaultDays = 7;
constexpr int kMaxDays = 365;

// 1 到 max 的十进制整数；写得不对没有值
std::optional<std::int64_t> wholeNumber(const std::string &text, std::int64_t max)
{
    const std::size_t maxDigits = std::to_string(max).size();
    if (text.empty() || text.size() > maxDigits || text.find_first_not_of("0123456789") != std::string::npos)
        return std::nullopt;
    const std::int64_t number = std::stoll(text);
    if (number < 1 || number > max)
        return std::nullopt;
    return number;
}

void replyError(httplib::Response &response, int status, const std::string &message)
{
    response.status = status;
    response.set_content(json({{"error", message}}).dump(), "application/json");
}

// 看最近几天：没写用默认值；写得不对没有值，并已经回了 400
std::optional<int> requestedDays(const httplib::Request &request, httplib::Response &response)
{
    if (!request.has_param("days"))
        return kDefaultDays;
    const std::optional<std::int64_t> days = wholeNumber(request.get_param_value("days"), kMaxDays);
    if (!days)
    {
        replyError(response, 400, "days 必须是 1 到 " + std::to_string(kMaxDays) + " 的整数");
        return std::nullopt;
    }
    return static_cast<int>(*days);
}

json usageTokens(const ModelUsageTotal &total)
{
    return {{"input_tokens", total.input_tokens}, {"cached_input_tokens", total.cached_input_tokens}};
}

std::map<std::string, ModelUsageTotal> usageByDate(const std::vector<ModelUsageTotal> &totals)
{
    std::map<std::string, ModelUsageTotal> byDate;
    for (const ModelUsageTotal &total : totals)
        byDate[total.name] = total;
    return byDate;
}

json learningBody(const affect::LearningSummary &summary)
{
    if (!summary.recorded)
        return {{"recorded", false}};
    using affect::LearningSummary;
    json days = json::array();
    for (const affect::LearningDay &day : summary.days)
        days.push_back({{"date", day.date}, {"added", day.added}, {"rewritten", day.rewritten}, {"dropped", day.dropped}});
    json practices = json::array();
    for (const affect::LearnedPractice &practice : summary.practices)
        practices.push_back({{"id", practice.id},
                             {"text", practice.text},
                             {"held", practice.held},
                             {"failed", practice.failed},
                             {"used", practice.used},
                             {"learned_on", practice.learnedOn},
                             {"taught", practice.taught}});
    return {{"recorded", true},
            {"learned", {{"days", LearningSummary::kLearnedDays}, {"count", summary.learnedLately}}},
            {"checks",
             {{"days", LearningSummary::kCheckedDays}, {"held", summary.heldLately}, {"failed", summary.failedLately}}},
            {"used", {{"days", LearningSummary::kUsedDays}, {"count", summary.usedLately()}}},
            {"first_date", summary.days.front().date},
            {"last_date", summary.days.back().date},
            {"days", days},
            {"practices", practices}};
}

// 正文是很早以前存下的，万一有坏字节也照样回得出来
std::string textOf(const json &body)
{
    return body.dump(-1, ' ', false, json::error_handler_t::replace);
}

const char *const kLearningUnreadable = "学习记录读不出来，原因见日志";
}

std::unique_ptr<httplib::Server> ConfigPanelServer::buildServer(const WebUiSettings &settings,
                                                                const std::string &configPath,
                                                                const ConfigSnapshotStore &store,
                                                                ConfigReloader &reloader,
                                                                ModelRegistry &models,
                                                                DefaultPersona &defaultPersona,
                                                                GroupListService *groups,
                                                                OneBotApiChannel *apiChannel,
                                                                ModelUsageStore *usage,
                                                                const affect::LearningReport *learning)
{
    auto server = std::make_unique<httplib::Server>();
    const std::shared_ptr<ConfigWriter> writer = std::make_shared<ConfigWriter>();
    // 保存注册表与保存配置共用一把锁：两边都是“检查引用 → 写盘 → 热重载/重载”，
    // 各挡各的锁时两个页面同时保存会互相漏检——例如配置刚改成新模型、注册表同时被删，
    // 两边都读到对方的旧状态，两个检查都放行，落盘后配置引用着一个不存在的模型。
    // 锁只包保存路径（GET 不参与）。用 shared_ptr 按值捕获：锁的生命周期跟 handler
    // 走，不会出现 server 析构时还在用已销毁的栈上 mutex
    const std::shared_ptr<std::mutex> saveMutex = std::make_shared<std::mutex>();

    server->set_payload_max_length(1024 * 1024);

    server->set_pre_routing_handler(
        [accessToken = settings.accessToken](const httplib::Request &request, httplib::Response &response) {
            // /api/* 统一 Bearer 鉴权；页面本身不含任何数据，可匿名获取
            if (request.path.rfind("/api/", 0) != 0)
                return httplib::Server::HandlerResponse::Unhandled;
            if (!BearerAuth::isAuthorized(request.get_header_value("Authorization"), accessToken))
            {
                response.status = 401;
                response.set_header("WWW-Authenticate", "Bearer");
                response.set_content(R"({"error":"unauthorized"})", "application/json");
                return httplib::Server::HandlerResponse::Handled;
            }
            return httplib::Server::HandlerResponse::Unhandled;
        });

    server->Get("/", [](const httplib::Request &, httplib::Response &response) {
        // 页面是工作目录下的运行时资源（构建时自动同步到可执行文件旁），按请求现读，
        // 改动刷新浏览器即可生效；no-store 避免调试时端着旧缓存
        std::ifstream input(kPanelPagePath);
        if (!input.is_open())
        {
            LOG_ERROR(std::string("面板页面文件缺失：") + kPanelPagePath +
                      "（应与可执行文件同目录，构建时自动同步）");
            response.status = 500;
            response.set_content("面板页面文件缺失：panel.html 应位于工作目录下，正常构建时会自动同步到可执行文件旁。",
                                 "text/plain; charset=utf-8");
            return;
        }
        std::ostringstream buffer;
        buffer << input.rdbuf();
        response.set_header("Cache-Control", "no-store");
        response.set_content(buffer.str(), "text/html; charset=utf-8");
    });

    server->Get("/api/config", [configPath](const httplib::Request &, httplib::Response &response) {
        json document;
        std::vector<ConfigDiagnostic> diagnostics;
        if (!readJsonFile(configPath, document, diagnostics))
        {
            if (diagnostics.empty())
                diagnostics.push_back({ConfigSeverity::Error, ConfigErrorCategory::Source,
                                      configPath, "配置文件无法打开"});
            response.status = 500;
            response.set_content(errorBody(diagnostics), "application/json");
            return;
        }
        response.set_content(maskSecrets(document).dump(), "application/json");
    });

    server->Post("/api/config", [configPath, &store, &reloader, &models, writer, groups,
                                 saveMutex](const httplib::Request &request,
                                            httplib::Response &response) {
        json candidate;
        try
        {
            candidate = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(errorBody({{ConfigSeverity::Error, ConfigErrorCategory::Syntax,
                                             "$", "请求体不是有效 JSON：" + log_text::reasonOf(error)}}),
                                 "application/json");
            return;
        }

        // 与保存注册表共用一把锁：检查、写盘、重载整段串行，避免两个页面同时保存时互相漏检
        std::lock_guard<std::mutex> saveLock(*saveMutex);

        // 配置里的模型名引用对照当前注册表（进程内活动副本，热重载后即为最新）：
        // 只有本次保存改动了的硬引用、且新值不在注册表里才 422；值没变、原本就失效的
        // 降为 warning（旧的失效引用不该挡住改温度这类无关保存）。软引用只带回提示。
        // 注册表一个模型都没有（首次部署还没建表）时没有可对照的名字，只提示、不拒绝，
        // 免得卡住首次保存。候选按 ConfigWriter 写盘时的同一份合并配置解析；候选本身
        // 校验不过时跳过这里，交给 writer 按原有路径返回诊断。
        // 修复路径：把默认模型换成一个新模型，要先到「模型供应商」页把它加进注册表
        // 保存（保存注册表只拦本次弄坏的引用，旧的失效引用不挡），再回这里改配置；
        // 反过来先改配置会被这条检查拒绝
        std::vector<ConfigDiagnostic> referenceDiagnostics;
        {
            json current;
            std::vector<ConfigDiagnostic> currentDiagnostics;
            if (readJsonFile(configPath, current, currentDiagnostics))
            {
                const json merged = restoreMaskedSecrets(candidate, current);
                const ConfigLoadResult referenceConfig = ConfigLoader().loadDocument(merged);
                // 候选会被 ConfigWriter 拒绝（Error/Fatal，或加载器会丢弃/替换的 Type 值）时
                // 跳过引用检查，交还 writer 按原有路径返回诊断——那才是部署者要改的地方
                const bool writerRejects = std::any_of(
                    referenceConfig.diagnostics.begin(), referenceConfig.diagnostics.end(),
                    [](const ConfigDiagnostic &diagnostic)
                    {
                        return diagnostic.severity == ConfigSeverity::Error ||
                               diagnostic.severity == ConfigSeverity::Fatal ||
                               diagnostic.category == ConfigErrorCategory::Type;
                    });
                if (referenceConfig.canStart() && referenceConfig.config && !writerRejects)
                {
                    const std::vector<std::string> registeredNames = models.modelNames();
                    // 保存前参照当前生效快照：同一个键的值没变、新值又不在注册表里，
                    // 就是“原本就失效”，不再算本次改坏
                    const std::shared_ptr<const ConfigSnapshot> previousSnapshot = store.current();
                    const SchemaConfig *previousSchema =
                        previousSnapshot != nullptr ? previousSnapshot->schema.get() : nullptr;
                    const ModelReferenceBaseline baseline{previousSchema, nullptr};
                    referenceDiagnostics =
                        checkModelReferences(*referenceConfig.config, registeredNames, baseline);
                    if (registeredNames.empty())
                    {
                        for (ConfigDiagnostic &diagnostic : referenceDiagnostics)
                        {
                            if (diagnostic.severity == ConfigSeverity::Error ||
                                diagnostic.severity == ConfigSeverity::Fatal)
                                diagnostic.severity = ConfigSeverity::Warning;
                        }
                        if (!referenceDiagnostics.empty())
                        {
                            referenceDiagnostics.push_back(
                                {ConfigSeverity::Warning, ConfigErrorCategory::Dependency, "$",
                                 "模型注册表还是空的（首次部署属正常）：以上模型名暂时无法对照，"
                                 "请先在面板「模型供应商」页添加模型", true});
                        }
                    }
                    if (hasModelReferenceErrors(referenceDiagnostics))
                    {
                        response.status = 422;
                        response.set_content(errorBody(referenceDiagnostics), "application/json");
                        return;
                    }
                }
            }
        }

        const ConfigWriter::Result written = writer->write(configPath, candidate);
        if (!written.success)
        {
            response.status = 422;
            response.set_content(errorBody(written.diagnostics), "application/json");
            return;
        }

        // 与 #刷新配置文件 同一个“重载并应用”入口；返回字段与改造前相同
        const ConfigReloadReport report = reloader.reload();
        // 面板只在 toast 里短暂显示这些提示，日志里留一份供排障（口径与启动检查一致）
        logModelReferenceDiagnostics("面板保存配置后仍有模型引用问题", referenceDiagnostics);
        const ConfigReloadResult &reload = report.result;
        std::vector<ConfigDiagnostic> warnings = written.diagnostics;
        warnings.insert(warnings.end(), referenceDiagnostics.begin(),
                        referenceDiagnostics.end());
        const json body = {{"diff", diffToArray(reload.diff)},
                           {"counts", {{"dynamic", reload.diff.count(ConfigChangeImpact::Dynamic)},
                                       {"rebuild", reload.diff.count(ConfigChangeImpact::Rebuild)},
                                       {"restart", reload.diff.count(ConfigChangeImpact::Restart)}}},
                           {"reloadSuccess", reload.success},
                           {"diagnostics", diagnosticsToArray(reload.diagnostics)},
                           {"warnings", diagnosticsToArray(warnings)}};
        response.set_content(body.dump(), "application/json");
    });

    // 每个配置键的生效方式，直接取自产品规则表（与保存后差异里的档位同源）：
    // {"effects": {"chat.temperature": "applies", "bot.id": "restart", ...}}。
    // 面板据此在字段说明末尾写“保存后立即生效”或“需重启生效”，不在页面里另记一份
    server->Get("/api/config/effects", [](const httplib::Request &, httplib::Response &response) {
        json effects = json::object();
        for (const ConfigRule &rule : productConfigRules())
            effects[rule.path] =
                rule.effect.kind() == ConfigEffect::Kind::Applies ? "applies" : "restart";
        response.set_content(json({{"effects", effects}}).dump(), "application/json");
    });

    // 缓存命中率：最近 days 天（默认 7，1–365，含今天）每天私聊、群聊各自的输入与命中。
    // 后台工作的用量不返回；只读按天累加的那张表，没有会话标识
    server->Get("/api/usage", [usage](const httplib::Request &request, httplib::Response &response) {
        const std::optional<int> days = requestedDays(request, response);
        if (!days)
            return;
        const std::time_t now = std::time(nullptr);
        RecentChatUsage recent;
        if (usage != nullptr)
            recent = recentChatUsage(*usage, now, *days);
        // 读不出来不能显示成 0：那看上去像没人和她说过话
        if (!recent.privateChat || !recent.groupChat)
        {
            replyError(response, 503, "用量记录读不出来，原因见日志");
            return;
        }
        auto privateChat = usageByDate(*recent.privateChat);
        auto groupChat = usageByDate(*recent.groupChat);

        json daily = json::array();
        for (int daysAgo = *days - 1; daysAgo >= 0; --daysAgo)
        {
            // 没有记录的日子在这里取到的是全 0 的一份，页面不用自己找缺了哪天
            const std::string date = localDateBefore(now, daysAgo);
            daily.push_back({{"date", date},
                             {"private", usageTokens(privateChat[date])},
                             {"group", usageTokens(groupChat[date])}});
        }
        const json body = {{"first_date", recent.firstDate}, {"last_date", recent.lastDate}, {"days", daily}};
        response.set_content(body.dump(), "application/json");
    });

    // 她学得怎么样：几个合计、最近 days 天每天的变化、在用的做法。口径见 Affect/LearningReport.h
    server->Get("/api/learning", [learning](const httplib::Request &request, httplib::Response &response) {
        const std::optional<int> days = requestedDays(request, response);
        if (!days)
            return;
        std::optional<affect::LearningSummary> summary;
        if (learning != nullptr)
            summary = learning->summary(std::time(nullptr), *days);
        if (!summary)
            replyError(response, 503, kLearningUnreadable);
        else
            response.set_content(textOf(learningBody(*summary)), "application/json");
    });

    // 一条做法的每次变化，新的在前。依据与运行号不返回
    server->Get("/api/learning/changes", [learning](const httplib::Request &request, httplib::Response &response) {
        const std::optional<std::int64_t> id =
            wholeNumber(request.get_param_value("id"), std::numeric_limits<std::int32_t>::max());
        if (!id)
        {
            replyError(response, 400, "id 必须是做法的编号");
            return;
        }
        std::optional<std::vector<affect::PracticeChange>> changes;
        if (learning != nullptr)
            changes = learning->changesOf(*id);
        if (!changes)
        {
            replyError(response, 503, kLearningUnreadable);
            return;
        }
        if (changes->empty())
        {
            replyError(response, 404, "没有这条做法");
            return;
        }
        json list = json::array();
        for (const affect::PracticeChange &change : *changes)
            list.push_back({{"date", change.date}, {"change", change.change}, {"origin", change.origin}, {"text", change.text}});
        response.set_content(textOf({{"changes", list}}), "application/json");
    });

    // 默认人格：没自己设过人格的人用的那份。没有文件时 text 是内置的那一句，source 如实写 builtin
    server->Get("/api/persona", [&defaultPersona](const httplib::Request &, httplib::Response &response) {
        const DefaultPersona::Current current = defaultPersona.read();
        response.set_content(json({{"text", current.text},
                                   {"source", current.builtIn ? "builtin" : "file"},
                                   {"path", defaultPersona.path()},
                                   {"max_bytes", DefaultPersona::kMaxBytes}})
                                 .dump(),
                             "application/json");
    });

    // 保存后下一次请求就用新的；不清聊天记录，也不动任何人自己设的人格
    server->Post("/api/persona", [&defaultPersona](const httplib::Request &request, httplib::Response &response) {
        const auto reject = [&response](int status, const std::string &message) {
            response.status = status;
            response.set_content(json({{"error", message}}).dump(), "application/json");
        };
        // 先于 JSON 解析检查：解析器遇到坏字节只会说 JSON 无效，看不出是编码的问题
        if (!utils::isValidUtf8(request.body))
        {
            reject(400, "人格文本不是合法的 UTF-8，没有保存。");
            return;
        }
        json body;
        try
        {
            body = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            reject(400, "请求体不是有效 JSON：" + log_text::reasonOf(error));
            return;
        }
        if (!body.is_object() || !body.contains("text") || !body["text"].is_string())
        {
            reject(400, "缺少字符串字段 text（人格文本），没有保存。");
            return;
        }
        const DefaultPersona::SaveResult saved = defaultPersona.save(body["text"].get<std::string>());
        if (saved.status != DefaultPersona::SaveStatus::Saved)
        {
            reject(saved.status == DefaultPersona::SaveStatus::Rejected ? 422 : 500, saved.message);
            return;
        }
        response.set_content(json({{"saved", true}}).dump(), "application/json");
    });

    server->Get("/api/models", [&store](const httplib::Request &, httplib::Response &response) {
        const std::string registryPath = kModelRegistryPath;
        json document;
        std::vector<ConfigDiagnostic> diagnostics;
        if (!readJsonFile(registryPath, document, diagnostics))
        {
            if (!diagnostics.empty())
            {
                // 文件损坏比缺失严重：明确报错而不是当成空注册表
                response.status = 500;
                response.set_content(errorBody(diagnostics), "application/json");
                return;
            }
            const json body = {{"registry_path", registryPath},
                               {"exists", false},
                               {"models", json::object({{"Models", json::array()}})}};
            response.set_content(body.dump(), "application/json");
            return;
        }
        const json body = {{"registry_path", registryPath},
                           {"exists", true},
                           {"models", maskSecrets(document)}};
        response.set_content(body.dump(), "application/json");
    });

    server->Post("/api/models", [configPath, &store, &models, writer,
                                 saveMutex](const httplib::Request &request,
                                            httplib::Response &response) {
        json candidate;
        try
        {
            candidate = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(errorBody({{ConfigSeverity::Error, ConfigErrorCategory::Syntax,
                                             "$", "请求体不是有效 JSON：" + log_text::reasonOf(error)}}),
                                 "application/json");
            return;
        }

        // 与保存配置共用一把锁：检查、写盘、热重载整段串行，避免两个页面同时保存时互相漏检
        std::lock_guard<std::mutex> saveLock(*saveMutex);

        const std::string registryPath = kModelRegistryPath;
        json current = json::object();
        {
            std::vector<ConfigDiagnostic> diagnostics;
            // false + 有诊断 = 文件损坏，必须拒绝；false + 无诊断 = 文件不存在，允许创建
            if (!readJsonFile(registryPath, current, diagnostics) && !diagnostics.empty())
            {
                response.status = 500;
                response.set_content(errorBody(diagnostics), "application/json");
                return;
            }
        }

        // 勾选模型会改动 ModelName，而注册表的密钥身份匹配只认数组字段相等，
        // 会把掩码密钥错失回原条目；前端随请求带回每张卡片的原始下标，优先按位恢复。
        // 不带 originIndexes 的旧页面仍走 restoreMaskedSecrets 的身份匹配兜底
        if (candidate.is_object() && candidate.contains("originIndexes") &&
            candidate["originIndexes"].is_array() && candidate.contains("Models") &&
            candidate["Models"].is_array() &&
            candidate["originIndexes"].size() == candidate["Models"].size())
        {
            const json &currentModels = current.value("Models", json::array());
            for (std::size_t index = 0; index < candidate["Models"].size(); ++index)
            {
                const json &origin = candidate["originIndexes"][index];
                json &model = candidate["Models"][index];
                if (!origin.is_number_integer() || !model.is_object() ||
                    !model.contains("api_key") || !model["api_key"].is_string() ||
                    model["api_key"].get<std::string>() != kConfigMaskedSentinel)
                    continue;
                const long originIndex = origin.get<long>();
                if (originIndex < 0 || originIndex >= static_cast<long>(currentModels.size()) ||
                    !currentModels[static_cast<std::size_t>(originIndex)].is_object())
                    continue;
                const json &originModel =
                    currentModels[static_cast<std::size_t>(originIndex)];
                if (originModel.contains("api_key") && originModel["api_key"].is_string())
                    model["api_key"] = originModel["api_key"];
            }
            candidate.erase("originIndexes");
        }

        json merged = restoreMaskedSecrets(candidate, current);
        std::vector<ConfigDiagnostic> warnings;
        sanitizeSentinels(merged, warnings);

        const std::vector<ConfigDiagnostic> validation = validateModelRegistry(merged);
        const bool hasErrors = std::any_of(validation.begin(), validation.end(),
                                           [](const ConfigDiagnostic &diagnostic) {
                                               return diagnostic.severity == ConfigSeverity::Error ||
                                                      diagnostic.severity == ConfigSeverity::Fatal;
                                           });
        if (hasErrors)
        {
            response.status = 422;
            response.set_content(errorBody(validation), "application/json");
            return;
        }

        // 新表里的模型名对照当前生效的配置快照：配置还在引用、新表却删掉的模型
        // 会让聊天或功能在无提示的情况下失效。只拦“本次保存弄坏的”硬引用——保存前
        // 还在注册表（models.modelNames() 是进程内当前副本，与保存配置那边的对照源一致）、
        // 保存后不在的，才 422 不写盘、不重载；保存前就已失效的硬引用降为 warning
        // 照常保存，软引用同样只是 warning。
        // 修复路径：先保存一份含新模型的注册表（旧的失效引用不会被这里挡住），
        // 再到配置页把 chat.default_model 改成新模型；反过来先改配置会被下面的
        // 保存配置检查拒绝（新模型还没进注册表）
        // 名字规则与 ModelRegistry::reload 共用 registryModelNames（避免两处各写一遍）
        const std::vector<std::string> registeredBeforeSave = models.modelNames();
        const ModelReferenceBaseline baseline{nullptr, &registeredBeforeSave};
        const std::vector<ConfigDiagnostic> referenceDiagnostics =
            checkModelReferences(*store.current()->schema, registryModelNames(merged), baseline);
        if (hasModelReferenceErrors(referenceDiagnostics))
        {
            response.status = 422;
            response.set_content(errorBody(referenceDiagnostics), "application/json");
            return;
        }

        std::vector<ConfigDiagnostic> writeDiagnostics;
        if (!writeJsonAtomically(registryPath, merged, writeDiagnostics))
        {
            response.status = 500;
            response.set_content(errorBody(writeDiagnostics), "application/json");
            return;
        }

        // 注册表写盘成功后立即热重载进程内副本：聊天/命令线程即刻可见新模型，
        // 无需重启；重载失败（理论上仅权限竞态）保留旧表，如实回报前端
        const bool hotReloaded = models.reload();
        // 面板只在 toast 里短暂显示这些提示，日志里留一份供排障（口径与启动检查一致）
        logModelReferenceDiagnostics("面板保存模型注册表后仍有模型引用问题",
                                     referenceDiagnostics);

        for (const ConfigDiagnostic &diagnostic : validation)
            warnings.push_back(diagnostic);
        warnings.insert(warnings.end(), referenceDiagnostics.begin(),
                        referenceDiagnostics.end());
        const json body = {{"hotReloaded", hotReloaded},
                           {"warnings", diagnosticsToArray(warnings)}};
        response.set_content(body.dump(), "application/json");
    });

    // 面板代为调用供应商的标准模型列表接口，浏览器直连会被 CORS 挡住；
    // 密钥明文可由请求携带（未保存的新供应商），掩码/缺省时回退注册表中已存的密钥
    server->Post("/api/models/available", [](const httplib::Request &request,
                                             httplib::Response &response) {
        json body;
        try
        {
            body = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(json({{"error", "请求体不是有效 JSON：" + log_text::reasonOf(error)}})
                                     .dump(),
                                 "application/json");
            return;
        }
        if (!body.is_object())
        {
            response.status = 400;
            response.set_content(json({{"error", "请求体必须是对象"}}).dump(),
                                 "application/json");
            return;
        }

        const std::string endpoint = body.value("api_endpoint", std::string());
        const std::string standard = body.value("APIStandard", std::string());
        const auto reject = [&response](int status, const std::string &message) {
            response.status = status;
            response.set_content(json({{"error", message}}).dump(), "application/json");
        };
        if (endpoint.empty())
        {
            reject(422, "请先填写 API 端点");
            return;
        }
        if (standard != "OpenAI" && standard != "Anthropic")
        {
            reject(422, "API 标准必须是 OpenAI 或 Anthropic");
            return;
        }

        std::string apiKey = resolveProviderApiKey(body);
        if (apiKey.empty())
        {
            reject(422, "该供应商尚未配置 API Key，无法拉取模型列表");
            return;
        }

        const std::optional<std::string> modelsUrl = ModelCatalog::deriveModelsUrl(endpoint);
        if (!modelsUrl)
        {
            reject(422, "无法推导模型列表地址：端点应以 /chat/completions 或 /messages 结尾");
            return;
        }

        std::string error;
        const std::optional<std::vector<std::string>> models =
            ModelCatalog::fetch(*modelsUrl, apiKey, standard, 10000, error);
        if (!models)
        {
            reject(502, error);
            return;
        }
        response.set_content(json({{"models", *models}}).dump(), "application/json");
    });

    // 视觉能力探测：向指定模型发一条 1x1 图片 + 极短文字的多模态请求，
    // 按响应把结论分类为 vision / no-vision / unknown（三态，失败不算“不支持”）。
    // 恒返回 200 + result 字段，前端据此渲染，无需按 HTTP 状态区分探测结论
    server->Post("/api/models/check-vision", [](const httplib::Request &request,
                                                httplib::Response &response) {
        json body;
        try
        {
            body = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(json({{"error", "请求体不是有效 JSON：" + log_text::reasonOf(error)}})
                                     .dump(),
                                 "application/json");
            return;
        }
        if (!body.is_object())
        {
            response.status = 400;
            response.set_content(json({{"error", "请求体必须是对象"}}).dump(),
                                 "application/json");
            return;
        }

        const std::string endpoint = body.value("api_endpoint", std::string());
        const std::string standard = body.value("APIStandard", std::string());
        const std::string model = body.value("model", std::string());
        const auto reject = [&response](int status, const std::string &message) {
            response.status = status;
            response.set_content(json({{"error", message}}).dump(), "application/json");
        };
        if (model.empty())
        {
            reject(422, "缺少要探测的模型名称");
            return;
        }
        if (endpoint.empty())
        {
            reject(422, "请先填写 API 端点");
            return;
        }
        if (standard != "OpenAI" && standard != "Anthropic")
        {
            reject(422, "API 标准必须是 OpenAI 或 Anthropic");
            return;
        }

        const std::string apiKey = resolveProviderApiKey(body);
        if (apiKey.empty())
        {
            reject(422, "该供应商尚未配置 API Key，无法探测");
            return;
        }

        std::string error;
        const std::optional<ModelCatalog::VisionProbe> outcome =
            ModelCatalog::probeVision(endpoint, apiKey, standard, model, 15000, error);
        if (!outcome)
        {
            reject(502, error);
            return;
        }
        const char *result = *outcome == ModelCatalog::VisionProbe::Vision    ? "vision"
                             : *outcome == ModelCatalog::VisionProbe::NoVision ? "no-vision"
                                                                               : "unknown";
        json responseBody = {{"result", result}};
        if (!error.empty())
            responseBody["detail"] = error;
        response.set_content(responseBody.dump(), "application/json");
    });

    // 观察通道面板数据：总开关 + 群列表（含 monitored 标注）。
    // 全部读自数据库（唯一真值），未注入服务时返回空列表+关闭态
    // 基础信息页：Klein 版本/构建/运行时长/通信模式 + 协议端登录信息
    // （QQ 号、昵称、签名——签名为实现端扩展字段，拿不到就省略）。
    // 查询协议端最多阻塞约 6 秒（两次 3 秒超时），httplib 工作线程内可接受
    server->Get("/api/botinfo", [&store, apiChannel](const httplib::Request &,
                                                     httplib::Response &response) {
        response.set_content(buildBotInfoResponse(store, apiChannel).dump(),
                             "application/json");
    });

    server->Get("/api/groups", [groups](const httplib::Request &, httplib::Response &response) {
        json items = json::array();
        bool enabled = false;
        if (groups != nullptr)
        {
            enabled = groups->featureEnabled();
            for (const GroupListEntry &entry : groups->snapshot())
            {
                items.push_back({{"group_id", entry.groupId},
                                 {"group_name", entry.name},
                                 {"member_count", entry.memberCount},
                                 {"avatar_url", entry.avatarUrl},
                                 {"monitored", entry.monitored}});
            }
        }
        response.set_content(json({{"enabled", enabled}, {"groups", std::move(items)}}).dump(),
                             "application/json");
    });

    // 总开关（即时生效，落库；无需重启）
    server->Post("/api/perception/enabled", [groups](const httplib::Request &request,
                                                     httplib::Response &response) {
        if (groups == nullptr)
        {
            response.status = 503;
            response.set_content(json({{"error", "观察状态服务不可用（数据库未打开）"}}).dump(),
                                 "application/json");
            return;
        }
        json body;
        try
        {
            body = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(
                json({{"error", "请求体不是有效 JSON：" + log_text::reasonOf(error)}}).dump(),
                "application/json");
            return;
        }
        if (!body.is_object() || !body.contains("enabled") || !body["enabled"].is_boolean())
        {
            response.status = 400;
            response.set_content(json({{"error", "缺少布尔字段 enabled"}}).dump(),
                                 "application/json");
            return;
        }
        const bool enabled = body["enabled"].get<bool>();
        if (!groups->setFeatureEnabled(enabled))
        {
            response.status = 500;
            response.set_content(json({{"error", "写入数据库失败"}}).dump(),
                                 "application/json");
            return;
        }
        response.set_content(json({{"enabled", enabled}}).dump(), "application/json");
    });

    // 单群监控开关（即时生效，落库；无需重启）
    server->Post("/api/perception/monitored", [groups](const httplib::Request &request,
                                                       httplib::Response &response) {
        if (groups == nullptr)
        {
            response.status = 503;
            response.set_content(json({{"error", "观察状态服务不可用（数据库未打开）"}}).dump(),
                                 "application/json");
            return;
        }
        json body;
        try
        {
            body = json::parse(request.body);
        }
        catch (const std::exception &error)
        {
            response.status = 400;
            response.set_content(
                json({{"error", "请求体不是有效 JSON：" + log_text::reasonOf(error)}}).dump(),
                "application/json");
            return;
        }
        if (!body.is_object() || !body.contains("group_id") ||
            !body["group_id"].is_number_unsigned() || !body.contains("monitored") ||
            !body["monitored"].is_boolean())
        {
            response.status = 400;
            response.set_content(
                json({{"error", "需要 group_id（非负整数）与 monitored（布尔）"}}).dump(),
                "application/json");
            return;
        }
        const std::uint64_t groupId = body["group_id"].get<std::uint64_t>();
        const bool monitored = body["monitored"].get<bool>();
        if (groupId == 0 || !groups->setMonitored(groupId, monitored))
        {
            response.status = 400;
            response.set_content(json({{"error", "群号非法或写入数据库失败"}}).dump(),
                                 "application/json");
            return;
        }
        response.set_content(json({{"group_id", groupId}, {"monitored", monitored}}).dump(),
                             "application/json");
    });

    return server;
}

void ConfigPanelServer::run(WebUiSettings settings, std::string configPath,
                            const ConfigSnapshotStore &store, ConfigReloader &reloader,
                            ModelRegistry &models, DefaultPersona &defaultPersona, GroupListService *groups,
                            const std::atomic<bool> &running, OneBotApiChannel *apiChannel,
                            ModelUsageStore *usage, const affect::LearningReport *learning)
{
    // 页面是面板唯一入口：缺失时报错并放弃启动，不起一个只会回 500 的空服务；
    // 运行中文件被删的场景仍由 GET / 的 500 分支兜底
    std::ifstream page(kPanelPagePath);
    if (!page.is_open())
    {
        LOG_ERROR(std::string("Web 配置面板未启动：") + kPanelPagePath +
                  " 缺失（应与可执行文件同目录，构建时自动同步），请补回文件后重启");
        return;
    }
    page.close();

    serve([&] { return buildServer(settings, configPath, store, reloader, models, defaultPersona, groups,
                                   apiChannel, usage, learning); },
          settings.bind, static_cast<int>(settings.port), running);
    LOG_INFO("Web 配置面板已退出");
}

void ConfigPanelServer::serve(const ServerFactory &makeServer, const std::string &bind, int port,
                              const std::atomic<bool> &running, std::chrono::milliseconds retryDelay)
{
    while (running.load())
    {
        // 每次一份，不限频：与监听失败一样，每重试一次记一条
        StepGuard("配置面板线程").run("启动与监听", [&] { serveOnce(makeServer, bind, port, running); });
        sleepWhileRunning(running, retryDelay);
    }
}
