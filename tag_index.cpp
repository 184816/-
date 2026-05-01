// tag_index.cpp
#include "tag_index.h"
#include "sstable.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>

// ====================== Utility ======================

static void write_u32(std::vector<char>& buf, uint32_t val) {
    char b[4];
    b[0] = val & 0xFF;
    b[1] = (val >> 8) & 0xFF;
    b[2] = (val >> 16) & 0xFF;
    b[3] = (val >> 24) & 0xFF;
    buf.insert(buf.end(), b, b + 4);
}

static uint32_t read_u32(const char*& ptr) {
    uint32_t val = static_cast<unsigned char>(ptr[0])
                 | (static_cast<unsigned char>(ptr[1]) << 8)
                 | (static_cast<unsigned char>(ptr[2]) << 16)
                 | (static_cast<unsigned char>(ptr[3]) << 24);
    ptr += 4;
    return val;
}

static void write_str(std::vector<char>& buf, const std::string& s) {
    write_u32(buf, static_cast<uint32_t>(s.size()));
    buf.insert(buf.end(), s.begin(), s.end());
}

static std::string read_str(const char*& ptr) {
    uint32_t len = read_u32(ptr);
    std::string s(ptr, ptr + len);
    ptr += len;
    return s;
}

// ====================== Key Parsing ======================

ParsedKey parse_key(const std::string& key) {
    ParsedKey result;

    // Split by '#'
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < key.size()) {
        size_t pos = key.find('#', start);
        if (pos == std::string::npos) pos = key.size();
        parts.push_back(key.substr(start, pos - start));
        start = pos + 1;
    }

    if (parts.empty()) return result;

    // parts[0] = metric_name
    // parts[1] = timestamp
    // parts[2:] = tag_k1=v1, tag_k2=v2, ...
    result.metric = parts[0];

    if (parts.size() >= 2) {
        result.timestamp = std::stoull(parts[1]);
    }

    // Parse tags (parts[2:]) -> already sorted alphabetically
    for (size_t i = 2; i < parts.size(); i++) {
        const std::string& tag = parts[i];
        size_t eq_pos = tag.find('=');
        if (eq_pos != std::string::npos) {
            std::string k = tag.substr(0, eq_pos);
            std::string v = tag.substr(eq_pos + 1);
            result.tags.emplace_back(k, v);
        }
    }

    // Build prefix: metric#tag_k1=v1#tag_k2=v2... (no timestamp, tags sorted)
    result.prefix = result.metric;
    for (const auto& t : result.tags) {
        result.prefix += "#" + t.first + "=" + t.second;
    }

    return result;
}

std::string extract_key_prefix(const std::string& key) {
    return parse_key(key).prefix;
}

// ====================== TagIndexBuilder ======================

TagIndexBuilder::TagIndexBuilder() {}

TagIndexBuilder::~TagIndexBuilder() {}

std::string TagIndexBuilder::extract_prefix(const std::string& key) {
    return parse_key(key).prefix;
}

std::vector<std::pair<std::string, std::string>> TagIndexBuilder::extract_tags(const std::string& key) {
    return parse_key(key).tags;
}

void TagIndexBuilder::add_key(const std::string& key) {
    if (key.empty()) return;

    ParsedKey pk = parse_key(key);
    if (pk.prefix.empty()) return;

    for (const auto& tag : pk.tags) {
        const std::string& k = tag.first;
        const std::string& v = tag.second;

        // Find or create entry for this tag key+value
        TagIndexBuilderItem* entry = nullptr;
        for (auto& e : tag_entries_) {
            if (e.tag_key == k && e.tag_value == v) {
                entry = &e;
                break;
            }
        }
        if (!entry) {
            tag_entries_.push_back({k, v, std::set<std::string>()});
            entry = &tag_entries_.back();
        }
        entry->prefixes.insert(pk.prefix);
    }
}

size_t TagIndexBuilder::write_to(const std::string& filepath) {
    std::ofstream out(filepath, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!out.is_open()) return 0;

    std::vector<char> buf;
    buf.reserve(4096);

    // Sort entries by (tag_key, tag_value) for binary search on read
    std::sort(tag_entries_.begin(), tag_entries_.end(),
        [](const TagIndexBuilderItem& a, const TagIndexBuilderItem& b) {
            if (a.tag_key != b.tag_key) return a.tag_key < b.tag_key;
            return a.tag_value < b.tag_value;
        });

    // Write header (32 bytes)
    {
        char header[TAGINDEX_HEADER_SIZE] = {0};
        char* p = header;

        uint64_t magic = TAGINDEX_MAGIC;
        memcpy(p, &magic, 8); p += 8;

        uint32_t version = TAGINDEX_VERSION;
        memcpy(p, &version, 4); p += 4;

        uint32_t num_tags = static_cast<uint32_t>(tag_entries_.size());
        memcpy(p, &num_tags, 4); p += 4;

        out.write(header, TAGINDEX_HEADER_SIZE);
        if (!out.good()) return 0;
    }

    // Write each tag entry (already sorted)
    for (const auto& entry : tag_entries_) {
        write_str(buf, entry.tag_key);
        write_str(buf, entry.tag_value);
        write_u32(buf, static_cast<uint32_t>(entry.prefixes.size()));
        for (const std::string& prefix : entry.prefixes) {
            write_str(buf, prefix);
        }

        out.write(buf.data(), buf.size());
        if (!out.good()) return 0;
        buf.clear();
    }

    out.close();
    return tag_entries_.size();
}

// ====================== TagIndexReader ======================

TagIndexReader::TagIndexReader(const std::string& idx_path)
    : idx_path_(idx_path), ok_(false) {
    ok_ = load();
}

TagIndexReader::~TagIndexReader() {}

bool TagIndexReader::load() {
    std::ifstream in(idx_path_, std::ios::binary | std::ios::in);
    if (!in.is_open()) {
        error_ = "Cannot open index file";
        return false;
    }

    // Read header
    char header[TAGINDEX_HEADER_SIZE];
    in.read(header, TAGINDEX_HEADER_SIZE);
    if (!in.good()) {
        error_ = "Cannot read header";
        return false;
    }

    const char* p = header;

    uint64_t magic;
    memcpy(&magic, p, 8); p += 8;
    if (magic != TAGINDEX_MAGIC) {
        error_ = "Invalid magic";
        return false;
    }

    uint32_t version;
    memcpy(&version, p, 4); p += 4;
    if (version != TAGINDEX_VERSION) {
        error_ = "Unsupported version";
        return false;
    }

    uint32_t num_tags;
    memcpy(&num_tags, p, 4); p += 4;

    tags_.clear();
    tags_.reserve(num_tags);

    // Read each tag entry
    for (uint32_t i = 0; i < num_tags; i++) {
        char len_buf[4];

        // tag_key_len + tag_key
        in.read(len_buf, 4);
        if (!in.good()) { error_ = "Cannot read tag_key_len"; return false; }
        const char* lp = len_buf;
        uint32_t tag_key_len = read_u32(lp);

        std::string tag_key(tag_key_len, '\0');
        in.read(&tag_key[0], tag_key_len);
        if (!in.good()) { error_ = "Cannot read tag_key"; return false; }

        // tag_value_len + tag_value
        in.read(len_buf, 4);
        if (!in.good()) { error_ = "Cannot read tag_value_len"; return false; }
        lp = len_buf;
        uint32_t tag_value_len = read_u32(lp);

        std::string tag_value(tag_value_len, '\0');
        in.read(&tag_value[0], tag_value_len);
        if (!in.good()) { error_ = "Cannot read tag_value"; return false; }

        // num_prefixes
        in.read(len_buf, 4);
        if (!in.good()) { error_ = "Cannot read num_prefixes"; return false; }
        lp = len_buf;
        uint32_t num_prefixes = read_u32(lp);

        TagIndexEntry entry;
        entry.tag_key = tag_key;
        entry.tag_value = tag_value;
        entry.prefixes.reserve(num_prefixes);

        // Read prefixes
        for (uint32_t j = 0; j < num_prefixes; j++) {
            in.read(len_buf, 4);
            if (!in.good()) { error_ = "Cannot read prefix_len"; return false; }
            lp = len_buf;
            uint32_t prefix_len = read_u32(lp);

            std::string prefix(prefix_len, '\0');
            in.read(&prefix[0], prefix_len);
            if (!in.good()) { error_ = "Cannot read prefix"; return false; }

            entry.prefixes.push_back(prefix);
        }

        tags_.push_back(std::move(entry));
    }

    in.close();
    return true;
}

int TagIndexReader::find_tag(const std::string& tag_key, const std::string& tag_value) {
    // Binary search: tags_ is sorted by (tag_key, tag_value)
    int lo = 0, hi = static_cast<int>(tags_.size()) - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        const auto& mid_key = tags_[mid].tag_key;
        const auto& mid_val = tags_[mid].tag_value;

        if (mid_key == tag_key && mid_val == tag_value) {
            return mid;
        } else if (mid_key < tag_key || (mid_key == tag_key && mid_val < tag_value)) {
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return -1;
}

bool TagIndexReader::has_tag(const std::string& tag_key, const std::string& tag_value) {
    return find_tag(tag_key, tag_value) >= 0;
}

std::vector<std::string> TagIndexReader::query(
    const std::string& tag_key,
    const std::string& tag_value
) {
    std::vector<std::string> result;
    int idx = find_tag(tag_key, tag_value);
    if (idx < 0) return result;
    return tags_[idx].prefixes;
}

std::vector<std::string> TagIndexReader::query_prefix(
    const std::string& tag_key,
    const std::string& tag_value,
    const std::string& metric_prefix
) {
    std::vector<std::string> result;
    int idx = find_tag(tag_key, tag_value);
    if (idx < 0) return result;

    const auto& prefixes = tags_[idx].prefixes;

    // Binary search for first prefix >= metric_prefix
    auto it = std::lower_bound(prefixes.begin(), prefixes.end(), metric_prefix);

    // Collect all prefixes that start with metric_prefix
    for (; it != prefixes.end(); ++it) {
        if (it->size() < metric_prefix.size() ||
            it->compare(0, metric_prefix.size(), metric_prefix) != 0) {
            break;
        }
        result.push_back(*it);
    }

    return result;
}

// ====================== SSTableReader extensions ======================
//
// match_key_prefix: find all keys starting with a given prefix
// Uses binary search on index block to locate starting position,
// then scans within the block range to collect matching entries.

std::vector<KVEntry> match_key_prefix(SSTableReader* sst, const std::string& prefix) {
    std::vector<KVEntry> result;
    if (!sst || !sst->ok()) return result;

    // Use SSTable index (binary search) to find the starting block efficiently.
    // find_block returns the last block whose first_key <= prefix.
    // We then scan from there, filtering entries by prefix.
    int start_block = sst->find_block(prefix);
    if (start_block < 0) start_block = 0;

    // Scan from prefix onwards; sorted order ensures we stop at range end.
    auto entries = sst->scan(prefix, "");

    for (const auto& e : entries) {
        if (e.key.size() >= prefix.size() &&
            e.key.compare(0, prefix.size(), prefix) == 0) {
            result.push_back(e);
        } else {
            break;  // sorted: past the prefix range
        }
    }

    return result;
}

// ====================== Combination Queries ======================

std::vector<KVEntry> query_by_tag(
    SSTableReader* sst,
    TagIndexReader* tag_idx,
    const std::string& tag_key,
    const std::string& tag_value
) {
    std::vector<KVEntry> result;

    if (!tag_idx->ok()) return result;

    std::vector<std::string> prefixes = tag_idx->query(tag_key, tag_value);

    for (const std::string& prefix : prefixes) {
        auto entries = match_key_prefix(sst, prefix);
        result.insert(result.end(), entries.begin(), entries.end());
    }

    return result;
}

std::vector<KVEntry> query_by_tag_and_metric(
    SSTableReader* sst,
    TagIndexReader* tag_idx,
    const std::string& tag_key,
    const std::string& tag_value,
    const std::string& metric_prefix
) {
    std::vector<KVEntry> result;

    if (!tag_idx->ok()) return result;

    std::vector<std::string> prefixes = tag_idx->query_prefix(tag_key, tag_value, metric_prefix);

    for (const std::string& prefix : prefixes) {
        auto entries = match_key_prefix(sst, prefix);
        result.insert(result.end(), entries.begin(), entries.end());
    }

    return result;
}
