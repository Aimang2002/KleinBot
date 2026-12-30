#ifndef SEARCHSONGSCOMMAND_H
#define SEARCHSONGSCOMMAND_H

/*
 *  搜索歌曲命令
 */
#include "Command.h"

#include <atomic>

class SearchSongsCommand : public Command
{
public:
    // running：程序的运行标志，停止时取消进行中的搜索
    explicit SearchSongsCommand(const std::atomic<bool> *running = nullptr) : running(running) {}

    bool canHandle(const std::string &message) override;
    CommandResult execute(const CommandContext &ctx) override;
    std::string help() const override { return "传入歌曲名称进行搜索"; }

private:
    const std::atomic<bool> *const running;
};

#endif // SEARCHSONGSCOMMAND_H
