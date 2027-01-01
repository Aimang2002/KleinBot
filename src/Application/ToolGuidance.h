#ifndef TOOL_GUIDANCE_H
#define TOOL_GUIDANCE_H

/*
 * 工具使用规则的唯一组装点（ADR-022 机制复用）：规则文本和它排在第几都由各工具自带
 * （usageGuidance / guidancePlace），这里只负责排序、合并，不认识任何一个工具。
 * ChatService（Conversation）与 Perception/GroupTurn（GroupTurn 场景）共用。
 *
 * 怎么拼：
 *   - 按 GuidancePlace::order 从小到大；没有声明位置的工具按 offeredNames 的顺序接在最后；
 *   - 相邻且同组的几段外面包一次这组的开头和结尾，组里没有规则输出时都不出现；
 *   - 只有既在 offeredNames 里、又注册着且可用的工具才参与，规则为空的不占位；
 *   - 完全相同的规则文本只输出一次；
 *   - 对话场景以空行开头，并总有一句固定文字（位置是 kConversationFixedNoteOrder）。
 *
 * 结果位于 system prompt 的前缀，变一个字前缀缓存就全部作废，tests/ToolGuidanceTests.cpp 的金样守着。
 */
#include "../Port/UsageGuidance.h"

#include <string>
#include <vector>

class ToolRegistry;

std::string composeToolGuidance(const ToolRegistry &tools, const std::vector<std::string> &offeredNames,
                                GuidanceScene scene, const GuidanceContext &context);

#endif // TOOL_GUIDANCE_H
