#include "FsUtil.h"

#include <filesystem>
#include <fstream>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace utils
{
    namespace
    {
        std::string temporaryPath(const std::string &path)
        {
#if defined(_WIN32)
            const long pid = _getpid();
#else
            const long pid = ::getpid();
#endif
            return path + ".tmp-" + std::to_string(pid);
        }
    }

    void ensureParentDirectories(const std::string &filePath)
    {
        std::error_code error;
        const std::filesystem::path parent = std::filesystem::path(filePath).parent_path();
        if (!parent.empty())
            std::filesystem::create_directories(parent, error);
    }

    std::optional<FileWriteError> writeFileAtomically(const std::string &path, const std::string &content)
    {
        namespace fs = std::filesystem;
        ensureParentDirectories(path);

        const std::string tempPath = temporaryPath(path);
        {
            std::ofstream output(tempPath, std::ios::binary | std::ios::trunc);
            if (!output.is_open())
                return FileWriteError{tempPath, "临时文件无法创建，写回中止"};
            output << content;
            output.flush();
            if (!output.good())
                return FileWriteError{tempPath, "临时文件写入不完整，写回中止"};
        }

        std::error_code permissionError;
        fs::permissions(tempPath, fs::perms::owner_read | fs::perms::owner_write,
                        fs::perm_options::replace, permissionError);
        // 权限收紧失败不阻断写回：部分 Windows 文件系统不支持 POSIX 权限位

        std::error_code renameError;
        fs::rename(tempPath, path, renameError);
        if (renameError)
        {
            // Windows 上目标被占用时 rename 报 Permission denied；MinGW libstdc++ 的
            // copy_file(overwrite_existing) 对已存在目标同样失败，回退只能先删旧文件
            // 再改名——短暂失去原子性，仅 rename 异常时走到。失败时保留临时文件供人工恢复
            std::error_code removeError;
            fs::remove(path, removeError);
            fs::rename(tempPath, path, renameError);
        }
        if (renameError)
            return FileWriteError{path, "文件替换失败：" + renameError.message()};
        return std::nullopt;
    }
}
