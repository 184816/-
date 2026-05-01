// memtable_wal.cpp
#include "memtable_wal.h"
#include "query_operator.h"
#include "platform.h"

#include <iostream>
#include <random>
#include <algorithm>
#include <cassert>

// ====================== Skip List Implementation ======================

template<typename K, typename V>
SkipList<K,V>::SkipList(int max_level) : max_level_(max_level), level_(0) {
    head_ = new SkipListNode<K,V>(K(), V(), false, 0, max_level);
}

template<typename K, typename V>
SkipList<K,V>::~SkipList() {
    SkipListNode<K,V>* cur = head_;
    while (cur) {
        SkipListNode<K,V>* next = cur->forward[0];
        delete cur;
        cur = next;
    }
}

template<typename K, typename V>
int SkipList<K,V>::random_level() {
    static std::random_device rd;
    static std::mt19937 rng(rd());
    static std::bernoulli_distribution dist(0.5);
    int level = 0;
    while (level < max_level_ && dist(rng)) level++;
    return level;
}

template<typename K, typename V>
void SkipList<K,V>::put(const K& key, const V& value, bool deleted, uint64_t seq) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    std::vector<SkipListNode<K,V>*> update(max_level_ + 1, nullptr);
    SkipListNode<K,V>* cur = head_;

    for (int i = level_; i >= 0; i--) {
        while (cur->forward[i] && cur->forward[i]->key < key) {
            cur = cur->forward[i];
        }
        update[i] = cur;
    }
    cur = cur->forward[0];

    if (cur && cur->key == key) {
        cur->value = value;
        cur->is_deleted = deleted;
        cur->sequence = seq;
        return;
    }

    int new_level = random_level();
    if (new_level > level_) {
        for (int i = level_ + 1; i <= new_level; i++) {
            update[i] = head_;
        }
        level_ = new_level;
    }

    SkipListNode<K,V>* new_node = new SkipListNode<K,V>(key, value, deleted, seq, new_level);
    for (int i = 0; i <= new_level; i++) {
        new_node->forward[i] = update[i]->forward[i];
        update[i]->forward[i] = new_node;
    }
}

template<typename K, typename V>
SkipListNode<K,V>* SkipList<K,V>::get(const K& key) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    SkipListNode<K,V>* cur = head_;
    for (int i = level_; i >= 0; i--) {
        while (cur->forward[i] && cur->forward[i]->key < key) {
            cur = cur->forward[i];
        }
    }
    cur = cur->forward[0];
    if (cur && cur->key == key) {
        return cur;
    }
    return nullptr;
}

// ====================== MemTable Implementation ======================

MemTable::MemTable(size_t mem_limit)
    : mem_limit_(mem_limit), current_size_(0), count_(0) {
    skiplist_ = new SkipList<std::string, std::string>(16);
}

MemTable::~MemTable() {
    delete skiplist_;
}

size_t MemTable::calc_entry_size(const std::string& k, const std::string& v) const {
    return k.size() + v.size() + 24;
}

void MemTable::put(const std::string& key, const std::string& value, uint64_t seq) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    size_t old_entry_size = 0;
    SkipListNode<std::string, std::string>* existing = skiplist_->get(key);
    if (existing) {
        old_entry_size = calc_entry_size(existing->key, existing->value);
    }

    size_t new_entry_size = calc_entry_size(key, value);

    if (!existing) {
        current_size_ += new_entry_size;
        count_++;
    } else {
        current_size_ += (new_entry_size > old_entry_size) ?
                         (new_entry_size - old_entry_size) : 0;
    }

    skiplist_->put(key, value, false, seq);
}

void MemTable::del(const std::string& key, uint64_t seq) {
    std::unique_lock<std::shared_mutex> lock(mu_);
    SkipListNode<std::string, std::string>* existing = skiplist_->get(key);
    if (existing) {
        skiplist_->put(key, existing->value, true, seq);
    } else {
        size_t entry_size = calc_entry_size(key, "");
        current_size_ += entry_size;
        count_++;
        skiplist_->put(key, "", true, seq);
    }
}

std::pair<std::string, bool> MemTable::get(const std::string& key) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    SkipListNode<std::string, std::string>* node = skiplist_->get(key);
    if (!node) {
        return {"", false};
    }
    if (node->is_deleted) {
        return {"", true};
    }
    return {node->value, true};
}

std::vector<KVEntry> MemTable::scan(const std::string& start_key, const std::string& end_key) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    std::vector<KVEntry> result;
    for (auto it = skiplist_->begin(); it != skiplist_->end(); ++it) {
        SkipListNode<std::string, std::string>* node = *it;
        if (node->key >= start_key && (end_key.empty() || node->key <= end_key)) {
            if (!node->is_deleted) {
                result.push_back({node->key, node->value, false, node->sequence});
            }
        }
        if (!end_key.empty() && node->key > end_key) {
            break;
        }
    }
    return result;
}

// ====================== WAL Implementation ======================

WAL::WAL(const std::string& filename)
    : filename_(filename), next_sequence_(1), last_sync_pos_(0) {
    // Check if file exists first
    std::ifstream test(filename, std::ios::binary);
    bool file_exists = test.is_open() && test.peek() != std::ifstream::traits_type::eof();
    test.close();

    if (file_exists) {
        // Open existing file for read/write, preserve contents
        file_.open(filename, std::ios::binary | std::ios::in | std::ios::out);
    } else {
        // Create new file
        std::ofstream create(filename, std::ios::binary | std::ios::trunc);
        create.close();
        file_.open(filename, std::ios::binary | std::ios::in | std::ios::out);
    }
}

WAL::~WAL() {
    if (file_.is_open()) {
        fsync();
        file_.close();
    }
}

uint64_t WAL::append(OpType op, const std::string& key, const std::string& value) {
    std::lock_guard<std::mutex> lock(append_mutex_);
    if (!file_.is_open()) {
        file_.open(filename_, std::ios::binary | std::ios::in | std::ios::out);
    }

    file_.seekp(0, std::ios::end);

    uint64_t seq = next_sequence_++;
    uint32_t key_len = static_cast<uint32_t>(key.size());
    uint32_t value_len = static_cast<uint32_t>(value.size());
    uint8_t op_type = static_cast<uint8_t>(op);

    file_.write(reinterpret_cast<const char*>(&seq), sizeof(seq));
    file_.write(reinterpret_cast<const char*>(&op_type), sizeof(op_type));
    file_.write(reinterpret_cast<const char*>(&key_len), sizeof(key_len));
    file_.write(key.c_str(), key_len);
    file_.write(reinterpret_cast<const char*>(&value_len), sizeof(value_len));
    if (value_len > 0) {
        file_.write(value.c_str(), value_len);
    }

    return seq;
}

uint64_t WAL::append_batch(const WriteBatch& batch) {
    std::lock_guard<std::mutex> lock(append_mutex_);
    if (!file_.is_open()) {
        file_.open(filename_, std::ios::binary | std::ios::in | std::ios::out);
    }

    file_.seekp(0, std::ios::end);

    uint64_t seq = next_sequence_++;
    uint8_t op_type = static_cast<uint8_t>(OpType::Batch);
    uint32_t batch_count = static_cast<uint32_t>(batch.size());

    file_.write(reinterpret_cast<const char*>(&seq), sizeof(seq));
    file_.write(reinterpret_cast<const char*>(&op_type), sizeof(op_type));
    file_.write(reinterpret_cast<const char*>(&batch_count), sizeof(batch_count));

    for (const auto& op : batch.operations()) {
        uint8_t inner_op_type = static_cast<uint8_t>(op.type);
        uint32_t key_len = static_cast<uint32_t>(op.key.size());
        uint32_t value_len = static_cast<uint32_t>(op.value.size());

        file_.write(reinterpret_cast<const char*>(&inner_op_type), sizeof(inner_op_type));
        file_.write(reinterpret_cast<const char*>(&key_len), sizeof(key_len));
        file_.write(op.key.c_str(), key_len);
        file_.write(reinterpret_cast<const char*>(&value_len), sizeof(value_len));
        if (value_len > 0) {
            file_.write(op.value.c_str(), value_len);
        }
    }

    return seq;
}

void WAL::fsync() {
    if (file_.is_open()) {
        file_.flush();
        platform::fsync_file(filename_);
    }
}

void WAL::close() {
    if (file_.is_open()) {
        fsync();
        file_.close();
    }
}

bool WAL::recover(MemTable* memtable) {
    std::ifstream in_file(filename_, std::ios::binary);
    if (!in_file.is_open()) {
        return true;
    }

    in_file.seekg(0, std::ios::end);
    size_t file_size = in_file.tellg();
    if (file_size == 0) {
        in_file.close();
        return true;
    }

    in_file.seekg(0, std::ios::beg);
    size_t valid_end = 0;

    while (in_file.tellg() < static_cast<std::streamoff>(file_size)) {
        size_t record_start = in_file.tellg();

        uint64_t seq;
        uint8_t op_type;

        if (!in_file.read(reinterpret_cast<char*>(&seq), sizeof(seq))) break;
        if (!in_file.read(reinterpret_cast<char*>(&op_type), sizeof(op_type))) break;

        if (op_type == static_cast<uint8_t>(OpType::Batch)) {
            // Batch format: [seq(8)][op_type=2(1)][batch_count(4)][ops...]
            uint32_t batch_count;
            if (!in_file.read(reinterpret_cast<char*>(&batch_count), sizeof(batch_count))) break;

            for (uint32_t i = 0; i < batch_count; ++i) {
                uint8_t inner_op_type;
                uint32_t key_len, value_len;

                if (!in_file.read(reinterpret_cast<char*>(&inner_op_type), sizeof(inner_op_type))) break;
                if (!in_file.read(reinterpret_cast<char*>(&key_len), sizeof(key_len))) break;

                if (key_len > 4096 || in_file.tellg() + static_cast<std::streamoff>(key_len) > file_size) {
                    valid_end = record_start;
                    break;
                }

                std::string key(key_len, '\0');
                if (key_len > 0 && !in_file.read(&key[0], key_len)) break;
                if (!in_file.read(reinterpret_cast<char*>(&value_len), sizeof(value_len))) break;

                if (value_len > 65536 || (key_len + value_len) > 70000 ||
                    in_file.tellg() + static_cast<std::streamoff>(value_len) > file_size) {
                    valid_end = record_start;
                    break;
                }

                std::string value(value_len, '\0');
                if (value_len > 0 && !in_file.read(&value[0], value_len)) break;

                valid_end = in_file.tellg();

                OpType inner_op = (inner_op_type == 0) ? OpType::Put : OpType::Delete;
                if (inner_op == OpType::Put) {
                    memtable->put(key, value, seq);
                } else {
                    memtable->del(key, seq);
                }
            }
        } else {
            // Put/Delete format: [seq(8)][op_type(1)][key_len(4)][key][value_len(4)][value]
            uint32_t key_len, value_len;

            if (!in_file.read(reinterpret_cast<char*>(&key_len), sizeof(key_len))) break;

            std::string key(key_len, '\0');
            if (key_len > 0 && !in_file.read(&key[0], key_len)) break;
            if (!in_file.read(reinterpret_cast<char*>(&value_len), sizeof(value_len))) break;

            if (key_len > 4096 || value_len > 65536 ||
                (key_len + value_len) > 70000 ||
                in_file.tellg() + static_cast<std::streamoff>(value_len) > file_size) {
                break;
            }

            std::string value(value_len, '\0');

            if (value_len > 0 && !in_file.read(&value[0], value_len)) break;

            valid_end = in_file.tellg();

            OpType op = (op_type == 0) ? OpType::Put : OpType::Delete;
            if (op == OpType::Put) {
                memtable->put(key, value, seq);
            } else {
                memtable->del(key, seq);
            }
        }
    }

    in_file.close();

    // Truncate WAL to valid_end, discarding corrupted/incomplete tail
    if (valid_end > 0 && valid_end < file_size) {
        platform::truncate_file(filename_, valid_end);
    }

    return true;
}

// ====================== Storage Engine Implementation ======================

StorageEngine::StorageEngine(const std::string& wal_path, size_t memtable_size_limit)
    : next_sequence_(1) {
    memtable_ = new MemTable(memtable_size_limit);
    wal_ = new WAL(wal_path);
    wal_->recover(memtable_);
}

StorageEngine::~StorageEngine() {
    delete wal_;
    delete memtable_;
}

void StorageEngine::put(const std::string& key, const std::string& value) {
    uint64_t seq = next_sequence_++;
    wal_->append(OpType::Put, key, value);
    wal_->fsync();
    memtable_->put(key, value, seq);
}

void StorageEngine::del(const std::string& key) {
    uint64_t seq = next_sequence_++;
    wal_->append(OpType::Delete, key, "");
    wal_->fsync();
    memtable_->del(key, seq);
}

std::pair<std::string, bool> StorageEngine::get(const std::string& key) {
    return memtable_->get(key);
}

std::vector<KVEntry> StorageEngine::scan(const std::string& start_key, const std::string& end_key) {
    return memtable_->scan(start_key, end_key);
}

bool StorageEngine::is_memtable_full() const {
    return memtable_->is_full();
}

void StorageEngine::write(const WriteBatch& batch) {
    if (batch.empty()) return;

    uint64_t seq = next_sequence_++;
    wal_->append_batch(batch);
    wal_->fsync();

    for (const auto& op : batch.operations()) {
        if (op.type == OpType::Put) {
            memtable_->put(op.key, op.value, seq);
        } else {
            memtable_->del(op.key, seq);
        }
    }
}

MemTable* StorageEngine::flush_memtable() {
    MemTable* old = memtable_;
    memtable_ = new MemTable(old->size());  // Create new with same limit
    return old;
}

std::string StorageEngine::execute_query(const std::string& json_plan) {
    QueryPlan plan = QueryPlan::parse(json_plan);
    PartialResult result = execute_query_plan(this, plan);
    return plan.serialize_partial(result);
}

// ====================== Main ======================

int main() {
    const char* wal_file = "test.wal";
    std::remove(wal_file);

    {
        StorageEngine engine(wal_file, 1024 * 1024);

        std::cout << "=== Initial Write ===" << std::endl;
        engine.put("key1", "value1");
        std::cout << "Put key1=value1" << std::endl;
        engine.put("key2", "value2");
        std::cout << "Put key2=value2" << std::endl;
        engine.put("key3", "value3");
        std::cout << "Put key3=value3" << std::endl;

        std::cout << "\n=== Get key2 ===" << std::endl;
        auto [val2, ok2] = engine.get("key2");
        if (ok2) {
            std::cout << "key2 = " << val2 << std::endl;
        } else {
            std::cout << "key2 not found" << std::endl;
        }

        std::cout << "\n=== Delete key2 ===" << std::endl;
        engine.del("key2");
        std::cout << "Deleted key2" << std::endl;

        std::cout << "\n=== Get key2 after delete ===" << std::endl;
        auto [val2d, ok2d] = engine.get("key2");
        if (ok2d) {
            std::cout << "key2 = " << val2d << " (deleted flag set)" << std::endl;
        } else {
            std::cout << "key2 not found (properly deleted)" << std::endl;
        }

        std::cout << "\n=== Scan key1 to key3 ===" << std::endl;
        auto entries = engine.scan("key1", "key3");
        for (const auto& e : entries) {
            std::cout << e.key << " = " << e.value << std::endl;
        }

        std::cout << "\n=== Destructor called (simulate crash) ===" << std::endl;
    }

    {
        std::cout << "\n=== Recovery Test ===" << std::endl;
        StorageEngine engine(wal_file, 1024 * 1024);

        std::cout << "Recovered MemTable from WAL" << std::endl;

        auto [val1, ok1] = engine.get("key1");
        std::cout << "key1: " << (ok1 ? val1 : "NOT FOUND") << std::endl;

        auto [val2, ok2] = engine.get("key2");
        std::cout << "key2: " << (ok2 ? "found (deleted flag)" : "NOT FOUND (properly deleted)") << std::endl;

        auto [val3, ok3] = engine.get("key3");
        std::cout << "key3: " << (ok3 ? val3 : "NOT FOUND") << std::endl;

        std::cout << "\n=== Scan after recovery ===" << std::endl;
        auto entries = engine.scan("key1", "key3");
        for (const auto& e : entries) {
            std::cout << e.key << " = " << e.value << std::endl;
        }
    }

    std::remove(wal_file);

    return 0;
}
