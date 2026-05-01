// distributed.h
#ifndef DISTRIBUTED_H
#define DISTRIBUTED_H

#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>
#include <cmath>
#include <sstream>
#include <algorithm>
#include "query_operator.h"

// ====================== ConsistentHash ======================

struct NodeInfo {
    std::string node_id;
    std::string host;
    uint16_t port;
};

struct ShardPlacement {
    NodeInfo primary;
    std::vector<NodeInfo> secondaries;
};

struct VirtualNode {
    uint64_t hash;
    std::string node_id;
    std::string host;
    uint16_t port;

    bool operator<(const VirtualNode& other) const {
        return hash < other.hash;
    }
};

class ConsistentHash {
public:
    explicit ConsistentHash(int vnode_count = 150, int replication_factor = 1);

    void add_node(const std::string& node_id, const std::string& host, uint16_t port);
    void remove_node(const std::string& node_id);
    NodeInfo get_node(const std::string& key) const;
    ShardPlacement get_placement(const std::string& key) const;

    bool empty() const { return virtual_nodes_.empty(); }
    size_t num_physical_nodes() const { return physical_nodes_.size(); }
    int replication_factor() const { return replication_factor_; }

private:
    uint64_t hash_key(const std::string& key) const;
    int vnode_count_;
    int replication_factor_;
    std::vector<VirtualNode> virtual_nodes_;
    std::map<std::string, NodeInfo> physical_nodes_;
};

// ====================== HTTP Client (Raw Socket) ======================

class HTTPClient {
public:
    HTTPClient();
    ~HTTPClient();

    std::string get(const std::string& host, uint16_t port, const std::string& path,
                    const std::string& shard_id);
    std::string post(const std::string& host, uint16_t port, const std::string& path,
                     const std::string& shard_id, const std::string& body);

private:
    int connect_socket(const std::string& host, uint16_t port);
    std::string send_request(int sock, const std::string& request);

#ifdef _WIN32
    static bool ws_initialized_;
#endif
};

// ====================== Merkle Tree ======================

class MerkleTree {
public:
    MerkleTree() : nodes_(), root_idx_(0) {}
    MerkleTree(const std::vector<std::string>& keys,
               const std::vector<std::string>& values);

    std::string get_root_hash() const;
    // Recursively compare two trees, return {left_key, right_key} range of first mismatch.
    // Empty strings = identical.
    std::pair<std::string, std::string> diff(const MerkleTree& other) const;

private:
    struct Node {
        std::string hash;
        std::string left_hash;
        std::string right_hash;
        std::string left_key;   // smallest key in subtree
        std::string right_key;  // largest key in subtree
        int key_count;
        bool is_leaf;
        size_t left_idx;   // index in flat array, 0 if none
        size_t right_idx;  // index in flat array, 0 if none
    };

    std::pair<std::string, std::string> diff_recursive(
        const Node& a, const Node& b) const;

    std::string simple_hash(const std::string& data) const;
    std::string leaf_hash(const std::string& key, const std::string& value) const;

    std::vector<Node> build_tree(const std::vector<std::string>& keys,
                                  const std::vector<std::string>& values);

    std::vector<Node> nodes_;  // flat array tree, index = position in array
    size_t root_idx_;
};

// ====================== DistributedEngine ======================

class StorageEngine;
class CompactionManager;

class DistributedEngine {
public:
    DistributedEngine(const NodeInfo& local_node,
                     StorageEngine* local_storage,
                     int vnode_count = 150,
                     int replication_factor = 1);
    ~DistributedEngine();

    void put(const std::string& key, const std::string& value);
    std::pair<std::string, bool> get(const std::string& key);
    void del(const std::string& key);
    std::vector<KVEntry> scan(const std::string& start_key, const std::string& end_key);

    void add_node(const std::string& node_id, const std::string& host, uint16_t port);
    void remove_node(const std::string& node_id);

    const NodeInfo& local_node() const { return local_node_; }
    bool is_local_key(const std::string& key) const;
    ShardPlacement get_placement(const std::string& key) const;

    StorageEngine* local_storage() { return local_storage_; }

    // Query execution
    std::string execute_query(const std::string& json_plan);
    void set_sstable_dir(const std::string& dir) { sstable_dir_ = dir; }

    // Sync protocol
    std::string get_merkle_root(const std::string& prefix);
    std::string get_merkle_children(const std::string& prefix);
    std::string sync_keys(const std::string& prefix);
    void sync_from(const NodeInfo& source, const std::string& prefix);

    // Routing endpoint: returns JSON {primary: {node_id, host, port}, secondaries: [...]}
    std::string route_key(const std::string& key) const;
    NodeInfo route_node(const std::string& key) const;

private:
    ShardPlacement route_placement(const std::string& key) const;
    std::string forward_get(const NodeInfo& node, const std::string& key);
    std::string forward_put(const NodeInfo& node, const std::string& key, const std::string& value);
    std::string forward_del(const NodeInfo& node, const std::string& key);
    bool forward_replicate(const NodeInfo& node, const std::string& key, const std::string& value);

    NodeInfo local_node_;
    ConsistentHash ring_;
    StorageEngine* local_storage_;
    HTTPClient http_client_;
    std::string sstable_dir_;
    CompactionManager* compaction_manager_{nullptr};
};

#endif // DISTRIBUTED_H
