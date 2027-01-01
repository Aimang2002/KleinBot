#include <gtest/gtest.h>

#include "FakeJoinedGroups.h"

#include "Network/OneBotApiChannel.h"
#include "Perception/GroupListService.h"
#include "Protocol/OneBot/OneBotJoinedGroups.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <utility>
#include <vector>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-grouplist-XXXXXX";
        pattern.push_back('\0');
        char *created = mkdtemp(pattern.data());
        if (created != nullptr)
            directory = created;
    }

    ~TemporaryDirectory()
    {
        if (!directory.empty())
            std::filesystem::remove_all(directory);
    }

    const std::string &path() const { return directory; }

private:
    std::string directory;
};

std::vector<JoinedGroup> twoGroups()
{
    return {{8823, "原神交流群", 420}, {9001, "闲聊群", 88}};
}

const GroupListEntry *findEntry(const std::vector<GroupListEntry> &entries, std::uint64_t groupId)
{
    for (const GroupListEntry &entry : entries)
    {
        if (entry.groupId == groupId)
            return &entry;
    }
    return nullptr;
}

// 直接读库里的 monitored 0/1 布尔值
std::vector<std::pair<std::uint64_t, int>> readMonitoredFlags(const std::string &dbPath)
{
    std::vector<std::pair<std::uint64_t, int>> flags;
    sqlite3 *database = nullptr;
    if (sqlite3_open(dbPath.c_str(), &database) != SQLITE_OK)
    {
        sqlite3_close(database);
        return flags;
    }
    sqlite3_stmt *statement = nullptr;
    if (sqlite3_prepare_v2(database,
                           "SELECT group_id, monitored FROM group_cache ORDER BY group_id;",
                           -1, &statement, nullptr) == SQLITE_OK)
    {
        while (sqlite3_step(statement) == SQLITE_ROW)
        {
            flags.emplace_back(
                static_cast<std::uint64_t>(sqlite3_column_int64(statement, 0)),
                static_cast<int>(sqlite3_column_int64(statement, 1)));
        }
        sqlite3_finalize(statement);
    }
    sqlite3_close(database);
    return flags;
}

int monitoredOf(const std::vector<std::pair<std::uint64_t, int>> &flags, std::uint64_t groupId)
{
    for (const auto &entry : flags)
    {
        if (entry.first == groupId)
            return entry.second;
    }
    return -1; // 无行
}

bool executeSql(const std::string &dbPath, const std::string &sql)
{
    sqlite3 *database = nullptr;
    const bool done = sqlite3_open(dbPath.c_str(), &database) == SQLITE_OK &&
                      sqlite3_exec(database, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(database);
    return done;
}

std::string readMeta(const std::string &dbPath, const std::string &key)
{
    sqlite3 *database = nullptr;
    if (sqlite3_open(dbPath.c_str(), &database) != SQLITE_OK)
    {
        sqlite3_close(database);
        return {};
    }
    sqlite3_stmt *statement = nullptr;
    std::string value;
    if (sqlite3_prepare_v2(database, "SELECT value FROM perception_meta WHERE key=?1;", -1,
                           &statement, nullptr) == SQLITE_OK)
    {
        sqlite3_bind_text(statement, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(statement) == SQLITE_ROW &&
            sqlite3_column_text(statement, 0) != nullptr)
            value = reinterpret_cast<const char *>(sqlite3_column_text(statement, 0));
        sqlite3_finalize(statement);
    }
    sqlite3_close(database);
    return value;
}
} // namespace

// 群列表拉取：冷却门控、协议端字段、日级降频、重启重建
TEST(GroupListServiceTest, FetchMergesMonitoredAndPersistsAcrossRestart)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();

    {
        GroupListService service(dbPath, joined);
        ASSERT_TRUE(service.isOpen());
        EXPECT_TRUE(service.snapshot().empty()) << "首次启动：磁盘无缓存";

        // 首次 poll：没拿到（协议端未就绪）→ 冷却保留，不发第二次
        joined.list = std::nullopt;
        service.poll(1000);
        service.poll(1030); // 30s 后：仍在 60s 冷却内，不发第二次
        EXPECT_EQ(joined.fetches, 1U);

        // 监控其一（状态入库），冷却过后再拉取
        EXPECT_TRUE(service.setMonitored(8823, true));
        joined.list = twoGroups();
        service.poll(1000 + 61);
        EXPECT_EQ(joined.fetches, 2U);

        auto entries = service.snapshot();
        ASSERT_EQ(entries.size(), 2U);
        const GroupListEntry *monitored = findEntry(entries, 8823);
        ASSERT_NE(monitored, nullptr);
        EXPECT_TRUE(monitored->monitored);
        EXPECT_EQ(monitored->name, "原神交流群");
        EXPECT_EQ(monitored->memberCount, 420);
        EXPECT_EQ(monitored->avatarUrl, "https://avatar.test/8823");
        const GroupListEntry *unmonitored = findEntry(entries, 9001);
        ASSERT_NE(unmonitored, nullptr);
        EXPECT_FALSE(unmonitored->monitored);

        // 就绪后降频：短时间内不再拉取
        service.poll(2000);
        EXPECT_EQ(joined.fetches, 2U);
    }

    // 重启：镜像与监控集都从磁盘重建（OneBot 未连上也有数据）
    {
        FakeJoinedGroups offline;
        GroupListService service(dbPath, offline);
        auto entries = service.snapshot();
        ASSERT_EQ(entries.size(), 2U);
        const GroupListEntry *monitored = findEntry(entries, 8823);
        ASSERT_NE(monitored, nullptr);
        EXPECT_TRUE(monitored->monitored);
        EXPECT_EQ(monitored->name, "原神交流群");
        EXPECT_TRUE(service.isMonitored(8823));
        EXPECT_FALSE(service.isMonitored(9001));
    }
}

// 监控状态是数据库真值：切换即刻生效于读路径与落库（无需重启）
TEST(GroupListServiceTest, MonitorToggleIsDatabaseBackedAndImmediate)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();
    GroupListService service(dbPath, joined);
    service.poll(1000);

    EXPECT_TRUE(service.setMonitored(9001, true));
    {
        auto entries = service.snapshot();
        EXPECT_FALSE(findEntry(entries, 8823)->monitored);
        EXPECT_TRUE(findEntry(entries, 9001)->monitored);
        EXPECT_TRUE(service.isMonitored(9001));
        EXPECT_EQ(service.monitoredCount(), 1U);
    }
    {
        const auto flags = readMonitoredFlags(dbPath);
        EXPECT_EQ(monitoredOf(flags, 8823), 0);
        EXPECT_EQ(monitoredOf(flags, 9001), 1);
    }

    // 取消监控：读路径与库同步翻转
    EXPECT_TRUE(service.setMonitored(9001, false));
    EXPECT_FALSE(service.isMonitored(9001));
    EXPECT_EQ(service.monitoredCount(), 0U);
    for (const auto &flag : readMonitoredFlags(dbPath))
        EXPECT_EQ(flag.second, 0);

    // 不在群列表中的群号（手动输入）也能被监控：补行保存意图
    EXPECT_TRUE(service.setMonitored(7777, true));
    EXPECT_TRUE(service.isMonitored(7777));
    EXPECT_EQ(monitoredOf(readMonitoredFlags(dbPath), 7777), 1);
}

// 刷新（协议端整表覆写）不得丢失监控状态，含不在群列表中的手动群号
TEST(GroupListServiceTest, RefreshPreservesMonitoredState)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();
    GroupListService service(dbPath, joined);
    service.poll(1000);
    service.setMonitored(8823, true);
    service.setMonitored(7777, true); // 机器人不在该群

    // 模拟换机器人后重拉：只剩 8823 与另一个新群
    joined.list = {{8823, "改名的群", 500}, {5555, "新群", 30}};
    {
        GroupListService reloaded(dbPath, joined);
        reloaded.poll(2000);
        auto entries = reloaded.snapshot();
        const GroupListEntry *kept = findEntry(entries, 8823);
        ASSERT_NE(kept, nullptr);
        EXPECT_EQ(kept->name, "改名的群") << "协议端数据被覆写";
        EXPECT_TRUE(kept->monitored) << "监控状态不被刷新冲掉";
        EXPECT_TRUE(reloaded.isMonitored(7777)) << "不在列表中的手动群号仍受监控";
        EXPECT_FALSE(findEntry(entries, 5555)->monitored);
    }
}

// Issue #37：手动加的群号，同一次运行里刷新过群列表、再重启，监控还在
TEST(GroupListServiceTest, ManualGroupSurvivesRefreshAndRestart)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();
    {
        GroupListService service(dbPath, joined);
        EXPECT_TRUE(service.setMonitored(7777, true));
        EXPECT_NE(findEntry(service.snapshot(), 7777), nullptr) << "面板马上看得到";
        service.poll(1000);
        ASSERT_EQ(service.snapshot().size(), 3U);
        // 旧程序只认缓存里的这一列：换回旧程序也不丢
        EXPECT_EQ(monitoredOf(readMonitoredFlags(dbPath), 7777), 1);
    }
    {
        GroupListService restarted(dbPath, joined);
        EXPECT_TRUE(restarted.isMonitored(7777));
        EXPECT_TRUE(restarted.setMonitored(7777, false));
    }
    GroupListService restarted(dbPath, joined);
    EXPECT_FALSE(restarted.isMonitored(7777));
}

// 旧库只有 group_cache.monitored：第一次打开搬过来。换回旧程序期间开的、关的也并回来；
// 旧程序刷新时丢掉的那一行不代表取消监控
TEST(GroupListServiceTest, MonitoredStateMovesBetweenOldAndNewPrograms)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    ASSERT_TRUE(executeSql(dbPath, "CREATE TABLE group_cache ("
                                   " group_id INTEGER PRIMARY KEY,"
                                   " name TEXT NOT NULL DEFAULT '',"
                                   " member_count INTEGER NOT NULL DEFAULT 0,"
                                   " avatar_url TEXT NOT NULL DEFAULT '',"
                                   " monitored INTEGER NOT NULL DEFAULT 0,"
                                   " refreshed_ts INTEGER NOT NULL DEFAULT 0);"
                                   "INSERT INTO group_cache (group_id, name, monitored) VALUES"
                                   " (8823, '原神交流群', 1), (9001, '闲聊群', 0), (7777, '', 1);"));
    FakeJoinedGroups joined;
    {
        GroupListService service(dbPath, joined);
        EXPECT_EQ(service.monitoredGroups(), (std::vector<std::uint64_t>{7777, 8823}));
    }
    ASSERT_TRUE(executeSql(dbPath, "UPDATE group_cache SET monitored=0 WHERE group_id=8823;"
                                   "UPDATE group_cache SET monitored=1 WHERE group_id=9001;"
                                   "DELETE FROM group_cache WHERE group_id=7777;"));
    GroupListService service(dbPath, joined);
    EXPECT_EQ(service.monitoredGroups(), (std::vector<std::uint64_t>{7777, 9001}));
    EXPECT_NE(findEntry(service.snapshot(), 7777), nullptr) << "面板上还看得到";
}

// 写库中途失败：库和内存都保持原样，刷新过一会儿重试
TEST(GroupListServiceTest, FailedWriteLeavesDatabaseAndMemoryUnchanged)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();
    GroupListService service(dbPath, joined);
    EXPECT_TRUE(service.setMonitored(8823, true));

    // 让 9001 这一行写不进去
    ASSERT_TRUE(executeSql(dbPath, "CREATE TRIGGER reject_group BEFORE INSERT ON group_cache"
                                   " WHEN NEW.group_id = 9001"
                                   " BEGIN SELECT RAISE(ABORT, 'rejected'); END;"));
    service.poll(1000);
    EXPECT_EQ(service.snapshot().size(), 1U);
    const auto flags = readMonitoredFlags(dbPath);
    ASSERT_EQ(flags.size(), 1U) << "整表重写要撤销，不能只剩一半";
    EXPECT_EQ(monitoredOf(flags, 8823), 1);

    EXPECT_FALSE(service.setMonitored(9001, true));
    EXPECT_FALSE(service.isMonitored(9001));

    ASSERT_TRUE(executeSql(dbPath, "DROP TRIGGER reject_group;"));
    service.poll(1000 + 61);
    EXPECT_EQ(service.snapshot().size(), 2U);
    EXPECT_TRUE(service.isMonitored(8823));
    EXPECT_FALSE(service.isMonitored(9001));
}

// 总开关：0/1 入库，默认关闭，重启恢复
TEST(GroupListServiceTest, FeatureSwitchPersistedAsBoolean)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    {
        GroupListService service(dbPath, joined);
        EXPECT_FALSE(service.featureEnabled()) << "默认关闭（无历史状态）";
        EXPECT_TRUE(service.setFeatureEnabled(true));
        EXPECT_TRUE(service.featureEnabled());
    }
    {
        GroupListService service(dbPath, joined);
        EXPECT_TRUE(service.featureEnabled()) << "重启后开关状态从库恢复";
        EXPECT_EQ(readMeta(dbPath, "feature_enabled"), "1");
        EXPECT_TRUE(service.setFeatureEnabled(false));
        EXPECT_FALSE(service.featureEnabled());
    }
    {
        GroupListService service(dbPath, joined);
        EXPECT_FALSE(service.featureEnabled());
        EXPECT_EQ(readMeta(dbPath, "feature_enabled"), "0");
    }
}

// 没拿到与一个群都没有：缓存都不动，也都按失败的冷却重试
TEST(GroupListServiceTest, FailedOrEmptyFetchLeavesTheCacheAlone)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    joined.list = twoGroups();
    GroupListService(dbPath, joined).poll(1000);

    for (const auto &nothing : {std::optional<std::vector<JoinedGroup>>{},
                                std::optional<std::vector<JoinedGroup>>{std::vector<JoinedGroup>{}}})
    {
        SCOPED_TRACE(nothing ? "空列表" : "没拿到");
        joined.list = nothing;
        joined.fetches = 0;
        GroupListService service(dbPath, joined);
        service.poll(2000);
        EXPECT_EQ(service.snapshot().size(), 2U);
        EXPECT_EQ(readMonitoredFlags(dbPath).size(), 2U);
        service.poll(2059);
        EXPECT_EQ(joined.fetches, 1U);
        service.poll(2060);
        EXPECT_EQ(joined.fetches, 2U);
    }
}

// 平台没报的群也有头像：手动加的，以及缓存里丢了、重启时补回来的
TEST(GroupListServiceTest, GroupsThePlatformDidNotReportStillHaveAvatars)
{
    TemporaryDirectory temporaryDirectory;
    const std::string dbPath = temporaryDirectory.path() + "/conversation.db";
    FakeJoinedGroups joined;
    {
        GroupListService service(dbPath, joined);
        ASSERT_TRUE(service.setMonitored(7777, true));
        EXPECT_EQ(service.snapshot().at(0).avatarUrl, "https://avatar.test/7777");
    }
    ASSERT_TRUE(executeSql(dbPath, "DELETE FROM group_cache;"));
    const GroupListService restarted(dbPath, joined);
    ASSERT_EQ(restarted.snapshot().size(), 1U);
    EXPECT_EQ(restarted.snapshot().at(0).avatarUrl, "https://avatar.test/7777");
}

// ---------- OneBot 一侧：get_group_list 的请求与响应 ----------

namespace
{
class FakeApiChannel final : public OneBotApiChannel
{
public:
    OneBotApiResult call(const std::string &action, nlohmann::json params,
                         std::chrono::milliseconds timeout) override
    {
        actions.push_back(action);
        lastParams = std::move(params);
        lastTimeout = timeout;
        return result;
    }

    std::vector<std::string> actions;
    nlohmann::json lastParams;
    std::chrono::milliseconds lastTimeout{0};
    OneBotApiResult result;
};
} // namespace

TEST(OneBotJoinedGroupsTest, AsksOnceAndReadsEachGroup)
{
    FakeApiChannel api;
    api.result.data = nlohmann::json::array({
        {{"group_id", 8823}, {"group_name", "原神交流群"}, {"member_count", 420}},
        {{"group_name", "没有群号"}, {"member_count", 5}},
        {{"group_id", 9001}},
    });
    const auto groups = OneBotJoinedGroups(api).fetch();

    EXPECT_EQ(api.actions, std::vector<std::string>{"get_group_list"});
    EXPECT_EQ(api.lastParams, nlohmann::json::object());
    EXPECT_EQ(api.lastTimeout, std::chrono::seconds(5));
    ASSERT_TRUE(groups.has_value());
    ASSERT_EQ(groups->size(), 2U);
    EXPECT_EQ(groups->at(0).groupId, 8823U);
    EXPECT_EQ(groups->at(0).name, "原神交流群");
    EXPECT_EQ(groups->at(0).memberCount, 420);
    EXPECT_EQ(groups->at(1).groupId, 9001U);
    EXPECT_TRUE(groups->at(1).name.empty());
    EXPECT_EQ(groups->at(1).memberCount, 0);
}

// 没拿到与一个群都没有要分得开
TEST(OneBotJoinedGroupsTest, FailureIsNotAnEmptyList)
{
    const nlohmann::json oneGroup = nlohmann::json::array({{{"group_id", 8823}}});
    FakeApiChannel api;
    OneBotJoinedGroups groups(api);

    api.result.data = oneGroup;
    api.result.networkError = true;
    EXPECT_FALSE(groups.fetch().has_value()) << "网络错误";
    api.result.networkError = false;
    api.result.retcode = 1404;
    EXPECT_FALSE(groups.fetch().has_value()) << "协议端拒绝";
    api.result.retcode = 0;
    for (const nlohmann::json &notAList : {nlohmann::json(nullptr), nlohmann::json{{"group_id", 8823}}})
    {
        api.result.data = notAList;
        EXPECT_FALSE(groups.fetch().has_value()) << notAList.dump();
    }

    api.result.data = nlohmann::json::array();
    const auto none = groups.fetch();
    ASSERT_TRUE(none.has_value());
    EXPECT_TRUE(none->empty());
}

TEST(OneBotJoinedGroupsTest, AvatarAddressIsBuiltFromTheGroupNumber)
{
    FakeApiChannel api;
    EXPECT_EQ(OneBotJoinedGroups(api).avatarUrl(8823), "https://p.qlogo.cn/gh/8823/8823/100");
    EXPECT_TRUE(api.actions.empty()) << "只拼地址，不联网";
}

// 一次至多收 2000 个群，按协议端给的顺序留前面的；认不出的不占名额
TEST(OneBotJoinedGroupsTest, OversizedListKeepsTheFirstRecognizedGroups)
{
    TemporaryDirectory temporaryDirectory;
    FakeApiChannel api;
    api.result.data = nlohmann::json::array({{{"group_name", "没有群号"}}});
    for (int id = 1; id <= 2001; ++id)
        api.result.data.push_back({{"group_id", id}});
    OneBotJoinedGroups joined(api);
    GroupListService service(temporaryDirectory.path() + "/conversation.db", joined);
    service.poll(1000);

    const auto entries = service.snapshot();
    EXPECT_EQ(entries.size(), 2000U);
    EXPECT_NE(findEntry(entries, 2000), nullptr);
    EXPECT_EQ(findEntry(entries, 2001), nullptr);
}

// Issue #21：一个群的字段是 null 或类型不符，不影响这个群的其余字段，更不影响别的群
TEST(OneBotJoinedGroupsTest, NullOrWrongTypedFieldsDoNotDropTheList)
{
    TemporaryDirectory temporaryDirectory;
    FakeApiChannel api;
    api.result.retcode = 0;
    api.result.data = nlohmann::json::array({
        {{"group_id", 8823}, {"group_name", nullptr}, {"member_count", 420}},
        {{"group_id", 9001}, {"group_name", "闲聊群"}, {"member_count", "很多"}},
        {{"group_id", "不是数字"}, {"group_name", "认不出的群"}, {"member_count", 5}},
        {{"group_id", nullptr}},
        nullptr,
    });
    OneBotJoinedGroups joined(api);
    GroupListService service(temporaryDirectory.path() + "/conversation.db", joined);
    service.poll(1000);

    const auto entries = service.snapshot();
    ASSERT_EQ(entries.size(), 2U);
    const GroupListEntry *unnamed = findEntry(entries, 8823);
    ASSERT_NE(unnamed, nullptr) << "群名为 null：群还在";
    EXPECT_TRUE(unnamed->name.empty());
    EXPECT_EQ(unnamed->memberCount, 420);
    const GroupListEntry *uncounted = findEntry(entries, 9001);
    ASSERT_NE(uncounted, nullptr);
    EXPECT_EQ(uncounted->name, "闲聊群");
    EXPECT_EQ(uncounted->memberCount, 0);
}
