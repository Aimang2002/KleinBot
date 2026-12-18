#ifndef TOOLS_REPLAY_REFLECTION_DUMP_H
#define TOOLS_REPLAY_REFLECTION_DUMP_H

#include "ReplayDump.h"
#include <string>

namespace replay
{
// 导出真实回想提示的离线请求；不访问数据库、不调用模型。
nlohmann::json dumpReflectionScene(const nlohmann::json &scene);
}

#endif
