#ifndef TOOLS_REPLAY_SELF_MATERIAL_EXPORT_H
#define TOOLS_REPLAY_SELF_MATERIAL_EXPORT_H

/*
 * 从一份数据库文件里取“揉成自己的样子”要看的材料（#7）。只读打开，不建表、不改数据。
 *
 * 结果里没有群号、号码和昵称：处只有序号；每一段文字都查过，有像号码的长数字、或有库里认得出的昵称和群名的，
 * 整段不导出（人格按行），去掉了几段写在 notes 里。认得出的名字只有还在库里的那些：观察到的群消息、
 * 群列表、人物卡上的称呼。早就不在库里的昵称查不出来，导出之后仍要人看一眼。
 */
#include "Affect/SelfPortrait.h"

#include <set>
#include <string>
#include <vector>

namespace replay
{
struct ExportedSelfMaterial
{
    affect::SelfPortraitMaterial material;
    std::vector<std::string> notes;
};

// places 为空 = 全部。处的序号只由库里有哪些处决定，只取一部分时不重新编号，几次的结果才对得上
ExportedSelfMaterial exportSelfMaterial(const std::string &dbPath, const std::string &soul,
                                        const std::set<int> &places = {});
} // namespace replay

#endif // TOOLS_REPLAY_SELF_MATERIAL_EXPORT_H
