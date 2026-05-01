// tag_index.h
// 倒排索引：标签 → Key 前缀列表
// 用于时序场景，按标签快速定位同一 timeline 的所有数据点
//
// Key 格式：<metric_name>#<timestamp>#<tag_k1=v1>#<tag_k2=v2>#...
// 例如：cpu_usage#1710000000#host=web-01#region=us-east
//
// Tag（标签）：例如 host=web-01，是一个 key=value 对
// Key Prefix（前缀）：去掉 timestamp 后的部分，用于唯一标识一条 timeline
// 例如：cpu_usage#host=web-01#region=us-east
//
// 同一 timeline 下的所有数据点拥有相同的 Key Prefix

#ifndef TAG_INDEX_H
#define TAG_INDEX_H

#include <string>
#include <vector>
#include <map>
#include <set>
#include <fstream>

// Forward declaration to break circular include dependency
class SSTableReader;

// Forward declaration of KVEntry (defined in memtable_wal.h)
struct KVEntry;

constexpr uint64_t TAGINDEX_MAGIC = 0xFEEDFACE12345678ULL;
constexpr uint32_t TAGINDEX_VERSION = 1;
constexpr size_t   TAGINDEX_HEADER_SIZE = 32;

// ====================== TagIndexBuilder ======================
// Define TagIndexBuilder BEFORE including memtable_wal.h
// to avoid MSVC parsing issues

struct TagIndexBuilderItem {
    std::string tag_key;
    std::string tag_value;
    std::set<std::string> prefixes;
};

class TagIndexBuilder {
public:
    TagIndexBuilder();
    ~TagIndexBuilder();

    void add_key(const std::string& key);
    size_t write_to(const std::string& filepath);
    size_t num_tags() const { return tag_entries_.size(); }

private:
    static std::string extract_prefix(const std::string& key);
    static std::vector<std::pair<std::string, std::string>> extract_tags(const std::string& key);

    std::vector<TagIndexBuilderItem> tag_entries_;
};

// Now include memtable_wal.h for KVEntry definition
#include "memtable_wal.h"

// ====================== TagIndexReader ======================

struct TagIndexEntry {
    std::string tag_key;
    std::string tag_value;
    std::vector<std::string> prefixes;
};

class TagIndexReader {
public:
    explicit TagIndexReader(const std::string& idx_path);
    ~TagIndexReader();

    std::vector<std::string> query(const std::string& tag_key, const std::string& tag_value);
    std::vector<std::string> query_prefix(
        const std::string& tag_key,
        const std::string& tag_value,
        const std::string& metric_prefix
    );
    bool has_tag(const std::string& tag_key, const std::string& tag_value);

    bool ok() const { return ok_; }
    std::string error() const { return error_; }

private:
    bool load();
    int find_tag(const std::string& tag_key, const std::string& tag_value);

    std::string idx_path_;
    std::vector<TagIndexEntry> tags_;
    bool ok_;
    std::string error_;
};

// ====================== Utilities ======================

struct ParsedKey {
    std::string metric;
    uint64_t timestamp;
    std::vector<std::pair<std::string, std::string>> tags;
    std::string prefix;
};

ParsedKey parse_key(const std::string& key);
std::string extract_key_prefix(const std::string& key);

// ====================== SSTable prefix match ======================

std::vector<KVEntry> match_key_prefix(SSTableReader* sst, const std::string& prefix);

// ======================组合查询=====================

std::vector<KVEntry> query_by_tag(
    SSTableReader* sst,
    TagIndexReader* tag_idx,
    const std::string& tag_key,
    const std::string& tag_value
);

std::vector<KVEntry> query_by_tag_and_metric(
    SSTableReader* sst,
    TagIndexReader* tag_idx,
    const std::string& tag_key,
    const std::string& tag_value,
    const std::string& metric_prefix
);

#endif // TAG_INDEX_H
