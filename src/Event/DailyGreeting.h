#ifndef DAILY_GREETING_H
#define DAILY_GREETING_H

// 每日早安（边缘）：她每天开口的钟点、固定提示词与它在主动消息出口的身份。
// 提示词是给模型的话（Persona 口吻），不是最终文字——渲染由出口安排，
// 生成失败就当日跳过（出口的兜底为空）。
namespace daily_greeting
{
// 这个功能在主动消息出口注册的来源 id（组合根注册与投递都用它）
inline constexpr const char *kOutreachSourceId = "daily_greeting";

// 本地时间几点；一天做没做过由 OncePerDay 记
inline constexpr int kHour = 8;

// 去重主题（来源冷却 1 小时）
inline constexpr const char *kTopic = "daily_greeting";

// 给模型的提示词
inline constexpr const char *kPrompt =
    "早上好，请跟我打招呼的同时来一句元气满满的句子，让我一整天都有活力"
    "（直接说就好，不要在前面加上语气词例如“好的”）";
}

#endif // DAILY_GREETING_H
