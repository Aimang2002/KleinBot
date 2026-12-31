#ifndef DEFAULT_PERSONA_H
#define DEFAULT_PERSONA_H

/*
 * 默认人格：部署者写的一个文本文件，没有自己设过人格（#设置人格）的人都用它。
 * 每次用都现读，不留缓存：在面板里保存、或直接改文件，下一次请求就是新的。
 */
#include "../Port/BotIdentity.h"
#include "../utils/Live.h"

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>

class DefaultPersona
{
public:
    // 保存的上限，也是群聊判定器读这个文件的上限（由 main.cpp 传给它）：
    // 再长判定器就只看得到前面一截，和她说话时用的不是同一份
    static constexpr std::size_t kMaxBytes = 16384;

    struct Current
    {
        std::string text;
        bool builtIn = false; // 文件缺失或为空，这是内置的那一句
    };

    enum class SaveStatus
    {
        Saved,
        Rejected,    // 内容不合要求，文件没动
        WriteFailed, // 内容没问题，写盘没成
    };

    struct SaveResult
    {
        SaveStatus status;
        std::string message; // 没保存成的原因，给人看；不含人格原文
    };

    // bot：内置的那一句里要用她现在的名字
    DefaultPersona(std::string path, const Live<BotIdentity> &bot);

    // 去掉首尾空白的正文；坏字节换成替换符。多线程同时读安全
    Current read() const;
    // 去掉首尾空白后写入。整份替换：读的一方看到的要么是旧的，要么是新的
    SaveResult save(const std::string &text);
    const std::string &path() const { return filePath; }

private:
    enum class Problem
    {
        None,
        Missing,
        Empty,
        NotUtf8,
    };
    // 每次请求都会读，同一个问题只告警一次；换了问题、或好了又坏，会再告警
    void warnOnce(Problem problem) const;

    const std::string filePath;
    const Live<BotIdentity> &botIdentity;
    std::mutex saveMutex; // 两个页面同时保存时，临时文件是同一个名字
    mutable std::atomic<Problem> warnedProblem{Problem::None};
};

#endif // DEFAULT_PERSONA_H
