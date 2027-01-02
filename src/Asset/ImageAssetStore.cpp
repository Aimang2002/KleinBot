#include "ImageAssetStore.h"
#include "../Log/Log.h"
#include "../ModelApiCaller/ImageMimeType.h"
#include "../Persistence/SchemaUpgrade.h"
#include "../Persistence/SqliteStatement.h"
#include "../utils/CurlRequestControl.h"
#include "../utils/Utils.hpp"
#include <curl/curl.h>
#include <sqlite3.h>
#include <algorithm>
#include <cctype>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <sstream>
#include <system_error>
#include <utility>

namespace
{
constexpr std::size_t kMaxImageBytes = 20 * 1024 * 1024;
constexpr long kDownloadTimeoutMs = 30000;

std::string base64Decode(std::string input)
{
    const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    // 只用得到低位，高位随左移丢弃；有符号数这样溢出是未定义行为，所以用无符号
    unsigned int value = 0;
    int bits = -8;
    for (unsigned char character : input)
    {
        if (character == '=')
            break;
        const auto position = alphabet.find(character);
        if (position == std::string::npos)
            continue;
        value = (value << 6) + static_cast<unsigned int>(position);
        bits += 6;
        if (bits >= 0)
        {
            output.push_back(static_cast<char>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return output;
}

std::size_t base64Length(std::size_t byteCount)
{
    return (byteCount + 2) / 3 * 4;
}

std::string base64Encode(const std::string &bytes)
{
    const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    result.reserve(base64Length(bytes.size()));
    unsigned int value = 0;
    int bits = -6;
    for (unsigned char character : bytes)
    {
        value = (value << 8) + character;
        bits += 8;
        while (bits >= 0)
        {
            result.push_back(alphabet[(value >> bits) & 0x3F]);
            bits -= 6;
        }
    }
    if (bits > -6)
        result.push_back(alphabet[((value << 8) >> (bits + 8)) & 0x3F]);
    while (result.size() % 4 != 0)
        result.push_back('=');
    return result;
}

// 以文件头为准；文件头认不出时才看别处的说法 claimed（响应头，或库里的旧记录），
// 它说的也不是图片就按 JPEG
std::string mimeTypeOf(const std::string &bytes, const std::string &claimed)
{
    const std::string recognized =
        image_mime::recognize(base64Encode(bytes.substr(0, image_mime::kHeadBytes)));
    if (!recognized.empty())
        return recognized;
    // 响应头可能带参数（"image/bmp; charset=…"），大小写也不固定
    std::string type = utils::trim(claimed.substr(0, claimed.find(';')));
    std::transform(type.begin(), type.end(), type.begin(),
                   [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
    return type.rfind("image/", 0) == 0 ? type : "image/jpeg";
}

std::string readFileHead(const std::string &path)
{
    std::ifstream file(path, std::ios::binary);
    std::string head(image_mime::kHeadBytes, '\0');
    file.read(&head[0], static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(file.gcount()));
    return head;
}

std::string extensionForMime(const std::string &mime)
{
    if (mime.find("png") != std::string::npos)
        return ".png";
    if (mime.find("webp") != std::string::npos)
        return ".webp";
    if (mime.find("gif") != std::string::npos)
        return ".gif";
    return ".jpg";
}

std::string makeAssetId(const std::string &prefix)
{
    std::random_device randomSource;
    std::uniform_int_distribution<uint32_t> distribution;
    std::ostringstream stream;
    stream << prefix << std::hex << std::setfill('0');
    for (int index = 0; index < 4; ++index)
        stream << std::setw(8) << distribution(randomSource);
    return stream.str();
}

ImageAsset readAsset(const SqliteStatement &row)
{
    ImageAsset asset;
    asset.asset_id = row.text(0);
    asset.user_id = static_cast<uint64_t>(row.integer(1));
    asset.source = row.text(2);
    asset.local_path = row.text(3);
    asset.mime_type = row.text(4);
    asset.prompt = row.text(5);
    asset.source_message_id = row.integer(6);
    asset.created_at = row.integer(7);
    return asset;
}

// 读出来要用的图片：以前下载的可能记错了格式，这里按文件头改正，库里的记录不动
ImageAsset readAssetForUse(const SqliteStatement &row)
{
    ImageAsset asset = readAsset(row);
    asset.mime_type = mimeTypeOf(readFileHead(asset.local_path), asset.mime_type);
    return asset;
}

void createTable(sqlite3 *db, const std::string &table)
{
    executeSql(db,
               "CREATE TABLE IF NOT EXISTS " + table + " ("
               " asset_id TEXT PRIMARY KEY,"
               " user_id INTEGER NOT NULL,"
               " source TEXT NOT NULL,"
               " local_path TEXT NOT NULL,"
               " mime_type TEXT NOT NULL,"
               " prompt TEXT NOT NULL DEFAULT '',"
               " source_message_id INTEGER NOT NULL DEFAULT 0,"
               " created_at INTEGER NOT NULL);"
               "CREATE INDEX IF NOT EXISTS idx_" + table + "_user_time "
               "ON " + table + "(user_id, created_at DESC);");
}
}

ImageAssetStore::ImageAssetStore(const std::string &dbPath, const std::string &directory,
                                 std::string tableName, std::string prefix)
    : assetDirectory(directory), table(std::move(tableName)), idPrefix(std::move(prefix))
{
    std::filesystem::create_directories(assetDirectory);
    // 个人库与群库是同一个文件里的两张表，各升各的，所以用表名记版本
    db = openStore(dbPath, table, {[this](sqlite3 *opened) { createTable(opened, table); }}, "图片资源不可用");
}

std::optional<ImageAsset> ImageAssetStore::importFromUrl(uint64_t user_id, const std::string &url,
                                                         int64_t source_message_id)
{
    return importFromUrl(user_id, url, "inbound", "", source_message_id);
}

std::optional<ImageAsset> ImageAssetStore::importFromUrl(uint64_t user_id, const std::string &url,
                                                         const std::string &source,
                                                         const std::string &prompt,
                                                         int64_t source_message_id)
{
    if (url.empty())
        return std::nullopt;

    CURL *curl = curl_easy_init();
    if (curl == nullptr)
        return std::nullopt;

    CurlRequestControl::LimitedBody image(kMaxImageBytes);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    CurlRequestControl::configure(curl, nullptr, kDownloadTimeoutMs, kDownloadTimeoutMs);
    CurlRequestControl::receiveInto(curl, image);
    const CURLcode result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    // 由 libcurl 找这个响应头：头名不分大小写（HTTP/2 里是小写）
    char *contentTypeHeader = nullptr;
    curl_easy_getinfo(curl, CURLINFO_CONTENT_TYPE, &contentTypeHeader);
    const std::string contentType = contentTypeHeader != nullptr ? contentTypeHeader : "";
    curl_easy_cleanup(curl);
    if (image.exceeded)
    {
        LOG_ERROR("图片超过20MB限制，拒绝保存");
        return std::nullopt;
    }
    if (result != CURLE_OK || status >= 400 || image.content.empty())
    {
        LOG_ERROR("图片下载失败：" + std::string(curl_easy_strerror(result)));
        return std::nullopt;
    }
    return saveBytes(user_id, image.content, contentType, source, prompt, source_message_id);
}

std::optional<ImageAsset> ImageAssetStore::saveBase64(uint64_t user_id, const std::string &base64,
                                                      const std::string &source,
                                                      const std::string &prompt,
                                                      int64_t source_message_id)
{
    if (base64.empty())
        return std::nullopt;
    return saveBytes(user_id, base64Decode(base64), "", source, prompt, source_message_id);
}

std::optional<ImageAsset> ImageAssetStore::saveBytes(uint64_t user_id, const std::string &bytes,
                                                    const std::string &claimed_mime_type,
                                                    const std::string &source,
                                                    const std::string &prompt,
                                                    int64_t source_message_id)
{
    if (bytes.empty())
        return std::nullopt;
    if (bytes.size() > kMaxImageBytes)
    {
        LOG_ERROR("图片超过20MB限制，拒绝保存");
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return std::nullopt;

    ImageAsset asset;
    asset.user_id = user_id;
    asset.source = source;
    asset.mime_type = mimeTypeOf(bytes, claimed_mime_type);
    asset.prompt = prompt;
    asset.source_message_id = source_message_id;
    asset.created_at = static_cast<int64_t>(std::time(nullptr));

    constexpr int maxIdAttempts = 16;
    const bool checked = readWhole("查图片编号用过没有", [&]
    {
        for (int attempt = 0; attempt < maxIdAttempts; ++attempt)
        {
            asset.asset_id = makeAssetId(idPrefix);
            asset.local_path = std::filesystem::absolute(
                                   std::filesystem::path(assetDirectory) /
                                   (asset.asset_id + extensionForMime(asset.mime_type)))
                                   .string();
            SqliteStatement used(db, "SELECT 1 FROM " + table + " WHERE asset_id=? LIMIT 1;");
            if (!used.bind(asset.asset_id).next() && !std::filesystem::exists(asset.local_path))
                return;
        }
        asset.asset_id.clear();
    });
    if (!checked)
        return std::nullopt;
    if (asset.asset_id.empty())
    {
        LOG_ERROR("图片资源 ID 连续碰撞，拒绝保存");
        return std::nullopt;
    }

    std::ofstream file(asset.local_path, std::ios::binary);
    if (!file.is_open())
    {
        LOG_ERROR("图片资源文件创建失败：" + asset.local_path);
        return std::nullopt;
    }
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    file.close();

    if (!insertAsset(asset))
    {
        std::filesystem::remove(asset.local_path);
        return std::nullopt;
    }
    return asset;
}

std::string ImageAssetStore::selectPrefix() const
{
    return "SELECT asset_id,user_id,source,local_path,mime_type,prompt,source_message_id,created_at "
           "FROM " + table + " ";
}

bool ImageAssetStore::insertAsset(const ImageAsset &asset)
{
    return writeTogether(db, "登记一张图片", [&]
    {
        SqliteStatement row(db, "INSERT INTO " + table + " "
                                "(asset_id,user_id,source,local_path,mime_type,prompt,source_message_id,created_at) "
                                "VALUES (?,?,?,?,?,?,?,?);");
        row.bind(asset.asset_id, asset.user_id, asset.source, asset.local_path, asset.mime_type, asset.prompt,
                 asset.source_message_id, asset.created_at);
        row.run();
    });
}

std::vector<ImageAsset> ImageAssetStore::query(const std::string &sql, uint64_t user_id,
                                               const std::string &asset_id,
                                               const std::string &source, int limit) const
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return {};
    std::vector<ImageAsset> assets;
    const bool read = readWhole("查图片", [&]
    {
        SqliteStatement rows(db, sql);
        rows.bind(user_id);
        if (sql.find("asset_id=?") != std::string::npos)
            rows.bind(asset_id);
        if (sql.find("source=?") != std::string::npos)
            rows.bind(source);
        if (sql.find("LIMIT ?") != std::string::npos)
            rows.bind(limit);
        while (rows.next())
            assets.push_back(readAssetForUse(rows));
    });
    if (!read)
        return {};
    return assets;
}

std::optional<ImageAsset> ImageAssetStore::find(uint64_t user_id, const std::string &asset_id) const
{
    auto assets = query(selectPrefix() + "WHERE user_id=? AND asset_id=? LIMIT 1;",
                        user_id, asset_id, "", 1);
    return assets.empty() ? std::nullopt : std::optional<ImageAsset>(assets.front());
}

std::optional<ImageAsset> ImageAssetStore::findLatest(uint64_t user_id, const std::string &source) const
{
    auto assets = query(selectPrefix() + "WHERE user_id=? AND source=? "
                        "ORDER BY created_at DESC, rowid DESC LIMIT 1;",
                        user_id, "", source, 1);
    return assets.empty() ? std::nullopt : std::optional<ImageAsset>(assets.front());
}

std::optional<ImageAsset> ImageAssetStore::findLatest(uint64_t user_id) const
{
    auto assets = query(selectPrefix() + "WHERE user_id=? ORDER BY created_at DESC, rowid DESC LIMIT 1;",
                        user_id, "", "", 1);
    return assets.empty() ? std::nullopt : std::optional<ImageAsset>(assets.front());
}

std::optional<ImageAsset> ImageAssetStore::findBySourceMessage(uint64_t user_id,
                                                               int64_t source_message_id) const
{
    if (source_message_id == 0)
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return std::nullopt;
    std::optional<ImageAsset> found;
    readWhole("按消息查图片", [&]
    {
        SqliteStatement row(db, selectPrefix() + "WHERE user_id=? AND source_message_id=? "
                                                 "ORDER BY created_at DESC, rowid DESC LIMIT 1;");
        if (row.bind(user_id, source_message_id).next())
            found = readAssetForUse(row);
    });
    return found;
}

std::optional<ImageAsset> ImageAssetStore::findByLocalPath(uint64_t user_id,
                                                           const std::string &local_path) const
{
    if (local_path.empty())
        return std::nullopt;
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return std::nullopt;
    std::optional<ImageAsset> found;
    readWhole("按路径查图片", [&]
    {
        SqliteStatement row(db, selectPrefix() + "WHERE user_id=? AND local_path=? LIMIT 1;");
        if (row.bind(user_id, local_path).next())
            found = readAssetForUse(row);
    });
    return found;
}

std::vector<ImageAsset> ImageAssetStore::list(uint64_t user_id, const std::string &source, int limit) const
{
    return query(selectPrefix() + "WHERE user_id=? AND source=? "
                 "ORDER BY created_at DESC, rowid DESC LIMIT ?;",
                 user_id, "", source, limit);
}

std::size_t ImageAssetStore::prune(int64_t now, int64_t ttlSeconds, int perOwnerCap)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return 0;
    std::vector<ImageAsset> expired;
    const bool read = readWhole("查过期的图片", [&]
    {
        // TTL 到期的，以及每个 owner 按 created_at 倒序排在 perOwnerCap 之后的
        SqliteStatement rows(db, selectPrefix() +
            "WHERE created_at < ?1 OR asset_id IN ("
            "  SELECT a.asset_id FROM " + table + " a"
            "  WHERE (SELECT COUNT(*) FROM " + table + " b WHERE b.user_id=a.user_id"
            "         AND (b.created_at > a.created_at OR (b.created_at = a.created_at AND b.rowid > a.rowid))) >= ?2);");
        rows.bind(now - ttlSeconds, perOwnerCap);
        while (rows.next())
            expired.push_back(readAsset(rows));
    });
    if (!read)
        return 0;

    std::vector<ImageAsset> removed;
    for (const ImageAsset &asset : expired)
    {
        const bool deleted = writeTogether(db, "清理一张过期的图片", [&]
        { SqliteStatement(db, "DELETE FROM " + table + " WHERE asset_id=?;").bind(asset.asset_id).run(); });
        // 行没删成，文件就留着：下一次清理还找得到它。这时库多半写不进去，剩下的也等下一次
        if (!deleted)
            break;
        removed.push_back(asset);
    }
    removeFiles(removed);
    return removed.size();
}

std::string ImageAssetStore::readBase64(const ImageAsset &asset) const
{
    std::ifstream file(asset.local_path, std::ios::binary);
    if (!file.is_open())
        return {};
    std::error_code unknownSize; // 取不到大小也照样读，只是边读边扩
    const std::uintmax_t size = std::filesystem::file_size(asset.local_path, unknownSize);
    std::string base64;
    if (!unknownSize)
        base64.reserve(base64Length(static_cast<std::size_t>(size)));

    // 读一段编一段，原图不整个进内存。每段是 3 的倍数，只有最后一段才会补“=”
    constexpr std::size_t kPieceBytes = 48 * 1024;
    std::string piece(kPieceBytes, '\0');
    while (file.read(piece.data(), static_cast<std::streamsize>(piece.size())) || file.gcount() > 0)
    {
        piece.resize(static_cast<std::size_t>(file.gcount()));
        base64 += base64Encode(piece);
    }
    return base64;
}

void ImageAssetStore::attachToConversation(uint64_t user_id, const std::string &asset_id,
                                           int64_t message_id)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr || asset_id.empty() || message_id <= 0)
        return;
    writeTogether(db, "把图片挂到会话消息上", [&]
    {
        SqliteStatement(db, "UPDATE " + table + " SET source_message_id=? WHERE user_id=? AND asset_id=?;")
            .bind(message_id, user_id, asset_id)
            .run();
    });
}

void ImageAssetStore::removeFiles(const std::vector<ImageAsset> &assets) const
{
    for (const auto &asset : assets)
    {
        std::error_code error;
        std::filesystem::remove(asset.local_path, error);
    }
}

bool ImageAssetStore::clearUser(uint64_t user_id)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr)
        return false;
    std::vector<ImageAsset> assets;
    // 先查再删放在一起：没查全就删行，漏掉的文件再也找不到了
    const bool removed = writeTogether(db, "清除一个人的图片", [&]
    {
        SqliteStatement rows(db, selectPrefix() + "WHERE user_id=?;");
        rows.bind(user_id);
        while (rows.next())
            assets.push_back(readAsset(rows));
        SqliteStatement(db, "DELETE FROM " + table + " WHERE user_id=?;").bind(user_id).run();
    });
    if (removed)
        removeFiles(assets);
    return removed;
}

void ImageAssetStore::removeByConversationFrom(uint64_t user_id, int64_t first_message_id)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (db == nullptr || first_message_id <= 0)
        return;
    std::vector<ImageAsset> assets;
    const bool removed = writeTogether(db, "撤回对话里的图片", [&]
    {
        SqliteStatement rows(db, selectPrefix() + "WHERE user_id=? AND source_message_id>=?;");
        rows.bind(user_id, first_message_id);
        while (rows.next())
            assets.push_back(readAsset(rows));
        SqliteStatement(db, "DELETE FROM " + table + " WHERE user_id=? AND source_message_id>=?;")
            .bind(user_id, first_message_id)
            .run();
    });
    if (removed)
        removeFiles(assets);
}
