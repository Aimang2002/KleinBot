#include <gtest/gtest.h>

#include "utils/FsUtil.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace
{
class TemporaryDirectory
{
public:
    TemporaryDirectory()
    {
        std::string pattern = "/tmp/kleinbot-fsutil-tests-XXXXXX";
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
}

TEST(FsUtilTest, CreatesMissingNestedParentDirectories)
{
    TemporaryDirectory directory;
    ASSERT_FALSE(directory.path().empty());
    const std::string filePath = directory.path() + "/fresh/deploy/db.sqlite";
    utils::ensureParentDirectories(filePath);
    EXPECT_TRUE(std::filesystem::is_directory(directory.path() + "/fresh/deploy"));
}

TEST(FsUtilTest, BareFilenameWithoutParentIsNoOp)
{
    // 无父目录部分：目标是工作目录下的相对路径，不应创建任何东西也不应抛异常
    utils::ensureParentDirectories("kleinbot-fsutil-bare.sqlite");
    SUCCEED();
}

TEST(FsUtilTest, ExistingParentDirectoryIsKeptIntact)
{
    TemporaryDirectory directory;
    ASSERT_FALSE(directory.path().empty());
    const std::string nested = directory.path() + "/existing";
    std::filesystem::create_directories(nested);
    utils::ensureParentDirectories(nested + "/db.sqlite");
    EXPECT_TRUE(std::filesystem::is_directory(nested));
}

TEST(FsUtilTest, AtomicWriteReplacesTheWholeFileAndLeavesNothingElse)
{
    TemporaryDirectory directory;
    const std::string path = directory.path() + "/fresh/note.txt";
    EXPECT_FALSE(utils::writeFileAtomically(path, "很长的旧内容"));
    EXPECT_FALSE(utils::writeFileAtomically(path, "新"));
    std::ostringstream content;
    content << std::ifstream(path).rdbuf();
    EXPECT_EQ(content.str(), "新");
    const std::filesystem::directory_iterator files(directory.path() + "/fresh");
    EXPECT_EQ(std::distance(begin(files), end(files)), 1);
}

TEST(FsUtilTest, AtomicWriteSaysWhichFileFailed)
{
    TemporaryDirectory directory;
    std::ofstream(directory.path() + "/file") << "x";
    const auto error = utils::writeFileAtomically(directory.path() + "/file/note.txt", "新");
    ASSERT_TRUE(error);
    EXPECT_NE(error->path.find("/file/note.txt"), std::string::npos);
    EXPECT_FALSE(error->reason.empty());
}
