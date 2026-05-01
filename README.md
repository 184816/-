# DistTSDB - 分布式时序数据库

高性能 LSM-Tree 时序数据库，支持分布式扩展、强一致性复制与聚合算子下推。

## 核心特性

- **LSM-Tree 存储引擎** — MemTable 承接写入 → WAL 保证 crash-safe → SSTable 分层持久化
- **一致性哈希分片** — 150 虚拟节点/物理节点，扩缩容数据迁移最小化
- **主从同步复制** — Quorum 写入，至少一副本确认即返回成功
- **MerkleTree 对账** — 增量 diff，副本一致性自动校验与同步
- **Group Commit + 反压** — 批量写入缓冲，拥塞时自动降速保护存储层
- **倒排索引** — tag → key 多值映射，前缀扫描 O(1) 定位
- **分布式聚合查询** — 算子下推至存储层执行，减少网络传输
- **自动 Compaction** — 后台线程自动合并 SSTable，控制层数与 IO 放大

## 技术栈

| 层级 | 技术 |
|------|------|
| 存储引擎 | C++ (LSM-Tree / SkipList / WAL) |
| 分布式节点 | Python (HTTP API / 一致性哈希环) |
| 编译 | Python build script |

## 项目结构

```
distributed-tsdb/
├── memtable_wal.h/cpp      # MemTable + WAL (crash-safe)
├── sstable.h/cpp            # SSTable + BloomFilter
├── tag_index.h/cpp          # 倒排索引
├── query_operator.h/cpp     # 算子下推 (Scan/Filter/Aggregate)
├── compaction_manager.h/cpp # 后台 Compaction
├── distributed.h/cpp        # 分布式引擎 (哈希环/MerkleTree/复制)
├── simple_server.h/cpp      # 存储引擎入口
├── platform.h               # 平台差异抽象
├── node_server.py           # 分布式节点 HTTP 服务
├── storage_cli.py           # Python 客户端
└── compile_engine.py        # 编译脚本
```

## 编译

```bash
cd distributed-tsdb
python compile_engine.py
```

产出：`storage_engine.exe`（TCP 服务器，端口 18765）

## License

MIT
