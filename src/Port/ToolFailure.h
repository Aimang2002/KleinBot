#ifndef TOOL_FAILURE_H
#define TOOL_FAILURE_H

#include <stdexcept>
#include <string>
#include <utility>

// 工具没办成，原因是程序自己写的一句中文（句末不带标点），由工具循环原样告诉模型。
// 其余异常的文字（C++ 库的报错、外面服务返回的原文）不给模型：她可能转述进聊天，那里面可能带账户信息
class ToolFailure : public std::runtime_error
{
public:
    // detailForLog：只进日志的细节
    explicit ToolFailure(const std::string &reason, std::string detailForLog = {})
        : std::runtime_error(reason), logDetail(std::move(detailForLog)) {}

    const std::string &detailForLog() const { return logDetail; }

private:
    std::string logDetail;
};

#endif // TOOL_FAILURE_H
