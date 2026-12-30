#include "SearchSongsCommand.h"
#include "../submodules/CloudMusicID/CloudMusicID.h"
#include "../utils/JsonRead.h"
#include "../utils/Utils.hpp"
#include "../../Library/nlohmann/json.hpp"

bool SearchSongsCommand::canHandle(const std::string &message)
{
    if (message.size() > 10 && (message.substr(0, 10).find("#搜歌:") != std::string::npos || message.substr(0, 10).find("#搜歌：") != std::string::npos))
    {
        return true;
    }
    return false;
}

CommandResult SearchSongsCommand::execute(const CommandContext &ctx)
{
    // 提取歌曲名
    std::string musicName = utils::commandPromptDraw(ctx.data.plain_text);
    if (musicName.empty())
    {
        return {TextMessage{"未提取到歌曲名！"}};
    }

    // 开始搜索
    CloudMusicID cm(running);
    long long songID = 0;
    nlohmann::json response = cm.searchSong(musicName);

    // 提取结果
    if (response.contains("result") && response["result"].is_object())
    {
        auto r = response["result"];
        if (r.contains("songs") && r["songs"].is_array() && !r["songs"].empty() && r["songs"][0].is_object())
        {
            songID = json_read::valueOr(r["songs"][0], "id", 0LL);
        }
    }

    if (songID == 0)
    {
        return {TextMessage{"未搜索到歌曲。"}};
    }
    return {MusicMessage{songID}};
}
