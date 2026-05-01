#include "compaction_manager.h"
#include "memtable_wal.h"
#include "sstable.h"
#include "platform.h"

#include <iostream>
#include <algorithm>
#include <regex>

#ifdef _WIN32
#include <windows.h>
#endif

#ifdef _WIN32
#define PATH_SEP "\\"
#else
#define PATH_SEP "/"
#endif

CompactionManager::CompactionManager(StorageEngine* engine, const std::string& sstable_dir,
                                     size_t max_sstables)
    : engine_(engine),
      sstable_dir_(sstable_dir),
      max_sstables_(max_sstables) {
    scan_existing_sstables();
    bg_thread_ = std::thread(&CompactionManager::background_work, this);
}

CompactionManager::~CompactionManager() {
    stop_ = true;
    cv_.notify_one();
    if (bg_thread_.joinable()) {
        bg_thread_.join();
    }
}

void CompactionManager::scan_existing_sstables() {
    std::lock_guard<std::mutex> lock(files_mutex_);
    sstable_files_.clear();

    auto files = platform::list_files(sstable_dir_, "sst_*.sst");
    std::regex re("sst_(\\d+)\\.sst");
    for (const auto& full_path : files) {
        std::string name = full_path;
        size_t sep = name.find_last_of(PATH_SEP[0]);
        if (sep != std::string::npos) name = name.substr(sep + 1);
        std::smatch m;
        if (std::regex_match(name, m, re)) {
            sstable_files_.push_back(full_path);
        }
    }

    std::sort(sstable_files_.begin(), sstable_files_.end());
}

void CompactionManager::flush_memtable(MemTable* memtable) {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    task_queue_.push_back([this, memtable]() {
        uint64_t seq = engine_->allocate_sst_seq();
        std::string path = sstable_dir_ + PATH_SEP + "sst_" + std::to_string(seq) + ".sst";

        std::vector<KVEntry> entries;
        for (auto it = memtable->begin(); it != memtable->end(); ++it) {
            entries.push_back({(*it)->key, (*it)->value, (*it)->is_deleted, (*it)->sequence});
        }

        if (!entries.empty()) {
            SSTableBuilder builder(path);
            builder.build(entries);
            add_sstable(path);
        }

        delete memtable;  // Release old MemTable after SSTable is built

        if (num_sstables() > max_sstables_) {
            do_compaction();
        }
    });
    cv_.notify_one();
}

void CompactionManager::add_sstable(const std::string& path) {
    std::lock_guard<std::mutex> lock(files_mutex_);
    sstable_files_.push_back(path);
    std::sort(sstable_files_.begin(), sstable_files_.end());
}

void CompactionManager::trigger_compaction() {
    std::lock_guard<std::mutex> lock(queue_mutex_);
    task_queue_.push_back([this]() {
        do_compaction();
    });
    cv_.notify_one();
}

size_t CompactionManager::num_sstables() const {
    std::lock_guard<std::mutex> lock(files_mutex_);
    return sstable_files_.size();
}

std::vector<std::string> CompactionManager::sstable_files() const {
    std::lock_guard<std::mutex> lock(files_mutex_);
    return sstable_files_;
}

void CompactionManager::background_work() {
    while (!stop_) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(100), [this]() {
                return stop_ || !task_queue_.empty();
            });
            if (!task_queue_.empty()) {
                task = task_queue_.front();
                task_queue_.pop_front();
            }
        }
        if (task) {
            task();
        }
        // Periodically clean up pending delete files
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            for (auto it = pending_delete_.begin(); it != pending_delete_.end(); ) {
                if (platform::delete_file(*it)) {
                    it = pending_delete_.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
}

void CompactionManager::delete_sstable_safe(const std::string& path) {
    // Rename to a pending delete location first (deferred deletion)
    std::string pending_name = path + ".pending";
    if (platform::rename_file(path, pending_name)) {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_delete_.insert(pending_name);
    }
}

void CompactionManager::do_compaction() {
    if (compaction_running_.exchange(true)) {
        return;
    }

    try {
        std::vector<std::string> files_to_compact;
        {
            std::lock_guard<std::mutex> lock(files_mutex_);
            files_to_compact = sstable_files_;
        }

        if (files_to_compact.size() <= max_sstables_) {
            compaction_running_ = false;
            return;
        }

        std::vector<std::unique_ptr<SSTableReader>> readers;
        for (const auto& path : files_to_compact) {
            readers.push_back(std::make_unique<SSTableReader>(path));
        }

        // Pass raw pointers to compact_sstables (it doesn't own them)
        std::vector<SSTableReader*> reader_ptrs;
        for (auto& r : readers) reader_ptrs.push_back(r.get());

        uint64_t new_seq = engine_->allocate_sst_seq();
        std::string output_path = sstable_dir_ + PATH_SEP + "sst_" + std::to_string(new_seq) + ".sst";
        std::string output_idx_path = sstable_dir_ + PATH_SEP + "sst_" + std::to_string(new_seq) + ".tagidx";

        bool success = compact_sstables(reader_ptrs, output_path, output_idx_path);

        if (success) {
            for (const auto& old_path : files_to_compact) {
                delete_sstable_safe(old_path);
                // Also delete old tag index files
                std::string old_idx = old_path;
                size_t dot_pos = old_idx.rfind('.');
                if (dot_pos != std::string::npos) {
                    old_idx = old_idx.substr(0, dot_pos) + ".tagidx";
                } else {
                    old_idx += ".tagidx";
                }
                delete_sstable_safe(old_idx);
            }
            scan_existing_sstables();
        }
    } catch (const std::exception& e) {
        std::cerr << "Compaction error: " << e.what() << std::endl;
    }

    compaction_running_ = false;
}
