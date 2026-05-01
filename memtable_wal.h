// memtable_wal.h
#ifndef MEMTABLE_WAL_H
#define MEMTABLE_WAL_H

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <memory>
#include <fstream>
#include <atomic>
#include <functional>
#include <shared_mutex>

// ====================== Forward Declarations ======================
class CompactionManager;

// ====================== Skip List Implementation ======================

template<typename K, typename V>
struct SkipListNode {
    K key;
    V value;
    bool is_deleted;
    uint64_t sequence;
    std::vector<SkipListNode*> forward;

    SkipListNode(const K& k, const V& v, bool del, uint64_t seq, int level)
        : key(k), value(v), is_deleted(del), sequence(seq), forward(level + 1, nullptr) {}
};

template<typename K, typename V>
class SkipList {
public:
    struct Iterator {
        SkipListNode<K,V>* node;
        explicit Iterator(SkipListNode<K,V>* n) : node(n) {}
        Iterator& operator++() { if(node) node = node->forward[0]; return *this; }
        bool operator!=(const Iterator& other) const { return node != other.node; }
        SkipListNode<K,V>* operator*() const { return node; }
    };

    SkipList(int max_level = 16);
    ~SkipList();

    void put(const K& key, const V& value, bool deleted, uint64_t seq);
    SkipListNode<K,V>* get(const K& key) const;
    Iterator begin() const { return Iterator(head_->forward[0]); }
    Iterator end() const { return Iterator(nullptr); }
    int random_level();

private:
    SkipListNode<K,V>* head_;
    int max_level_;
    int level_;
    mutable std::shared_mutex mu_;
};

// ====================== MemTable ======================

struct KVEntry {
    std::string key;
    std::string value;
    bool deleted;
    uint64_t sequence;
};

class MemTable {
public:
    MemTable(size_t mem_limit);
    ~MemTable();

    // Operations
    void put(const std::string& key, const std::string& value, uint64_t seq);
    void del(const std::string& key, uint64_t seq);
    std::pair<std::string, bool> get(const std::string& key) const;
    std::vector<KVEntry> scan(const std::string& start_key, const std::string& end_key) const;

    // Status
    bool is_full() const { return current_size_ > mem_limit_; }
    size_t size() const { return current_size_; }
    size_t count() const { return count_; }
    void reset_size(size_t s) { current_size_ = s; }
    double usage_ratio() const { return static_cast<double>(current_size_) / static_cast<double>(mem_limit_); }

    // Iteration
    using Iterator = SkipList<std::string, std::string>::Iterator;
    Iterator begin() const { return skiplist_->begin(); }
    Iterator end() const { return skiplist_->end(); }

private:
    size_t calc_entry_size(const std::string& k, const std::string& v) const;

    SkipList<std::string, std::string>* skiplist_;
    size_t mem_limit_;
    size_t current_size_;
    size_t count_;
    mutable std::shared_mutex mu_;
};

// ====================== WAL ======================

enum class OpType : uint8_t {
    Put = 0,
    Delete = 1,
    Batch = 2
};

// ====================== WriteBatch ======================

class WriteBatch {
public:
    WriteBatch() = default;

    void put(const std::string& key, const std::string& value) {
        ops_.push_back(Op{OpType::Put, key, value});
    }
    void del(const std::string& key) {
        ops_.push_back(Op{OpType::Delete, key, std::string()});
    }

    size_t size() const { return ops_.size(); }
    bool empty() const { return ops_.empty(); }
    void clear() { ops_.clear(); }

    struct Op {
        OpType type;
        std::string key;
        std::string value;
    };
    const std::vector<Op>& operations() const { return ops_; }

private:
    std::vector<Op> ops_;
};

class WAL {
public:
    WAL(const std::string& filename);
    ~WAL();

    uint64_t append(OpType op, const std::string& key, const std::string& value);
    uint64_t append_batch(const WriteBatch& batch);
    void fsync();
    void close();

    bool recover(MemTable* memtable);
    static uint64_t get_record_size(OpType op, const std::string& key, const std::string& value);

private:
    struct WALHeader {
        uint64_t sequence;
        uint8_t op_type;
        uint32_t key_len;
        uint32_t value_len;
    };

    static constexpr uint64_t WAL_MAGIC = 0x123456789ABCDEF0ULL;
    static constexpr uint8_t CURRENT_VERSION = 1;

    std::string filename_;
    std::fstream file_;
    uint64_t next_sequence_;
    uint64_t last_sync_pos_;
    std::mutex append_mutex_;
};

// ====================== Storage Engine ======================

class StorageEngine {
public:
    StorageEngine(const std::string& wal_path, size_t memtable_size_limit);
    ~StorageEngine();

    void put(const std::string& key, const std::string& value);
    void del(const std::string& key);
    std::pair<std::string, bool> get(const std::string& key);
    std::vector<KVEntry> scan(const std::string& start_key, const std::string& end_key);
    bool is_memtable_full() const;
    uint64_t next_sequence() { return next_sequence_++; }

    void write(const WriteBatch& batch);
    double usage_ratio() const { return memtable_->usage_ratio(); }

    void set_backpressure_thresholds(double warn_at, double resume_at) {
        backpressure_warn_ratio_ = warn_at;
        backpressure_resume_ratio_ = resume_at;
    }
    double backpressure_warn_ratio() const { return backpressure_warn_ratio_; }
    double backpressure_resume_ratio() const { return backpressure_resume_ratio_; }

    void set_backpressure_active(bool v) { backpressure_active_ = v; }
    bool backpressure_active() const { return backpressure_active_; }

    MemTable* memtable() const { return memtable_; }
    std::atomic<uint64_t> next_sst_seq_{1};
    uint64_t allocate_sst_seq() { return next_sst_seq_.fetch_add(1); }

    MemTable* flush_memtable();
    void set_compaction_manager(CompactionManager* cm) { compaction_manager_ = cm; }
    CompactionManager* compaction_manager_{nullptr};

    std::string execute_query(const std::string& json_plan);

private:
    MemTable* memtable_;
    WAL* wal_;
    uint64_t next_sequence_;
    double backpressure_warn_ratio_{0.8};
    double backpressure_resume_ratio_{0.5};
    bool backpressure_active_{false};
};


#endif // MEMTABLE_WAL_H
