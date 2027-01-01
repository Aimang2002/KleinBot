#ifndef LEARNING_MODEL_H
#define LEARNING_MODEL_H

/*
 * 后台学习怎么调模型：回想与整理共用。调用目标由组合根按当前配置解析（ADR-037），这里只管调一次、
 * 记下谁答的与用了多久；没成不抛异常，text 是空的。
 */
#include "ReflectionPlace.h"

#include <functional>
#include <optional>
#include <string>

namespace affect
{
// 一次模型调用的结果：text 空 = 没成；modelLabel 是实际回答的模型（按顺序换模型时可能不是
// 首选，ADR-037），空 = 就是 LearningTarget 里的那个
struct LearningAnswer
{
    std::string text;
    std::string modelLabel;
};

// purpose 说明这次是回想还是整理，给日志与用量统计用，不进提示词
using LearningWorker = std::function<LearningAnswer(const std::string &systemPrompt, const std::string &userPrompt,
                                                    const std::string &purpose)>;

struct LearningTarget
{
    LearningWorker worker;
    std::string modelLabel; // 首选的模型名，不含端点/密钥
};

// 每次调用前取一次：按当前配置（memory.model → chat.default_model → models.worker、注册表）
// 解析调用目标。place 是这次处理的场合，只用来给用量统计标明会话；整理不属于哪一处，是空的
using LearningTargetResolver = std::function<LearningTarget(const std::optional<ReflectionPlace> &place)>;

struct LearningCall
{
    std::string text;       // 空 = 没成
    std::string modelLabel; // 实际回答的模型；没成时是首选的那个
    long latencyMs = 0;
};

// target.worker 必须接好。who 写在异常日志的开头（如“整理：”）
LearningCall callLearningModel(const LearningTarget &target, const std::string &systemPrompt,
                               const std::string &userPrompt, const std::string &purpose, const std::string &who);
} // namespace affect

#endif // LEARNING_MODEL_H
