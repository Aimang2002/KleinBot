// kleinbot_replay_dump [--at-reply [--split [--continuous]] | --private [--split] [--no-knowledge] | --reflection | [--web-tools] [--continuous]] <场景.json> <输出.json>
// 把一个虚构现场本来要发给主模型的请求导出成 JSON（见 ReplayDump.h）。日志照常打到标准输出，
// 所以结果写文件、不走标准输出。运行时会切到一个临时目录，库文件与日志都建在里面，结束时删掉。
// --reflection 导出回想请求，见 ReflectionDump.h；--at-reply 导出群里被 @ 后的回复请求，见 AtReplyDump.h，
// 加 --split 按会话拆分打开后的样子装配。--continuous 按连续上下文打开后的样子导出连续几轮；和 --at-reply
// 一起用时要加 --split，被 @ 与主动接话可以交替。
// --private 导出私聊的回复请求，见 PrivateReplyDump.h；加 --no-knowledge 不带认识，别的一字不差。
// --self-material、--self-request、--self-check 离线试写“我自己的样子”，各有自己的参数，见 SelfDraft.h。
#include "AtReplyDump.h"
#include "PrivateReplyDump.h"
#include "ReplayDump.h"
#include "ReflectionDump.h"
#include "SelfDraft.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

int main(int argc, char **argv)
{
    const std::vector<std::string> args(argv + 1, argv + argc);
    if (replay::isSelfDraftCommand(args))
        return replay::runSelfDraftCommand(args);

    replay::DumpOptions options;
    bool atReply = false;
    bool privateReply = false;
    bool noKnowledge = false;
    bool split = false;
    bool reflection = false;
    bool webTools = false;
    std::vector<std::string> paths;
    for (int index = 1; index < argc; ++index)
    {
        if (std::string(argv[index]) == "--web-tools")
        {
            options.webTools = true;
            webTools = true;
        }
        else if (std::string(argv[index]) == "--continuous")
            options.continuous = true;
        else if (std::string(argv[index]) == "--reflection")
            reflection = true;
        else if (std::string(argv[index]) == "--at-reply")
            atReply = true;
        else if (std::string(argv[index]) == "--private")
            privateReply = true;
        else if (std::string(argv[index]) == "--no-knowledge")
            noKnowledge = true;
        else if (std::string(argv[index]) == "--split")
            split = true;
        else
            paths.push_back(argv[index]);
    }
    if (paths.size() != 2)
    {
        std::cerr << "用法：kleinbot_replay_dump [--at-reply [--split [--continuous]] | --private [--split] [--no-knowledge] | --reflection | [--web-tools] [--continuous]] <场景.json> <输出.json>" << std::endl;
        return 2;
    }
    if (reflection && webTools)
    {
        std::cerr << "--reflection 与 --web-tools 不能同时使用" << std::endl;
        return 2;
    }
    if (atReply && (reflection || webTools))
    {
        std::cerr << "--at-reply 不能与 --reflection、--web-tools 同时使用" << std::endl;
        return 2;
    }
    if (options.continuous && (reflection || (atReply && !split)))
    {
        std::cerr << "--continuous 不能与 --reflection 同时使用；与 --at-reply 一起用时要加 --split" << std::endl;
        return 2;
    }
    if (privateReply && (atReply || reflection || webTools || options.continuous))
    {
        std::cerr << "--private 只能和 --split、--no-knowledge 一起用" << std::endl;
        return 2;
    }
    if (split && !atReply && !privateReply)
    {
        std::cerr << "--split 要和 --at-reply 或 --private 一起用" << std::endl;
        return 2;
    }
    if (noKnowledge && !privateReply)
    {
        std::cerr << "--no-knowledge 要和 --private 一起用" << std::endl;
        return 2;
    }
    std::error_code ignored;
    const std::filesystem::path scenePath = std::filesystem::absolute(paths[0], ignored);
    const std::filesystem::path outputPath = std::filesystem::absolute(paths[1], ignored);

    std::string pattern = (std::filesystem::temp_directory_path() / "kleinbot-replay-XXXXXX").string();
    pattern.push_back('\0');
    const char *created = mkdtemp(pattern.data());
    if (created == nullptr)
    {
        std::cerr << "建不了临时目录" << std::endl;
        return 1;
    }
    const std::string workDir = created;
    std::filesystem::current_path(workDir, ignored);

    int code = 0;
    try
    {
        std::ifstream input(scenePath, std::ios::binary);
        if (!input)
            throw replay::DumpError("读不了场景文件：" + scenePath.string());
        std::stringstream buffer;
        buffer << input.rdbuf();
        const nlohmann::json scene = nlohmann::json::parse(buffer.str(), nullptr, false);
        if (scene.is_discarded())
            throw replay::DumpError("场景文件不是合法的 JSON：" + scenePath.string());
        nlohmann::json request;
        if (atReply && options.continuous)
            request = replay::dumpContinuousAtReplyScene(scene, workDir);
        else if (atReply)
            request = replay::dumpAtReplyScene(scene, workDir, split);
        else if (privateReply)
            request = replay::dumpPrivateReplyScene(scene, workDir, {split, !noKnowledge});
        else if (reflection)
            request = replay::dumpReflectionScene(scene);
        else
            request = replay::dumpScene(scene, workDir, options);
        std::ofstream output(outputPath, std::ios::binary);
        output << request.dump(2) << "\n";
        if (!output)
            throw replay::DumpError("写不了输出文件：" + outputPath.string());
    }
    catch (const std::exception &error)
    {
        std::cerr << "导出失败：" << error.what() << std::endl;
        code = 1;
    }
    std::filesystem::current_path(std::filesystem::temp_directory_path(), ignored);
    std::filesystem::remove_all(workDir, ignored);
    return code;
}
