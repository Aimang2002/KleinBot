#include "LearningModel.h"

#include "../Log/Log.h"
#include "../Log/LogText.h"

#include <chrono>
#include <exception>

namespace affect
{
LearningCall callLearningModel(const LearningTarget &target, const std::string &systemPrompt,
                               const std::string &userPrompt, const std::string &purpose, const std::string &who)
{
    LearningCall call;
    call.modelLabel = target.modelLabel;
    const auto started = std::chrono::steady_clock::now();
    try
    {
        const LearningAnswer answer = target.worker(systemPrompt, userPrompt, purpose);
        call.text = answer.text;
        if (!answer.modelLabel.empty())
            call.modelLabel = answer.modelLabel; // 换过模型时记实际回答的那个（ADR-037）
    }
    catch (const std::exception &exception)
    {
        LOG_WARNING(who + "模型调用异常：" + log_text::reasonOf(exception));
        call.text.clear();
    }
    call.latencyMs = static_cast<long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    return call;
}
} // namespace affect
