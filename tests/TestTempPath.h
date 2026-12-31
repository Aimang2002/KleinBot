#ifndef TEST_TEMP_PATH_H
#define TEST_TEMP_PATH_H

/*
 * 测试用的临时路径。ctest 把每个用例放在各自的进程里同时跑，路径要带进程号：
 * 只靠固定的名字或对象地址，两个进程可能拿到同一个，先跑完的会把另一个的文件删掉
 *（线程检查关掉地址随机化后，同样的对象地址也一样）。
 */
#include <filesystem>
#include <string>

#include <unistd.h>

inline std::filesystem::path testTempPath(const std::string &name)
{
    return std::filesystem::temp_directory_path() / ("kleinbot-" + std::to_string(getpid()) + "-" + name);
}

#endif // TEST_TEMP_PATH_H
