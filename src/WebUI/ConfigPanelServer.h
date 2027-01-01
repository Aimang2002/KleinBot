#ifndef CONFIG_PANEL_SERVER_H
#define CONFIG_PANEL_SERVER_H

#include "../Bootstrap/ConfigReloader.h"
#include "../Bootstrap/ConfigSnapshotStore.h"
#include "../Bootstrap/RuntimeSettings.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace httplib
{
class Server;
}

class DefaultPersona;
class ModelRegistry;
class GroupListService;
class OneBotApiChannel;
class ModelUsageStore;

namespace affect
{
class LearningReport;
}

class ConfigPanelServer
{
public:
    // 构建带完整路由与鉴权的面板服务器；测试可自行 bind 到临时端口。
    // store 只读（GET /api/botinfo 取当前快照）；保存配置后的重载只经注入的 reloader
    // （与 #刷新配置文件 同一个入口，ADR-023）；GET /api/config/effects 按产品规则表
    // 返回每个键的生效方式，面板的字段说明由它推出；
    // models 用于模型注册表保存后的进程内热重载；
    // defaultPersona：GET/POST /api/persona 查看与保存默认人格，和会话用的是同一个对象；
    // groups 可空：注入时提供 GET /api/groups 群列表选择器数据（T7c）；
    // apiChannel 可空：注入时提供 GET /api/botinfo 的协议端登录信息查询；
    // usage 可空：注入时提供 GET /api/usage 的私聊、群聊缓存命中（只有每天的合计，不含会话标识）；
    // learning 可空：注入时提供 GET /api/learning 与 /api/learning/changes，她学到的做法（只读）
    static std::unique_ptr<httplib::Server> buildServer(const WebUiSettings &settings,
                                                        const std::string &configPath,
                                                        const ConfigSnapshotStore &store,
                                                        ConfigReloader &reloader,
                                                        ModelRegistry &models,
                                                        DefaultPersona &defaultPersona,
                                                        GroupListService *groups = nullptr,
                                                        OneBotApiChannel *apiChannel = nullptr,
                                                        ModelUsageStore *usage = nullptr,
                                                        const affect::LearningReport *learning = nullptr);

    // main 侧线程入口；监听失败或中途抛异常都是等 10 秒重开，running 置假后退出
    static void run(WebUiSettings settings, std::string configPath,
                    const ConfigSnapshotStore &store, ConfigReloader &reloader,
                    ModelRegistry &models, DefaultPersona &defaultPersona, GroupListService *groups,
                    const std::atomic<bool> &running, OneBotApiChannel *apiChannel = nullptr,
                    ModelUsageStore *usage = nullptr, const affect::LearningReport *learning = nullptr);

    // run 里反复启动与监听的那一段；单独列出来是为了测试能换掉服务器、缩短等待
    using ServerFactory = std::function<std::unique_ptr<httplib::Server>()>;
    static void serve(const ServerFactory &makeServer, const std::string &bind, int port,
                      const std::atomic<bool> &running,
                      std::chrono::milliseconds retryDelay = std::chrono::seconds(10));
};

#endif
