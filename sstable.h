// sstable.h
#ifndef SSTABLE_H
#define SSTABLE_H

#include "memtable_wal.h"
#include <string>
#include <vector>
#include <cstdint>
#include <fstream>
#include <memory>
#include <queue>

// ====================== Bloom Filter ======================

class BloomFilter {
public:
    BloomFilter(size_t expected_keys, double false_positive_rate);
    ~BloomFilter();

    void add(const std::string& key);
    bool might_contain(const std::string& key) const;

    size_t bit_size() const { return bit_size_; }
    size_t hash_count() const { return hash_count_; }

    std::vector<char> to_bytes() const;
    static BloomFilter from_bytes(const char* data, size_t len);

    // Public for loading from bytes
    size_t bit_size_;
    size_t hash_count_;
    std::vector<char> bits_;

private:
    size_t get_bit(size_t idx) const;
    void set_bit(size_t idx);
};

// ====================== SSTable Format ======================
//
// File Layout (all integers are little-endian):
//
// [Data Block 1]           <- 4KB block of sorted KV pairs
// [Data Block 2]           <- ...
// ...
// [Data Block N]
// [Index Block]            <- one entry per data block
// [Bloom Filter]
// [Footer]                 <- 32 bytes, fixed size
//
// Footer Layout (32 bytes):
//   offset_to_index_block   : uint32_t (4 bytes)
//   offset_to_bloom_filter  : uint32_t (4 bytes)
//   num_data_blocks         : uint32_t (4 bytes)
//   num_keys                : uint32_t (4 bytes)
//   data_block_size         : uint32_t (4 bytes)
//   version                 : uint32_t (4 bytes)
//   magic                   : uint64_t (8 bytes)
//
// Index Block Layout:
//   For each data block:
//     first_key_len    : uint32_t
//     first_key        : bytes
//     block_offset     : uint32_t
//     num_entries      : uint32_t
//
// Data Block Layout:
//   For each entry (key strictly ascending within block):
//     key_len          : uint32_t
//     key              : bytes
//     value_len        : uint32_t
//     value            : bytes
//     seq              : uint64_t (sequence number for versioning)
//     deleted          : uint8_t (0 = live, 1 = tombstone)
//   Last 4 bytes: num_entries in this block

constexpr uint32_t SSTABLE_DATA_BLOCK_SIZE = 4096;    // 4KB, optimal for both block I/O and sequential scan
constexpr uint32_t SSTABLE_FOOTER_SIZE = 32;
constexpr uint64_t SSTABLE_MAGIC = 0xDEADBEEF12345678ULL;
constexpr uint32_t SSTABLE_VERSION = 2;  // bumped: entries now include seq

// ====================== SSTableBuilder ======================

struct IndexEntry {
    std::string first_key;
    uint32_t block_offset;
    uint32_t num_entries;
};

class SSTableBuilder {
public:
    SSTableBuilder(const std::string& output_path, uint32_t block_size = SSTABLE_DATA_BLOCK_SIZE);
    ~SSTableBuilder();

    bool build(MemTable::Iterator begin, MemTable::Iterator end);
    bool build(const std::vector<KVEntry>& entries);

    uint32_t num_keys() const { return num_keys_; }
    uint32_t num_blocks() const { return static_cast<uint32_t>(index_entries_.size()); }

private:
    bool flush_data_block();
    bool write_footer(uint32_t index_offset, uint32_t bloom_offset);
    void cleanup_on_error();

    std::string output_path_;
    uint32_t block_size_;
    std::fstream out_file_;
    std::vector<char> current_block_data_;
    std::vector<IndexEntry> index_entries_;
    uint32_t num_keys_;
    size_t current_block_entries_;
    bool owns_file_;
    std::vector<char> bloom_filter_data_;
};

// ====================== SSTableReader ======================

struct SSTableFooter {
    uint32_t offset_to_index_block;
    uint32_t offset_to_bloom_filter;
    uint32_t num_data_blocks;
    uint32_t num_keys;
    uint32_t data_block_size;
    uint32_t version;
    uint64_t magic;
};

struct SSTableIndexEntry {
    std::string first_key;
    uint32_t block_offset;
    uint32_t num_entries;
};

// ====================== SSTable Lazy Iterator ======================
// A lazy iterator that only caches ONE data block at a time.
// When it exhausts the current block, it loads the next block from disk.
// Memory footprint is O(BlockSize) regardless of SSTable size.

class SSTableLazyIterator {
public:
    SSTableLazyIterator(const std::string& sst_path,
                        const std::vector<SSTableIndexEntry>& index,
                        const SSTableFooter& footer);
    ~SSTableLazyIterator();

    // Returns true if there is a valid entry at current position
    bool valid() const { return block_idx_ < index_.size() && entry_pos_ < entries_in_block_.size(); }

    // Current entry
    const KVEntry& entry() const { return entries_in_block_[entry_pos_]; }

    // Advance to next entry. Loads next block when current block is exhausted.
    // Returns true if moved to a valid entry, false if at end.
    bool next();

    // Seek to first entry with key >= target_key.
    // Uses binary search on index, then scans within block.
    void seek(const std::string& target_key);

    // Returns current key
    const std::string& key() const { return entry().key; }

    // Returns current sequence
    uint64_t seq() const { return entry().sequence; }

private:
    bool load_block(int block_idx);
    void parse_block(const char* data, size_t size);

    std::string sst_path_;
    const std::vector<SSTableIndexEntry>& index_;
    const SSTableFooter& footer_;
    std::fstream file_;

    int block_idx_;                        // current block index
    std::vector<KVEntry> entries_in_block_; // cached entries from current block
    size_t entry_pos_;                     // position within entries_in_block_

    std::string error_;
};

// ====================== SSTableReader ======================

class SSTableReader {
public:
    explicit SSTableReader(const std::string& sst_path);
    ~SSTableReader();

    std::pair<std::string, bool> get(const std::string& key);
    std::vector<KVEntry> scan(const std::string& start_key, const std::string& end_key);

    uint32_t size() const { return footer_.num_keys; }
    uint32_t num_blocks() const { return footer_.num_data_blocks; }
    uint32_t block_size() const { return footer_.data_block_size; }

    // Find first block that may contain keys >= prefix (for prefix scan)
    int find_block(const std::string& prefix);

    bool ok() const { return ok_; }
    std::string error() const { return error_; }

    // Create a lazy iterator for use in K-way merge
    SSTableLazyIterator* new_iterator() const;

private:
    friend class SSTableLazyIterator;

    std::vector<char> read_data_block(int block_idx);
    bool load_index_and_bloom();

    std::string sst_path_;
    mutable std::fstream file_;  // mutable for iterator access
    SSTableFooter footer_;
    std::vector<SSTableIndexEntry> index_;
    std::unique_ptr<BloomFilter> bloom_filter_;
    bool ok_;
    std::string error_;
};

// ====================== Compaction ======================

// K-way merge using lazy iterators.
// Each SSTable contributes one lazy iterator (O(BlockSize) memory per SSTable).
// Total memory: O(K * BlockSize).
// Deduplication: keep highest seq per key, skip tombstones.
// If index_output_path is non-empty, also builds a merged TagIndex for the output SSTable.
bool compact_sstables(
    const std::vector<SSTableReader*>& sstables,
    const std::string& output_path,
    const std::string& index_output_path = ""
);

#endif // SSTABLE_H
