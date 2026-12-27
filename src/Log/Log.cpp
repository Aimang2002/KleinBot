#include "Log.h"
#include "../utils/LocalDate.h"

#include <condition_variable>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <memory>
#include <mutex>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
/**
 * @brief 获取格式化的当前时间
 * @param ch 模式："y"(年月日), "h"(时分秒), "y+h"(完整日期时间)
 * @param split 分隔符 (如 "-" 或 ":")
 * @return 格式化后的时间字符串
 */
std::string getCurrentTime(std::string ch = "h", std::string split = ":")
{
    time_t now = time(nullptr);
    const std::tm t = localTimeOf(now);
    std::stringstream sstring;

    auto pad = [](int i)
    {
        std::string res = std::to_string(i);
        if (i < 10)
        {
            res.insert(0, "0");
        }
        return res;
    };

    if (ch == "y")
    {
        sstring << (1900 + t.tm_year) << split << pad(t.tm_mon + 1) << split << pad(t.tm_mday);
    }
    else if (ch == "y+h")
    {
        sstring << (1900 + t.tm_year) << split << pad(t.tm_mon + 1) << split << pad(t.tm_mday) << " "
                << pad(t.tm_hour) << split << pad(t.tm_min) << split << pad(t.tm_sec);
    }
    else if (ch == "h")
    {
        sstring << pad(t.tm_hour) << split << pad(t.tm_min) << split << pad(t.tm_sec);
    }
    return sstring.str();
}
} // namespace

// 日志的实现细节：队列、锁、后台线程与文件都只在这个编译单元里出现
struct Log::Impl
{
    Impl() : maxLength(1024), isRunning(false) {}

    bool initThread();
    std::string messageLengthCheck(std::string message);
    void addMessage(const std::string message);
    void record(const std::string message);

    int maxLength;
    bool isRunning;                       // 线程运行状态
    std::ofstream logFile;                // 日志文件对象
    std::queue<std::string> messageQueue; // 消息队列
    std::mutex mutex_;                    // 消息队列静态锁
    std::thread logThread;                // 负责日志写入的线程实例
    std::condition_variable cv;           // 条件变量
    std::once_flag initFlag;
    bool initialized = false;
};

Log::Log()
    : impl(std::make_unique<Impl>())
{
}

Log &Log::getInstance()
{
    static Log instance;
    Log *instancePtr = &instance;
    std::call_once(instance.impl->initFlag, [instancePtr]() {
        instancePtr->impl->initialized = instancePtr->impl->initThread();
    });
    if (!instance.impl->initialized)
    {
        throw std::runtime_error("Log thread init failed");
    }
    return instance;
}

Log::~Log()
{
    shutdown();
}

bool Log::Impl::initThread()
{
    // 创建日志文件
    try
    {
        if (!std::filesystem::exists("logs"))
        {
            std::filesystem::create_directory("logs");
        }
    }
    catch (const std::exception &e)
    {
        std::cout << "日志目录创建失败，请尝试手动在当前目录下创建logs文件夹！错误内容：" << e.what() << std::endl;
        return false;
    }

#if defined(__WIN32) || defined(__WIN64)
    logFile.open(std::string("logs\\" + getCurrentTime("y", "-") + ".log"), std::ios::app);
#else
    logFile.open(std::string("logs/" + getCurrentTime("y", "-") + ".log"), std::ios::app);
#endif
    if (!logFile.is_open())
    {
        std::cout << "创建日志文件失败！" << std::endl;
        return false;
    }

    {
        std::lock_guard<std::mutex> locker(mutex_);
        isRunning = true;
    }
    logThread = std::thread([this]() { //
        while (true)
        {
            std::unique_lock<std::mutex> locker(mutex_);
            cv.wait(locker, [this]() { //
                return !messageQueue.empty() || !isRunning;
            });

            if (messageQueue.empty() && !isRunning)
            {
                break;
            }
            std::string msg = messageQueue.front();
            messageQueue.pop();
            locker.unlock();
            record(msg);
        }
        std::cout << "线程优雅的结束了" << std::endl;
    });
    return true;
}

void Log::info(std::string message)
{
    std::cout << "\033[32m" << "[" << getCurrentTime("y+h") << "] " << "INFO: " << impl->messageLengthCheck(message) << "\033[0m\n";
}

void Log::debug(std::string message)
{
#ifdef DEBUG
    std::cout << "\033[38;5;208m" << "[" << getCurrentTime("y+h") << "] " << "DEBUG: " << impl->messageLengthCheck(message) << "\033[0m\n";
#endif
}

void Log::warning(std::string message)
{
    std::string result = impl->messageLengthCheck(message);
    result.insert(0, "[" + getCurrentTime("y+h") + "] " + "WARNING: ");
    std::cout << "\033[33m" << result << "\033[0m\n";
    impl->addMessage(result);
}

void Log::error(std::string message)
{
    std::string result = impl->messageLengthCheck(message);
    result.insert(0, "[" + getCurrentTime("y+h") + "] " + "ERROR: ");
    impl->addMessage(result);
    std::cerr << "\033[1;31m" << result << "\033[0m\n";
}

void Log::fatal(std::string message)
{
    std::string result = impl->messageLengthCheck(message);
    result.insert(0, "[" + getCurrentTime("y+h") + "] " + "FATAL: ");
    impl->addMessage(result);
    std::cerr << "\033[31m" << result << "\033[0m\n";
}

void Log::shutdown()
{
    {
        std::lock_guard<std::mutex> locker(impl->mutex_);
        if (!impl->isRunning)
        {
            return;
        }
        impl->isRunning = false;
    }
    impl->cv.notify_all();
    if (impl->logThread.joinable())
    {
        impl->logThread.join();
    }
    if (impl->logFile.is_open())
    {
        impl->logFile.close();
    }
}

std::string Log::Impl::messageLengthCheck(std::string message)
{
    if (message.size() <= maxLength)
    {
        return message;
    }

    const char *chs = message.c_str();
    int end = 0;
    while (end < strlen(chs) && end < maxLength)
    {
        end += ((unsigned int)chs[end] > 0x80) ? 3 : 1;
    }
    if (end > message.length())
    {
        end = message.length();
    }
    return message.substr(0, end) + "...";
}

void Log::Impl::addMessage(const std::string message)
{
    std::lock_guard<std::mutex> locker(mutex_);
    messageQueue.push(message);
    cv.notify_one(); // 唤醒线程
}

void Log::Impl::record(const std::string message)
{
    if (!logFile.is_open())
    {
        std::cout << "日志信息无法写入！" << std::endl;
        return;
    }
    logFile << message << std::endl;
}
