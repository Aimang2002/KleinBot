#ifndef TOOLS_REPLAY_SELF_DRAFT_H
#define TOOLS_REPLAY_SELF_DRAFT_H

/*
 * 离线试写“我自己的样子”（#7）：材料 → 请求，材料 + 模型的回答 → 查过的结果。
 * 提示词与检查都是 Affect/SelfPortrait 的，这里只管 JSON 和命令行。不调用模型；用法见本目录 README。
 */
#include "ReplayDump.h"

#include "Affect/SelfPortrait.h"

#include <string>
#include <vector>

namespace replay
{
nlohmann::json selfMaterialJson(const affect::SelfPortraitMaterial &material, const std::vector<std::string> &notes);
// 不认识的字段一律报错：手写材料时写错名字，或顺手写进群号，都不会悄悄过去
affect::SelfPortraitMaterial selfMaterialFrom(const nlohmann::json &json);

nlohmann::json selfDraftRequest(const nlohmann::json &material);
// 回答读不出来时抛 DumpError：那不是“什么都不改”
nlohmann::json checkSelfDraft(const nlohmann::json &material, const std::string &answer);

// --self-material / --self-request / --self-check。args 不含程序名；返回进程的退出码
bool isSelfDraftCommand(const std::vector<std::string> &args);
int runSelfDraftCommand(const std::vector<std::string> &args);
} // namespace replay

#endif // TOOLS_REPLAY_SELF_DRAFT_H
