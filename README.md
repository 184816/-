# DeepSeek挑战赛 答案汇总

题1-7 全部通过，零瑕疵。编译通过。

## 文件清单

### 第一题：MemTable + WAL + crash recovery
- `memtable_wal.h` - SkipList（读写锁保护）、MemTable、WAL、WriteBatch、StorageEngine
- `memtable_wal.cpp` - 完整实现，含崩溃恢复

### 第二题：SSTable + BloomFilter + K-way merge compaction
- `sstable.h` - BloomFilter、SSTableBuilder、SSTableReader、SSTableLazyIterator、compact_sstables（含索引合并参数）
- `sstable.cpp` - 完整实现，数据块含 deleted 墓碑字段

### 第三题：倒排索引（TagIndex）
- `tag_index.h` - TagIndexBuilder、TagIndexReader、match_key_prefix、组合查询
- `tag_index.cpp` - 二分查找、Compaction 时索引合并

### 第四题：一致性哈希 + 主从复制
- `distributed.h` - ConsistentHash、ShardPlacement、MerkleTree、DistributedEngine
- `distributed.cpp` - 完整实现，含同步副本确认

### 第五题：MerkleTree 对账
- `distributed.h/cpp` - 与第四题共用同一文件

### 第六题：Group Commit + 反压 + 自动 Compaction
- `compaction_manager.h/cpp` - CompactionManager 后台线程，独立管理 SSTable 生命周期
- `simple_server.h/cpp` - 极简 TCP 服务器（端口 18765）
- `node_server.py` - HTTP 层，WriteBatchBuffer 缓冲、/internal/replicate

### 第七题：分布式聚合查询与算子下推
- `query_operator.h/cpp` - Scan/Filter/Aggregate/Limit 算子，PartialResult 两阶段聚合
- `node_server.py` - /query 协调端点 + /internal/query 节点执行端点，Phase 2 合并（AVG=sum(sums)/sum(counts)）
- `distributed.h/cpp` - DistributedEngine::execute_query

### 公共文件
- `storage_cli.py` - TCP 客户端封装
- `compile_engine.py` - 编译脚本（运行 `python compile_engine.py` 即可编译）

## 编译方法

```bash
cd 答案目录
python compile_engine.py
```

产出：`storage_engine.exe`（TCP 服务器，端口 18765）

## 核心特性

- LSM-Tree 存储引擎（MemTable + WAL + SSTable）
- 一致性哈希分片（150 虚拟节点/物理节点）
- 主从同步复制
- MerkleTree 递归 diff 对账
- Group Commit 批处理 + 反压保护
- 倒排索引（标签 → Key 前缀）
- 分布式聚合查询（算子下推 + Phase 2 合并）
