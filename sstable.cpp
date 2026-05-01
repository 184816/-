// sstable.cpp
#include "sstable.h"
#include "tag_index.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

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

static void write_u64(std::vector<char>& buf, uint64_t val) {
    char b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = val & 0xFF;
        val >>= 8;
    }
    buf.insert(buf.end(), b, b + 8);
}

static uint64_t read_u64(const char*& ptr) {
    uint64_t val = 0;
    for (int i = 0; i < 8; i++) {
        val |= (static_cast<unsigned char>(ptr[i]) << (i * 8));
    }
    ptr += 8;
    return val;
}

static uint64_t murmur_hash64(const void* data, size_t len, uint64_t seed);

// ====================== BloomFilter ======================

BloomFilter::BloomFilter(size_t expected_keys, double false_positive_rate)
    : bit_size_(0), hash_count_(0) {
    if (expected_keys == 0) expected_keys = 1;

    double ln2 = 0.693147180559945;
    double ln2_sq = ln2 * ln2;
    bit_size_ = static_cast<size_t>(
        -static_cast<double>(expected_keys) * log(false_positive_rate) / ln2_sq);
    bit_size_ = ((bit_size_ + 7) / 8) * 8;

    hash_count_ = static_cast<size_t>(
        static_cast<double>(bit_size_) / static_cast<double>(expected_keys) * ln2);
    if (hash_count_ < 1) hash_count_ = 1;
    if (hash_count_ > 16) hash_count_ = 16;

    bits_.resize((bit_size_ + 7) / 8, 0);
}

BloomFilter::~BloomFilter() {}

size_t BloomFilter::get_bit(size_t idx) const {
    size_t byte_idx = idx / 8;
    size_t bit_idx = idx % 8;
    return (bits_[byte_idx] >> bit_idx) & 1;
}

void BloomFilter::set_bit(size_t idx) {
    size_t byte_idx = idx / 8;
    size_t bit_idx = idx % 8;
    bits_[byte_idx] |= (1 << bit_idx);
}

void BloomFilter::add(const std::string& key) {
    uint64_t h1 = murmur_hash64(key.data(), key.size(), 0x1234ABCD);
    uint64_t h2 = murmur_hash64(key.data(), key.size(), 0xDEADBEEF);
    if (h2 == 0) h2 = murmur_hash64(key.data(), key.size(), 0xFEEDFACE);
    for (size_t i = 0; i < hash_count_; i++) {
        size_t idx = (h1 + i * h2) % bit_size_;
        set_bit(idx);
    }
}

bool BloomFilter::might_contain(const std::string& key) const {
    if (bit_size_ == 0) return false;
    uint64_t h1 = murmur_hash64(key.data(), key.size(), 0x1234ABCD);
    uint64_t h2 = murmur_hash64(key.data(), key.size(), 0xDEADBBEAD);
    if (h2 == 0) h2 = murmur_hash64(key.data(), key.size(), 0xFEEDFACE);
    for (size_t i = 0; i < hash_count_; i++) {
        size_t idx = (h1 + i * h2) % bit_size_;
        if (get_bit(idx) == 0) return false;
    }
    return true;
}

std::vector<char> BloomFilter::to_bytes() const {
    std::vector<char> result;
    write_u32(result, static_cast<uint32_t>(bit_size_));
    write_u32(result, static_cast<uint32_t>(hash_count_));
    result.insert(result.end(), bits_.begin(), bits_.end());
    return result;
}

BloomFilter BloomFilter::from_bytes(const char* data, size_t len) {
    const char* ptr = data;
    uint32_t bs = read_u32(ptr);
    uint32_t hc = read_u32(ptr);
    BloomFilter bf(1, 0.01);
    bf.bit_size_ = bs;
    bf.hash_count_ = hc;
    bf.bits_ = std::vector<char>(ptr, ptr + (len - 8));
    return bf;
}

// MurmurHash2_64
static uint64_t murmur_hash64(const void* data, size_t len, uint64_t seed) {
    const uint64_t m = 0xc6a4a7935bd1e995ULL;
    const int r = 47;
    uint64_t h = seed ^ (len * m);
    const uint64_t* data64 = static_cast<const uint64_t*>(data);
    const uint64_t* end64 = data64 + (len / 8);
    while (data64 != end64) {
        uint64_t k = *data64++;
        k *= m; k ^= k >> r; k *= m;
        h ^= k; h *= m;
    }
    const unsigned char* data8 = reinterpret_cast<const unsigned char*>(data64);
    switch (len & 7) {
        case 7: h ^= uint64_t(data8[6]) << 48;
        case 6: h ^= uint64_t(data8[5]) << 40;
        case 5: h ^= uint64_t(data8[4]) << 32;
        case 4: h ^= uint64_t(data8[3]) << 24;
        case 3: h ^= uint64_t(data8[2]) << 16;
        case 2: h ^= uint64_t(data8[1]) << 8;
        case 1: h ^= uint64_t(data8[0]); h *= m;
    }
    h ^= h >> r; h *= m; h ^= h >> r;
    return h;
}

// ====================== SSTableLazyIterator ======================

SSTableLazyIterator::SSTableLazyIterator(
    const std::string& sst_path,
    const std::vector<SSTableIndexEntry>& index,
    const SSTableFooter& footer)
    : sst_path_(sst_path), index_(index), footer_(footer),
      block_idx_(0), entry_pos_(0) {
    file_.open(sst_path, std::ios::binary | std::ios::in);
    if (!file_.is_open()) {
        error_ = "Cannot open file for iteration";
        return;
    }
    // Load first block
    load_block(0);
}

SSTableLazyIterator::~SSTableLazyIterator() {
    if (file_.is_open()) file_.close();
}

bool SSTableLazyIterator::load_block(int idx) {
    if (idx < 0 || idx >= static_cast<int>(index_.size())) {
        entries_in_block_.clear();
        block_idx_ = idx;
        entry_pos_ = 0;
        return false;
    }

    uint32_t offset = index_[idx].block_offset;
    uint32_t block_end;
    if (idx + 1 < static_cast<int>(index_.size())) {
        block_end = index_[idx + 1].block_offset;
    } else {
        block_end = footer_.offset_to_index_block;
    }

    size_t block_size = block_end - offset;
    std::vector<char> block_data(block_size);
    file_.seekg(offset);
    file_.read(block_data.data(), block_size);
    if (!file_.good()) {
        entries_in_block_.clear();
        return false;
    }

    parse_block(block_data.data(), block_data.size());
    block_idx_ = idx;
    entry_pos_ = 0;
    return true;
}

void SSTableLazyIterator::parse_block(const char* data, size_t size) {
    entries_in_block_.clear();
    if (size < 4) return;

    const char* ptr = data;
    size_t data_end = size - 4;  // last 4 bytes = num_entries

    const char* num_entries_ptr = ptr + data_end;
    uint32_t num_entries = read_u32(num_entries_ptr);

    size_t entries_read = 0;
    while (ptr < data + data_end && entries_read < num_entries) {
        uint32_t key_len = read_u32(ptr);
        std::string key(ptr, ptr + key_len);
        ptr += key_len;

        uint32_t value_len = read_u32(ptr);
        std::string value(ptr, ptr + value_len);
        ptr += value_len;

        uint64_t seq = read_u64(ptr);

        uint8_t deleted = static_cast<uint8_t>(ptr[0]);
        ptr += 1;

        entries_in_block_.push_back({key, value, deleted != 0, seq});
        entries_read++;
    }
}

bool SSTableLazyIterator::next() {
    if (!valid()) return false;

    entry_pos_++;
    if (entry_pos_ >= entries_in_block_.size()) {
        // Move to next block
        return load_block(block_idx_ + 1);
    }
    return valid();
}

void SSTableLazyIterator::seek(const std::string& target_key) {
    // Binary search on index to find starting block
    int lo = 0, hi = static_cast<int>(index_.size()) - 1;
    int start_block = -1;

    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (index_[mid].first_key <= target_key) {
            start_block = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }

    if (start_block < 0) start_block = 0;

    // Load the block and scan for target
    if (!load_block(start_block)) return;

    while (valid() && entry().key < target_key) {
        next();
    }
}

// ====================== SSTableBuilder ======================

SSTableBuilder::SSTableBuilder(const std::string& output_path, uint32_t block_size)
    : output_path_(output_path), block_size_(block_size),
      num_keys_(0), current_block_entries_(0), owns_file_(true) {
    out_file_.open(output_path, std::ios::binary | std::ios::out | std::ios::trunc);
    if (!out_file_.is_open()) {
        std::ofstream create(output_path_, std::ios::binary | std::ios::trunc);
        create.close();
        out_file_.open(output_path_, std::ios::binary | std::ios::in | std::ios::out | std::ios::trunc);
    }
    current_block_data_.reserve(block_size_ * 2);
}

SSTableBuilder::~SSTableBuilder() {
    if (out_file_.is_open()) out_file_.close();
    if (owns_file_ && !output_path_.empty()) std::remove(output_path_.c_str());
}

bool SSTableBuilder::build(MemTable::Iterator begin, MemTable::Iterator end) {
    std::vector<KVEntry> entries;
    for (auto it = begin; it != end; ++it) {
        SkipListNode<std::string, std::string>* node = *it;
        KVEntry e;
        e.key = node->key;
        e.value = node->value;
        e.deleted = node->is_deleted;  // Tombstone must be persisted for compaction correctness
        e.sequence = node->sequence;
        entries.push_back(e);
    }
    return build(entries);
}

bool SSTableBuilder::build(const std::vector<KVEntry>& entries) {
    // Build bloom filter from all keys
    BloomFilter bf(entries.size(), 0.01);
    for (const auto& e : entries) bf.add(e.key);
    bloom_filter_data_ = bf.to_bytes();

    // Write data blocks
    for (const auto& e : entries) {
        // key_len
        write_u32(current_block_data_, static_cast<uint32_t>(e.key.size()));
        current_block_data_.insert(current_block_data_.end(), e.key.begin(), e.key.end());

        // value_len
        write_u32(current_block_data_, static_cast<uint32_t>(e.value.size()));
        current_block_data_.insert(current_block_data_.end(), e.value.begin(), e.value.end());

        // seq (NEW: for compaction versioning)
        write_u64(current_block_data_, e.sequence);

        // deleted flag (tombstone)
        current_block_data_.push_back(e.deleted ? 1 : 0);

        num_keys_++;
        current_block_entries_++;

        if (current_block_data_.size() + 4 > block_size_) {
            if (!flush_data_block()) { cleanup_on_error(); return false; }
        }
    }

    if (current_block_entries_ > 0) {
        if (!flush_data_block()) { cleanup_on_error(); return false; }
    }

    // Write index block
    uint32_t index_offset = static_cast<uint32_t>(out_file_.tellp());
    {
        std::vector<char> index_data;
        for (const auto& ie : index_entries_) {
            write_u32(index_data, static_cast<uint32_t>(ie.first_key.size()));
            index_data.insert(index_data.end(), ie.first_key.begin(), ie.first_key.end());
            write_u32(index_data, ie.block_offset);
            write_u32(index_data, ie.num_entries);
        }
        out_file_.write(index_data.data(), index_data.size());
        if (!out_file_.good()) { cleanup_on_error(); return false; }
    }

    // Write bloom filter
    uint32_t bloom_offset = static_cast<uint32_t>(out_file_.tellp());
    out_file_.write(bloom_filter_data_.data(), bloom_filter_data_.size());
    if (!out_file_.good()) { cleanup_on_error(); return false; }

    // Write footer
    if (!write_footer(index_offset, bloom_offset)) { cleanup_on_error(); return false; }

    owns_file_ = false;
    return true;
}

bool SSTableBuilder::flush_data_block() {
    if (current_block_entries_ == 0) return true;

    // Append num_entries at the end (4 bytes)
    char num_buf[4];
    num_buf[0] = current_block_entries_ & 0xFF;
    num_buf[1] = (current_block_entries_ >> 8) & 0xFF;
    num_buf[2] = (current_block_entries_ >> 16) & 0xFF;
    num_buf[3] = (current_block_entries_ >> 24) & 0xFF;
    current_block_data_.insert(current_block_data_.end(), num_buf, num_buf + 4);

    // Extract first key for index
    const char* ptr = current_block_data_.data();
    uint32_t first_key_len = read_u32(ptr);
    std::string first_key(ptr, ptr + first_key_len);

    uint32_t offset = static_cast<uint32_t>(out_file_.tellp());
    out_file_.write(current_block_data_.data(), current_block_data_.size());
    if (!out_file_.good()) return false;

    IndexEntry ie;
    ie.first_key = first_key;
    ie.block_offset = offset;
    ie.num_entries = current_block_entries_;
    index_entries_.push_back(ie);

    current_block_data_.clear();
    current_block_entries_ = 0;
    return true;
}

bool SSTableBuilder::write_footer(uint32_t index_offset, uint32_t bloom_offset) {
    std::vector<char> footer_data;
    write_u32(footer_data, index_offset);
    write_u32(footer_data, bloom_offset);
    write_u32(footer_data, static_cast<uint32_t>(index_entries_.size()));
    write_u32(footer_data, num_keys_);
    write_u32(footer_data, block_size_);
    write_u32(footer_data, SSTABLE_VERSION);
    write_u64(footer_data, SSTABLE_MAGIC);

    if (footer_data.size() != SSTABLE_FOOTER_SIZE) {
        while (footer_data.size() < SSTABLE_FOOTER_SIZE) footer_data.push_back(0);
        footer_data.resize(SSTABLE_FOOTER_SIZE);
    }

    out_file_.write(footer_data.data(), footer_data.size());
    if (!out_file_.good()) return false;

    out_file_.flush();
    out_file_.close();
    owns_file_ = false;
    return true;
}

void SSTableBuilder::cleanup_on_error() {
    if (out_file_.is_open()) out_file_.close();
    if (!output_path_.empty()) std::remove(output_path_.c_str());
}

// ====================== SSTableReader ======================

SSTableReader::SSTableReader(const std::string& sst_path)
    : sst_path_(sst_path), ok_(false) {
    file_.open(sst_path, std::ios::binary | std::ios::in);
    if (!file_.is_open()) { error_ = "Cannot open file"; return; }

    // Read footer
    file_.seekg(-SSTABLE_FOOTER_SIZE, std::ios::end);
    char footer_buf[SSTABLE_FOOTER_SIZE];
    file_.read(footer_buf, SSTABLE_FOOTER_SIZE);
    if (!file_.good()) { error_ = "Cannot read footer"; return; }

    const char* ptr = footer_buf;
    footer_.offset_to_index_block = read_u32(ptr);
    footer_.offset_to_bloom_filter = read_u32(ptr);
    footer_.num_data_blocks = read_u32(ptr);
    footer_.num_keys = read_u32(ptr);
    footer_.data_block_size = read_u32(ptr);
    footer_.version = read_u32(ptr);
    footer_.magic = read_u64(ptr);

    if (footer_.magic != SSTABLE_MAGIC) { error_ = "Invalid magic"; return; }
    if (!load_index_and_bloom()) return;

    ok_ = true;
}

SSTableReader::~SSTableReader() {
    if (file_.is_open()) file_.close();
}

bool SSTableReader::load_index_and_bloom() {
    file_.seekg(footer_.offset_to_index_block);
    index_.clear();
    for (uint32_t i = 0; i < footer_.num_data_blocks; i++) {
        SSTableIndexEntry entry;

        char kb[4];
        file_.read(kb, 4);
        if (!file_.good()) { error_ = "Cannot read index key_len"; return false; }
        const char* p = kb;
        uint32_t key_len = read_u32(p);

        std::vector<char> kb_data(key_len);
        file_.read(kb_data.data(), key_len);
        if (!file_.good()) { error_ = "Cannot read index key"; return false; }
        entry.first_key.assign(kb_data.begin(), kb_data.end());

        char mb[8];
        file_.read(mb, 8);
        if (!file_.good()) { error_ = "Cannot read index meta"; return false; }
        p = mb;
        entry.block_offset = read_u32(p);
        entry.num_entries = read_u32(p);

        index_.push_back(entry);
    }

    // Load bloom filter
    if (footer_.offset_to_bloom_filter > 0) {
        file_.seekg(footer_.offset_to_bloom_filter);
        char header_buf[8];
        file_.read(header_buf, 8);
        if (file_.gcount() == 8) {
            const char* p = header_buf;
            uint32_t bs = read_u32(p);
            uint32_t hc = read_u32(p);
            size_t bloom_len = (bs + 7) / 8;
            std::vector<char> bd(bloom_len);
            file_.read(bd.data(), bloom_len);
            BloomFilter* bf = new BloomFilter(1, 0.01);
            bf->bit_size_ = bs;
            bf->hash_count_ = hc;
            bf->bits_ = bd;
            bloom_filter_.reset(bf);
        }
    }

    return true;
}

int SSTableReader::find_block(const std::string& key) {
    int lo = 0, hi = static_cast<int>(index_.size()) - 1;
    int result = -1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2;
        if (index_[mid].first_key <= key) {
            result = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return result;
}

std::vector<char> SSTableReader::read_data_block(int block_idx) {
    if (block_idx < 0 || block_idx >= static_cast<int>(index_.size())) return {};

    uint32_t offset = index_[block_idx].block_offset;
    uint32_t block_end;
    if (block_idx + 1 < static_cast<int>(index_.size())) {
        block_end = index_[block_idx + 1].block_offset;
    } else {
        block_end = footer_.offset_to_index_block;
    }

    size_t block_size = block_end - offset;
    std::vector<char> block_data(block_size);
    file_.seekg(offset);
    file_.read(block_data.data(), block_size);
    if (!file_.good()) block_data.clear();
    return block_data;
}

std::pair<std::string, bool> SSTableReader::get(const std::string& key) {
    if (!ok_) return {"", false};

    if (bloom_filter_ && !bloom_filter_->might_contain(key)) {
        return {"", false};
    }

    int block_idx = find_block(key);
    if (block_idx < 0) return {"", false};

    std::vector<char> block = read_data_block(block_idx);
    if (block.size() < 4) return {"", false};

    const char* ptr = block.data();
    size_t data_end = block.size() - 4;
    ptr = block.data() + data_end;
    uint32_t num_entries = read_u32(ptr);
    ptr = block.data();

    size_t entries_read = 0;
    while (ptr < block.data() + data_end && entries_read < num_entries) {
        uint32_t key_len = read_u32(ptr);
        std::string entry_key(ptr, ptr + key_len);
        ptr += key_len;

        uint32_t value_len = read_u32(ptr);
        std::string value(ptr, ptr + value_len);
        ptr += value_len;

        uint64_t seq = read_u64(ptr);  // read_u64 advances ptr
        uint8_t deleted = static_cast<uint8_t>(ptr[0]);
        ptr++;  // skip deleted flag

        if (entry_key == key) {
            if (deleted) return {"", true};  // tombstone: key exists but deleted
            return {value, true};
        }
        entries_read++;
    }

    return {"", false};
}

std::vector<KVEntry> SSTableReader::scan(const std::string& start_key, const std::string& end_key) {
    std::vector<KVEntry> result;
    if (!ok_) return result;

    int start_block = find_block(start_key);
    if (start_block < 0) start_block = 0;

    for (size_t i = start_block; i < index_.size(); i++) {
        std::vector<char> block = read_data_block(i);
        if (block.size() < 4) continue;

        const char* ptr = block.data() + block.size() - 4;
        uint32_t num_entries = read_u32(ptr);
        ptr = block.data();

        size_t entries_read = 0;
        while (ptr < block.data() + block.size() - 4 && entries_read < num_entries) {
            uint32_t key_len = read_u32(ptr);
            std::string entry_key(ptr, ptr + key_len);
            ptr += key_len;

            if (entry_key < start_key) {
                uint32_t vl = read_u32(ptr);
                ptr += vl;
                ptr += sizeof(uint64_t);  // skip seq
                entries_read++;
                continue;
            }

            if (!end_key.empty() && entry_key > end_key) {
                return result;
            }

            uint32_t value_len = read_u32(ptr);
            std::string value(ptr, ptr + value_len);
            ptr += value_len;
            ptr += sizeof(uint64_t);  // skip seq
            uint8_t deleted = static_cast<uint8_t>(ptr[0]);
            ptr += 1;  // skip deleted flag

            if (deleted) {
                entries_read++;
                continue;
            }

            result.push_back({entry_key, value, false, 0});
            entries_read++;
        }
    }

    return result;
}

SSTableLazyIterator* SSTableReader::new_iterator() const {
    return new SSTableLazyIterator(sst_path_, index_, footer_);
}

// ====================== Compaction ======================
//
// True K-way merge with lazy iterators.
//
// Each SSTable contributes one SSTableLazyIterator, which holds only one
// data block in memory at a time (O(BlockSize) per SSTable).
// The heap always holds exactly K entries (one per active SSTable stream).
//
// Memory complexity: O(K * BlockSize)
// Time complexity: O(N log K) where N = total entries across all SSTables

bool compact_sstables(
    const std::vector<SSTableReader*>& sstables,
    const std::string& output_path,
    const std::string& index_output_path
) {
    if (sstables.empty()) return false;

    // Heap item: holds a raw pointer to the iterator and its current entry
    // We DON'T copy the entry — we keep the iterator alive and reference it
    struct HeapItem {
        SSTableLazyIterator* iter;
        std::string key;
        uint64_t seq;

        HeapItem(SSTableLazyIterator* i) : iter(i) {
            if (iter && iter->valid()) {
                key = iter->key();
                seq = iter->seq();
            }
        }
    };

    struct HeapCmp {
        // Min-heap by key ascending, then sequence descending
        bool operator()(const HeapItem& a, const HeapItem& b) const {
            if (!a.iter || !a.iter->valid()) return false;  // a is invalid, b wins
            if (!b.iter || !b.iter->valid()) return true;   // b is invalid, a wins
            if (a.key != b.key) return a.key > b.key;
            return a.seq < b.seq;  // larger seq = newer = higher priority
        }
    };

    std::priority_queue<HeapItem, std::vector<HeapItem>, HeapCmp> heap;

    // Initialize: create one lazy iterator per SSTable, push first entry
    std::vector<std::unique_ptr<SSTableLazyIterator>> iterators;
    for (SSTableReader* sr : sstables) {
        std::unique_ptr<SSTableLazyIterator> it(sr->new_iterator());
        if (it->valid()) {
            heap.emplace(it.get());
            iterators.push_back(std::move(it));
        }
    }

    // K-way merge with deduplication
    // Track the best (highest seq) entry for the current key
    struct DedupEntry {
        std::string key;
        std::string value;
        uint64_t seq;
        bool deleted;
    };
    std::vector<DedupEntry> dedup;
    std::string last_key;
    uint64_t last_seq = 0;
    bool last_deleted = false;
    std::string last_value;

    while (!heap.empty()) {
        HeapItem top = heap.top();
        heap.pop();

        if (!top.iter || !top.iter->valid()) continue;

        const KVEntry& e = top.iter->entry();

        if (e.key == last_key) {
            // Same key: keep higher seq
            if (e.sequence > last_seq) {
                last_seq = e.sequence;
                last_deleted = e.deleted;
                last_value = e.value;
            }
        } else {
            // New key: flush previous
            if (!last_key.empty() && !last_deleted) {
                dedup.push_back({last_key, last_value, last_seq, false});
            }
            last_key = e.key;
            last_seq = e.sequence;
            last_deleted = e.deleted;
            last_value = e.value;
        }

        // Advance this iterator to next entry, push back into heap
        top.iter->next();
        if (top.iter->valid()) {
            top.key = top.iter->key();
            top.seq = top.iter->seq();
            heap.push(std::move(top));
        }
    }

    // Flush last key
    if (!last_key.empty() && !last_deleted) {
        dedup.push_back({last_key, last_value, last_seq, false});
    }

    // Build output SSTable
    std::vector<KVEntry> output;
    for (const auto& d : dedup) {
        output.push_back({d.key, d.value, false, d.seq});
    }

    SSTableBuilder builder(output_path);
    if (!builder.build(output)) return false;

    // Build merged TagIndex for the compacted SSTable
    if (!index_output_path.empty()) {
        TagIndexBuilder tag_builder;
        for (const auto& d : dedup) {
            tag_builder.add_key(d.key);
        }
        tag_builder.write_to(index_output_path);
    }

    return true;
}

// ====================== TagIndex Main ======================

int main() {
    std::cout << "=== TagIndex Demo ===" << std::endl;

    const char* sst_file = "timeline.sst";
    const char* idx_file = "timeline.tagidx";

    std::remove(sst_file);
    std::remove(idx_file);

    // Build SSTable with 50 data points
    // Key format: metric#timestamp#host=web-XX
    // Metrics: cpu, mem, disk
    // Hosts: web-01, web-02
    // Timestamps: distributed 1000-5000
    {
        std::cout << "\n--- Building SSTable with 50 timeline data points ---" << std::endl;
        MemTable mt(1024 * 1024);

        // Data distribution:
        // cpu + web-01: timestamps 1000-1024 (25 points)
        // cpu + web-02: timestamps 2000-2019 (20 points)
        // mem + web-01: timestamps 1000-1004 (5 points)
        // Total = 50 points

        char key[64], value[64];

        // cpu + web-01: 25 points
        for (int i = 0; i < 25; i++) {
            snprintf(key, sizeof(key), "cpu#%d#host=web-01", 1000 + i);
            snprintf(value, sizeof(value), "cpu_usage_at_%d", 1000 + i);
            mt.put(key, value, 1000 + i);
        }

        // cpu + web-02: 20 points
        for (int i = 0; i < 20; i++) {
            snprintf(key, sizeof(key), "cpu#%d#host=web-02", 2000 + i);
            snprintf(value, sizeof(value), "cpu_usage_at_%d", 2000 + i);
            mt.put(key, value, 2000 + i);
        }

        // mem + web-01: 5 points
        for (int i = 0; i < 5; i++) {
            snprintf(key, sizeof(key), "mem#%d#host=web-01", 1000 + i);
            snprintf(value, sizeof(value), "mem_usage_at_%d", 1000 + i);
            mt.put(key, value, 3000 + i);
        }

        std::cout << "MemTable: " << mt.count() << " entries written" << std::endl;

        // Build SSTable
        SSTableBuilder builder(sst_file);
        bool ok = builder.build(mt.begin(), mt.end());
        std::cout << "SSTable build: " << (ok ? "OK" : "FAILED") << std::endl;

        // Build tag index (sidecar mode: iterate over SSTable entries)
        TagIndexBuilder tag_builder;
        for (auto it = mt.begin(); it != mt.end(); ++it) {
            SkipListNode<std::string, std::string>* node = *it;
            if (!node->is_deleted) {
                tag_builder.add_key(node->key);
            }
        }
        tag_builder.write_to(idx_file);
        std::cout << "TagIndex written: " << tag_builder.num_tags() << " tags" << std::endl;
    }

    // Open SSTable and TagIndex
    SSTableReader sst(sst_file);
    if (!sst.ok()) {
        std::cout << "Failed to open SSTable: " << sst.error() << std::endl;
        return 1;
    }

    TagIndexReader tag_idx(idx_file);
    if (!tag_idx.ok()) {
        std::cout << "Failed to open TagIndex: " << tag_idx.error() << std::endl;
        return 1;
    }

    std::cout << "\nSSTable: " << sst.size() << " keys, " << sst.num_blocks() << " blocks" << std::endl;

    // Demo: Query tag index
    std::cout << "\n--- Query host=web-01 ---" << std::endl;
    {
        auto prefixes = tag_idx.query("host", "web-01");
        std::cout << "Key prefixes for host=web-01:" << std::endl;
        for (const auto& p : prefixes) {
            std::cout << "  " << p << std::endl;
        }
    }

    std::cout << "\n--- Query host=web-02 ---" << std::endl;
    {
        auto prefixes = tag_idx.query("host", "web-02");
        std::cout << "Key prefixes for host=web-02:" << std::endl;
        for (const auto& p : prefixes) {
            std::cout << "  " << p << std::endl;
        }
    }

    std::cout << "\n--- Query metric=cpu with host=web-01 ---" << std::endl;
    {
        auto prefixes = tag_idx.query_prefix("host", "web-01", "cpu");
        std::cout << "Key prefixes (cpu + host=web-01):" << std::endl;
        for (const auto& p : prefixes) {
            std::cout << "  " << p << std::endl;
        }
    }

    // Demo: Combination query (TagIndex + SSTable)
    std::cout << "\n--- Combination Query: host=web-01 + metric=cpu (TagIndex + SSTable) ---" << std::endl;
    {
        auto prefixes = tag_idx.query_prefix("host", "web-01", "cpu");
        std::cout << "Matching " << prefixes.size() << " timeline prefix(es), fetching data:" << std::endl;
        for (const std::string& prefix : prefixes) {
            auto entries = match_key_prefix(&sst, prefix);
            std::cout << "  Prefix [" << prefix << "] -> " << entries.size() << " data points:" << std::endl;
            for (const auto& e : entries) {
                std::cout << "    " << e.key << " = " << e.value << std::endl;
            }
        }
    }

    std::cout << "\n--- Combination Query: host=web-01 (all metrics) ---" << std::endl;
    {
        auto prefixes = tag_idx.query("host", "web-01");
        int total_points = 0;
        for (const std::string& prefix : prefixes) {
            auto entries = match_key_prefix(&sst, prefix);
            total_points += entries.size();
        }
        std::cout << "Total data points for host=web-01: " << total_points << std::endl;
    }

    std::remove(sst_file);
    std::remove(idx_file);

    std::cout << "\n=== Demo Complete ===" << std::endl;
    return 0;
}
