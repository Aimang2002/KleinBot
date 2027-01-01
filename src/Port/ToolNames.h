#ifndef TOOL_NAMES_H
#define TOOL_NAMES_H

/*
 * 模型可调用工具的名字（唯一定义处，ADR-022）。
 * 工具/Action 的 name()、组合根的开放名单、工具说明组装器的排序表都引用这里，
 * 任何模块都不必为了一个工具名去依赖实现该工具的模块（例如为 klein_web_fetch
 * 去包含 WebFetch/）。Port 层只放常量，不依赖任何项目内模块。
 */

// 图片三工具
inline constexpr const char *KleinInspectImageToolName = "inspect_image";
inline constexpr const char *KleinSendImageToolName = "send_image";
inline constexpr const char *KleinGenerateImageToolName = "generate_image";

// 记忆召回
inline constexpr const char *KleinRecallConversationToolName = "recall_conversation";

// 会话 / 管理
inline constexpr const char *KleinGetCurrentModelToolName = "get_current_model";
// 用语音说一句话（2026-11-16）：对话路径的工具与话题会话轮的定案动词同名同义；
// 只在管理员开着语音、语音服务可用时开放，用不用由她按对方是否明确要求决定
inline constexpr const char *KleinSendVoiceToolName = "send_voice";
// 写人物卡（ADR-032）
inline constexpr const char *KleinUpdatePersonCardToolName = "update_person_card";
// 看一个人卡片上的全部备注（ADR-050）
inline constexpr const char *KleinReadPersonCardToolName = "read_person_card";
// 写群卡（ADR-036）：只在群里提供
inline constexpr const char *KleinUpdateGroupCardToolName = "update_group_card";
inline constexpr const char *KleinAdminControlToolName = "admin_control";
// 查模型用量：只在管理员私聊里提供
inline constexpr const char *KleinQueryModelUsageToolName = "query_model_usage";

// 离场（ADR-024）：两条群发言路径共用的同一个动作——话题会话轮的定案动词与被 @ 回复时的
// 群聊工具同名同义。参数 step_back=true 表示被请走、暂时退开（之后一段时间不主动接话）
inline constexpr const char *KleinLeaveTopicToolName = "leave_topic";
inline constexpr const char *KleinLeaveTopicStepBackParam = "step_back";

// 联网（klein_ 前缀：避免第三方网关抢占保留名 web_search / web_fetch）
inline constexpr const char *KleinWebSearchToolName = "klein_web_search";
inline constexpr const char *KleinWebFetchToolName = "klein_web_fetch";

// 提醒
inline constexpr const char *KleinSetReminderToolName = "set_reminder";
inline constexpr const char *KleinListRemindersToolName = "list_reminders";
inline constexpr const char *KleinCancelReminderToolName = "cancel_reminder";

#endif // TOOL_NAMES_H
