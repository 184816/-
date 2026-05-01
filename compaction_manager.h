#ifndef COMPACTION_MANAGER_H
#define COMPACTION_MANAGER_H

#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <deque>
#include <atomic>
#include <functional>
#include <set>

class StorageEngine;
class MemTable;

class CompactionManager {
	public:
    CompactionManager(StorageEngine* engine, const std::string& sstable_dir,
                      size_t max_sstables = 4);
    ~CompactionManager();

    void flush_memtable(MemTable* memtable);
    void add_sstable(const std::string& path);
    void trigger_compaction();

    size_t num_sstables() const;
    std::vector<std::string> sstable_files() const;

	private:
    void scan_existing_sstables();
    void background_work();
    void do_compaction();
    void delete_sstable_safe(const std::string& path);

    StorageEngine* engine_;
    std::string sstable_dir_;
    size_t max_sstables_;

    std::vector<std::string> sstable_files_;
    mutable std::mutex files_mutex_;
    std::set<std::string> pending_delete_;
    mutable std::mutex pending_mutex_;

    std::thread bg_thread_;
    std::mutex queue_mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> task_queue_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> compaction_running_{false};
};

#endif // COMPACTION_MANAGER_H
