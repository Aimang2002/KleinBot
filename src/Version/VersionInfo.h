#ifndef VERSIONINFO_H
#define VERSIONINFO_H

/*
 *  版本信息：消费 KleinVersion.h 中的 CMake 生成宏，
 *  供 --version / -V 输出使用（可执行文件名不含版本号）。
 *  其他编译单元通过这里的访问函数取版本信息，不再直接 include 生成头，
 *  避免 git 短哈希变化时波及所有引用方重编。
 */
#include <string>

namespace VersionInfo
{
// 把 __DATE__（"Aug 25 2026"）与 __TIME__（"20:45:12"）重排为 "2026-08-25 20:45:12"；
// 输入为空或格式异常时原样拼接返回
std::string formatBuildTime(const char *date, const char *time);

// 运行时 libc 版本（glibc 返回如 "2.35"；其他平台无标准查询接口，返回 "N/A"）
std::string libcVersion();

// 完整版本串，如 "v2.4.2_betaVersion"
std::string versionString();

// git 短哈希（无 git 环境为 "unknown"，工作区有改动时带 "-dirty"）
std::string gitHash();

// 构建类型，如 "Debug" / "Release"
std::string buildType();

// --version / -V 打印的完整版本信息（多行）
std::string summary();
}

#endif // VERSIONINFO_H
