#ifndef FS_UTIL_H
#define FS_UTIL_H

#include <optional>
#include <string>

namespace utils
{
    // 确保文件所在父目录存在（逐级创建）；路径无父目录部分或目录已存在时为无操作。
    // SQLite 打开库文件前必须保证所在目录已存在，否则报 unable to open database file
    // （Windows/POSIX 皆如此），由 Persistence/SchemaUpgrade 的 openStore 在打开前调用
    void ensureParentDirectories(const std::string &filePath);

    struct FileWriteError
    {
        std::string path; // 出错的是哪个文件：临时文件或目标文件
        std::string reason;
    };

    // 整份替换一个文件：先写同目录的临时文件（父目录不存在就建），再改名过去，
    // 读的一方不会看到写了一半的内容。文件只留给当前用户读写（0600）。成功返回空。
    // 临时文件名只按进程区分，同一个文件不能两个线程同时写，由调用方排队
    [[nodiscard]] std::optional<FileWriteError> writeFileAtomically(const std::string &path,
                                                                    const std::string &content);
}

#endif // FS_UTIL_H
