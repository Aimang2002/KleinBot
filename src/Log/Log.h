#ifndef LOG_H
#define LOG_H

#include <memory>
#include <string>

// 异步文件日志单例。实现（队列、互斥量、后台线程、文件）藏在 Log.cpp 的
// Log::Impl 里，头文件只暴露接口，使用者不需要为它引入线程/文件相关头文件。
class Log
{
public:
    static Log &getInstance();
    ~Log();

    void info(std::string message);
    void debug(std::string message);
    void warning(std::string message);
    void error(std::string message);
    void fatal(std::string message);
    void shutdown();

private:
    Log();
    Log(const Log &) = delete;
    Log &operator=(const Log &) = delete;

    struct Impl;
    std::unique_ptr<Impl> impl;
};

#ifdef DEBUG
    #define LOG_DEBUG(message) Log::getInstance().debug(message)
#else
    #define LOG_DEBUG(message) ((void)0)
#endif

#define LOG_INFO(message) Log::getInstance().info(message)

#define LOG_WARNING(message) Log::getInstance().warning(message)

#define LOG_ERROR(message) Log::getInstance().error(message)

#define LOG_FATAL(message) Log::getInstance().fatal(message)

#endif // LOG_H
