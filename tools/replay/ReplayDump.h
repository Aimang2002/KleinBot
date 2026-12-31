#ifndef TOOLS_REPLAY_DUMP_H
#define TOOLS_REPLAY_DUMP_H

/*
 * 离线回放的请求导出（评测工具，不随发布包；用法见 tools/replay/README.md）。
 *
 * 给一个虚构的群聊现场（场景 JSON），用真实的装配代码走一遍会话轮，把“本来要发给主模型的那一份请求”
 * 原样截下来：EngagementService::runTurn 拼材料、取认识、带人物卡与群卡，ChatService::requestInCharacter
 * 接上人格与服务契约，最后落到一个只记录、不发出的 LLMPort 上。这里不另写任何拼提示词的逻辑——
 * 回放量的必须是线上那套装配，否则比出来的结果说明不了线上。
 *
 * 与线上的已知差别（都写在导出结果的 notes 里，读结果时要记得）：
 *   - 默认只带会话轮自己的动词（group_say / leave_topic / recall_context）；可选接入注册表里的
 *     联网搜索与抓取，只导出真实的定义与使用说明，不会执行；看图、写卡等其余工具没有接；
 *   - 判定器没有接（线上是影子期，判定器的计划本来就不生效）；
 *   - 时钟、群号、QQ 号都是固定的虚构值；日期选在对照分组为“照常”的一天，认识照常带。
 */
#include "../../Library/nlohmann/json.hpp"

#include <cstdint>
#include <stdexcept>
#include <string>

namespace replay
{
// 场景不合法或这一轮没有产生请求时抛出，what() 是一句中文原因
class DumpError : public std::runtime_error
{
public:
    using std::runtime_error::runtime_error;
};

// 固定的虚构身份：导出的请求里只会出现这些号
constexpr std::uint64_t kSceneGroup = 10001;
constexpr std::uint64_t kSceneBot = 2000001;
constexpr std::uint64_t kSceneManager = 2000002;

// 现场的固定时刻（本地 2026-12-08 20:00）：lines 的 ts 是相对它的秒数
std::int64_t sceneBaseTime();

struct DumpOptions
{
    // 只接联网搜索与抓取的真实定义、群会话轮使用说明，执行端仍是离线假件。
    bool webTools = false;
    // 群聊的连续上下文（ADR-056）打开后的样子；场景可以用 later_turns 接着写后面几轮
    bool continuous = false;
};

// 场景 → 请求。返回：
// {"scene_id", "trigger", "system", "messages":[{"role","content"}], "tools":[…工具定义…],
//  "sampling":{"temperature","frequency_penalty","presence_penalty"}, "notes":[…]}
// 打开 continuous 时返回 {"scene_id", "turns":[…每一轮一份 trigger / system / messages / tools / sampling，
// 外加 continues_previous…], "notes"}
// workDir：一个空的临时目录，库文件都建在里面；调用方负责删
nlohmann::json dumpScene(const nlohmann::json &scene, const std::string &workDir, DumpOptions options = {});
} // namespace replay

#endif // TOOLS_REPLAY_DUMP_H
