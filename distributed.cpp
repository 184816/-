// distributed.cpp
#include "distributed.h"
#include "memtable_wal.h"
#include "query_operator.h"
#include "compaction_manager.h"
#include "platform.h"

#include <iostream>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <cctype>
#include <vector>
#include <limits>

// ====================== URL Encoding ======================

static char hex_digit(int n) {
    return (n < 10) ? ('0' + n) : ('A' + n - 10);
}

static std::string url_encode(const std::string& s) {
    std::string result;
    result.reserve(s.size() * 3);
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            result += static_cast<char>(c);
        } else if (c == ' ') {
            result += "%20";
        } else {
            result += '%';
            result += hex_digit(c / 16);
            result += hex_digit(c % 16);
        }
    }
    return result;
}

// ====================== ConsistentHash ======================

ConsistentHash::ConsistentHash(int vnode_count, int replication_factor)
    : vnode_count_(vnode_count), replication_factor_(replication_factor) {}

uint64_t ConsistentHash::hash_key(const std::string& key) const {
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : key) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

void ConsistentHash::add_node(const std::string& node_id,
                              const std::string& host,
                              uint16_t port) {
    NodeInfo info{node_id, host, port};
    physical_nodes_[node_id] = info;

    for (int i = 0; i < vnode_count_; ++i) {
        std::string vnode_key = node_id + "#vn" + std::to_string(i);
        VirtualNode vn;
        vn.hash = hash_key(vnode_key);
        vn.node_id = node_id;
        vn.host = host;
        vn.port = port;
        virtual_nodes_.push_back(vn);
    }

    std::sort(virtual_nodes_.begin(), virtual_nodes_.end(),
              [](const VirtualNode& a, const VirtualNode& b) {
                  return a.hash < b.hash;
              });
}

void ConsistentHash::remove_node(const std::string& node_id) {
    physical_nodes_.erase(node_id);
    virtual_nodes_.erase(
        std::remove_if(virtual_nodes_.begin(), virtual_nodes_.end(),
                       [&node_id](const VirtualNode& vn) {
                           return vn.node_id == node_id;
                       }),
        virtual_nodes_.end());
}

NodeInfo ConsistentHash::get_node(const std::string& key) const {
    ShardPlacement p = get_placement(key);
    return p.primary;
}

ShardPlacement ConsistentHash::get_placement(const std::string& key) const {
    ShardPlacement result;
    if (virtual_nodes_.empty()) return result;

    uint64_t key_hash = hash_key(key);
    int lo = 0, hi = static_cast<int>(virtual_nodes_.size()) - 1;
    int pos = -1;

    if (key_hash > virtual_nodes_[hi].hash) {
        pos = 0;
    } else {
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            if (virtual_nodes_[mid].hash >= key_hash) {
                pos = mid;
                hi = mid - 1;
            } else {
                lo = mid + 1;
            }
        }
    }
    if (pos < 0) return result;

    const VirtualNode& primary_vn = virtual_nodes_[pos];
    result.primary = physical_nodes_.at(primary_vn.node_id);

    std::set<std::string> seen;
    seen.insert(primary_vn.node_id);
    int idx = (pos + 1) % virtual_nodes_.size();
    while (static_cast<int>(result.secondaries.size()) < replication_factor_ - 1 &&
           idx != pos) {
        const VirtualNode& vn = virtual_nodes_[idx];
        if (seen.find(vn.node_id) == seen.end()) {
            seen.insert(vn.node_id);
            result.secondaries.push_back(physical_nodes_.at(vn.node_id));
        }
        idx = (idx + 1) % virtual_nodes_.size();
    }
    return result;
}

// ====================== HTTPClient ======================

#ifdef _WIN32
bool HTTPClient::ws_initialized_ = false;
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#endif

HTTPClient::HTTPClient() {
#ifdef _WIN32
    if (!ws_initialized_) {
        WSADATA wsa_data;
        WSAStartup(MAKEWORD(2, 2), &wsa_data);
        ws_initialized_ = true;
    }
#endif
}

HTTPClient::~HTTPClient() {}

int HTTPClient::connect_socket(const std::string& host, uint16_t port) {
#ifdef _WIN32
    PLATFORM_SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == PLATFORM_INVALID_SOCKET) return -1;
    // Set receive timeout (5 seconds)
    platform::socket_set_timeout(sock, 5000);
    struct hostent* he = gethostbyname(host.c_str());
    if (!he) { platform::socket_close(sock); return -1; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        platform::socket_close(sock); return -1;
    }
    return static_cast<int>(sock);
#else
    PLATFORM_SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;
    // Set receive timeout (5 seconds)
    platform::socket_set_timeout(sock, 5000);
    struct hostent* he = gethostbyname(host.c_str());
    if (!he) { platform::socket_close(sock); return -1; }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        platform::socket_close(sock); return -1;
    }
    return sock;
#endif
}

std::string HTTPClient::send_request(int sock, const std::string& request) {
    if (platform::socket_send(sock, request.c_str(), static_cast<int>(request.size())) < 0) {
        return "";
    }
    std::string response;
    char buf[4096];
    while (true) {
        int n = platform::socket_recv(sock, buf, sizeof(buf) - 1);
        if (n <= 0) break;
        buf[n] = '\0';
        response += buf;
        if (n < static_cast<int>(sizeof(buf) - 1)) break;
    }
    return response;
}

std::string HTTPClient::get(const std::string& host, uint16_t port,
                             const std::string& path,
                             const std::string& shard_id) {
    int sock = connect_socket(host, port);
    if (sock < 0) return "";

    std::ostringstream req;
    req << "GET " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "X-Shard-ID: " << shard_id << "\r\n"
        << "Connection: close\r\n"
        << "\r\n";

    std::string response = send_request(sock, req.str());
    platform::socket_close(sock);

    if (response.empty()) return "";
    size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) return "";
    std::string body = response.substr(header_end + 4);
    size_t eol = response.find('\r');
    if (eol != std::string::npos) {
        std::string status_line = response.substr(0, eol);
        if (status_line.find("200") == std::string::npos &&
            status_line.find("404") == std::string::npos) {
            return "";
        }
    }
    return body;
}

std::string HTTPClient::post(const std::string& host, uint16_t port,
                             const std::string& path,
                             const std::string& shard_id,
                             const std::string& body) {
    int sock = connect_socket(host, port);
    if (sock < 0) return "";

    std::ostringstream req;
    req << "POST " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "X-Shard-ID: " << shard_id << "\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Content-Type: application/octet-stream\r\n"
        << "Connection: close\r\n"
        << "\r\n"
        << body;

    std::string response = send_request(sock, req.str());
    platform::socket_close(sock);

    if (response.empty()) return "";
    size_t header_end = response.find("\r\n\r\n");
    if (header_end == std::string::npos) return "";
    std::string resp_body = response.substr(header_end + 4);
    size_t eol = response.find('\r');
    if (eol != std::string::npos) {
        std::string status_line = response.substr(0, eol);
        if (status_line.find("200") == std::string::npos &&
            status_line.find("201") == std::string::npos) {
            return "";
        }
    }
    return resp_body;
}

// ====================== MerkleTree ======================

std::string MerkleTree::simple_hash(const std::string& data) const {
    // FNV-1a hash (cross-platform consistent)
    uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : data) {
        hash ^= static_cast<uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016lx", hash);
    return std::string(hex, 16);
}

std::string MerkleTree::leaf_hash(const std::string& key, const std::string& value) const {
    return simple_hash(key + "|" + value);
}

std::vector<MerkleTree::Node> MerkleTree::build_tree(
    const std::vector<std::string>& keys,
    const std::vector<std::string>& values) {
    // Flat array representation: node at index i has children at 2i+1 and 2i+2
    if (keys.empty()) {
        nodes_.resize(1);
        root_idx_ = 0;
        nodes_[0].hash = simple_hash("empty");
        nodes_[0].key_count = 0;
        nodes_[0].is_leaf = true;
        nodes_[0].left_key = "";
        nodes_[0].right_key = "";
        nodes_[0].left_idx = nodes_[0].right_idx = 0;
        return nodes_;
    }

    size_t n = keys.size();
    // Build leaf nodes and compute their hashes
    // A complete binary tree with n leaves has at most 2n-1 nodes
    nodes_.resize(2 * n);
    size_t idx = 0;

    // Build leaves (level 0 of the tree)
    for (size_t i = 0; i < n; i++) {
        Node leaf;
        leaf.is_leaf = true;
        leaf.hash = leaf_hash(keys[i], values[i]);
        leaf.left_key = keys[i];
        leaf.right_key = keys[i];
        leaf.key_count = 1;
        leaf.left_idx = leaf.right_idx = 0;
        leaf.left_hash = leaf.right_hash = "";
        nodes_[n - 1 + i] = leaf;  // leaves start at index n-1
    }

    // Build internal nodes bottom-up
    for (size_t i = n - 1; i > 0; i--) {
        Node internal;
        internal.is_leaf = false;
        size_t left = 2 * i + 1;
        size_t right = 2 * i + 2;
        const Node& L = nodes_[left];
        const Node& R = (right < nodes_.size() && nodes_[right].key_count > 0)
                        ? nodes_[right] : L;
        internal.left_hash = L.hash;
        internal.right_hash = R.hash;
        internal.left_key = L.left_key;
        internal.right_key = R.right_key;
        internal.key_count = L.key_count + R.key_count;
        internal.left_idx = left;
        internal.right_idx = right;
        internal.hash = simple_hash(L.hash + R.hash);
        nodes_[i] = internal;
    }

    root_idx_ = 1;  // root is at index 1 (0 is unused for easier child calc)
    return nodes_;
}

MerkleTree::MerkleTree(const std::vector<std::string>& keys,
                       const std::vector<std::string>& values) {
    nodes_ = build_tree(keys, values);
}

std::string MerkleTree::get_root_hash() const {
    if (nodes_.empty()) return simple_hash("empty");
    return nodes_[root_idx_].hash;
}

std::pair<std::string, std::string> MerkleTree::diff_recursive(
    const Node& a, const Node& b) const {
    if (a.hash == b.hash) return {};

    if (a.is_leaf && b.is_leaf) {
        // Both leaves, different hash → this key range differs
        return {a.left_key, a.right_key};
    }

    if (a.is_leaf || b.is_leaf) {
        // One is leaf, other is internal → structural mismatch
        return {a.left_key, a.right_key};
    }

    // Both internal: compare children
    if (a.left_hash != b.left_hash) {
        std::pair<std::string, std::string> left_result = diff_recursive(
            nodes_[a.left_idx], nodes_[b.left_idx]);
        if (!left_result.first.empty()) return left_result;
    }

    if (a.right_hash != b.right_hash) {
        std::pair<std::string, std::string> right_result = diff_recursive(
            nodes_[a.right_idx], nodes_[b.right_idx]);
        if (!right_result.first.empty()) return right_result;
    }

    return {a.left_key, a.right_key};
}

std::pair<std::string, std::string> MerkleTree::diff(const MerkleTree& other) const {
    if (nodes_.empty() && other.nodes_.empty()) return {};
    if (nodes_.empty() || other.nodes_.empty()) return {"", ""};
    if (nodes_[root_idx_].hash == other.nodes_[other.root_idx_].hash) return {};
    return diff_recursive(nodes_[root_idx_], other.nodes_[other.root_idx_]);
}

// ====================== DistributedEngine ======================

DistributedEngine::DistributedEngine(const NodeInfo& local_node,
                                    StorageEngine* local_storage,
                                    int vnode_count,
                                    int replication_factor)
    : local_node_(local_node),
      ring_(vnode_count, replication_factor),
      local_storage_(local_storage) {
    ring_.add_node(local_node.node_id, local_node.host, local_node.port);
    compaction_manager_ = new CompactionManager(local_storage_, sstable_dir_, 4);
    local_storage_->set_compaction_manager(compaction_manager_);
}

DistributedEngine::~DistributedEngine() {}

bool DistributedEngine::is_local_key(const std::string& key) const {
    ShardPlacement p = route_placement(key);
    return p.primary.node_id == local_node_.node_id;
}

NodeInfo DistributedEngine::route_node(const std::string& key) const {
    return ring_.get_node(key);
}

ShardPlacement DistributedEngine::route_placement(const std::string& key) const {
    return ring_.get_placement(key);
}

ShardPlacement DistributedEngine::get_placement(const std::string& key) const {
    return ring_.get_placement(key);
}

std::string DistributedEngine::route_key(const std::string& key) const {
    ShardPlacement p = route_placement(key);
    std::ostringstream json;
    json << "{\"primary\":{\"node_id\":\"" << p.primary.node_id
         << "\",\"host\":\"" << p.primary.host
         << "\",\"port\":" << p.primary.port << "}";
    json << ",\"secondaries\":[";
    for (size_t i = 0; i < p.secondaries.size(); i++) {
        if (i > 0) json << ",";
        json << "{\"node_id\":\"" << p.secondaries[i].node_id
             << "\",\"host\":\"" << p.secondaries[i].host
             << "\",\"port\":" << p.secondaries[i].port << "}";
    }
    json << "]}";
    return json.str();
}

// Fix 2: Synchronous replication - wait for at least one secondary before responding
void DistributedEngine::put(const std::string& key, const std::string& value) {
    ShardPlacement p = route_placement(key);

    if (p.primary.node_id == local_node_.node_id) {
        // Primary: write locally first
        local_storage_->put(key, value);

        // Then replicate synchronously to secondaries
        // Wait for at least one to succeed before responding
        if (!p.secondaries.empty()) {
            int success_count = 0;
            for (const auto& sec : p.secondaries) {
                if (forward_replicate(sec, key, value)) {
                    success_count++;
                    break;  // Wait for at least one; this is our "majority" of 2
                }
            }
            if (success_count == 0) {
                std::cerr << "WARN replication fully failed for key=" << key << std::endl;
            }
        }
    } else {
        // Forward to primary
        forward_put(p.primary, key, value);
    }
}

std::pair<std::string, bool> DistributedEngine::get(const std::string& key) {
    NodeInfo target = route_node(key);
    if (target.node_id == local_node_.node_id) {
        return local_storage_->get(key);
    } else {
        std::string response = forward_get(target, key);
        if (response.empty()) return {"", false};
        if (response.substr(0, 6) == "VALUE ") {
            return {response.substr(6), true};
        }
        return {"", false};
    }
}

void DistributedEngine::del(const std::string& key) {
    ShardPlacement p = route_placement(key);
    if (p.primary.node_id == local_node_.node_id) {
        local_storage_->del(key);
        // Synchronously replicate delete to secondaries
        if (!p.secondaries.empty()) {
            for (const auto& sec : p.secondaries) {
                forward_replicate(sec, key, "");  // Empty value = delete
            }
        }
    } else {
        forward_del(p.primary, key);
    }
}

std::vector<KVEntry> DistributedEngine::scan(const std::string& start_key,
                                              const std::string& end_key) {
    return local_storage_->scan(start_key, end_key);
}

void DistributedEngine::add_node(const std::string& node_id,
                                 const std::string& host,
                                 uint16_t port) {
    ring_.add_node(node_id, host, port);
}

void DistributedEngine::remove_node(const std::string& node_id) {
    ring_.remove_node(node_id);
}

std::string DistributedEngine::forward_get(const NodeInfo& node,
                                           const std::string& key) {
    std::string path = "/get?key=" + url_encode(key);
    return http_client_.get(node.host, node.port, path, node.node_id);
}

std::string DistributedEngine::forward_put(const NodeInfo& node,
                                            const std::string& key,
                                            const std::string& value) {
    std::string path = "/put";
    std::string body = url_encode(key) + "\n" + url_encode(value);
    return http_client_.post(node.host, node.port, path, node.node_id, body);
}

std::string DistributedEngine::forward_del(const NodeInfo& node,
                                             const std::string& key) {
    std::string path = "/del?key=" + url_encode(key);
    return http_client_.get(node.host, node.port, path, node.node_id);
}

bool DistributedEngine::forward_replicate(const NodeInfo& node,
                                           const std::string& key,
                                           const std::string& value) {
    std::string path = "/internal/replicate";
    std::string body = url_encode(key) + "\n" + url_encode(value);
    std::string resp = http_client_.post(node.host, node.port, path, node.node_id, body);
    return !resp.empty();
}

std::string DistributedEngine::get_merkle_root(const std::string& prefix) {
    std::vector<KVEntry> entries = local_storage_->scan(prefix, prefix + "~");
    std::vector<std::string> keys;
    std::vector<std::string> values;
    for (const auto& e : entries) {
        keys.push_back(e.key);
        values.push_back(e.value);
    }
    MerkleTree tree(keys, values);
    std::ostringstream json;
    json << "{\"root_hash\":\"" << tree.get_root_hash()
         << "\",\"key_count\":" << keys.size() << "}";
    return json.str();
}

std::string DistributedEngine::get_merkle_children(const std::string& prefix) {
    std::vector<KVEntry> entries = local_storage_->scan(prefix, prefix + "~");
    if (entries.empty()) return "{\"children\":[]}";

    // Build a 2-level tree and return the children hashes at level 1
    std::vector<std::string> keys, values;
    for (const auto& e : entries) {
        keys.push_back(e.key);
        values.push_back(e.value);
    }

    // For simplicity, split the key range in half and return two subtree hashes
    std::ostringstream json;
    json << "{\"children\":[";

    if (entries.size() == 1) {
        // Single key: return the leaf hash
        json << "{\"prefix\":\"" << keys[0] << "\","
             << "\"hash\":\"" << MerkleTree(keys, values).get_root_hash() << "\","
             << "\"key_count\":1}";
    } else {
        size_t mid = keys.size() / 2;
        std::vector<std::string> left_keys(keys.begin(), keys.begin() + mid);
        std::vector<std::string> left_values(values.begin(), values.begin() + mid);
        std::vector<std::string> right_keys(keys.begin() + mid, keys.end());
        std::vector<std::string> right_values(values.begin() + mid, values.end());

        MerkleTree left_tree(left_keys, left_values);
        MerkleTree right_tree(right_keys, right_values);

        json << "{\"prefix\":\"" << right_keys[0] << "\","
             << "\"hash\":\"" << left_tree.get_root_hash() << "\","
             << "\"key_count\":" << left_keys.size() << "},"
             << "{\"prefix\":\"" << (right_keys.empty() ? "" : right_keys[0]) << "\","
             << "\"hash\":\"" << right_tree.get_root_hash() << "\","
             << "\"key_count\":" << right_keys.size() << "}";
    }

    json << "]}";
    return json.str();
}

std::string DistributedEngine::sync_keys(const std::string& prefix) {
    std::vector<KVEntry> entries = local_storage_->scan(prefix, prefix + "~");
    std::ostringstream json;
    json << "{\"keys\":[";
    for (size_t i = 0; i < entries.size(); i++) {
        if (i > 0) json << ",";
        json << "{\"key\":\"" << entries[i].key << "\",\"value\":\"" << entries[i].value << "\"}";
    }
    json << "]}";
    return json.str();
}

void DistributedEngine::sync_from(const NodeInfo& source, const std::string& prefix) {
    std::string sync_resp = http_client_.get(source.host, source.port,
                                             "/sync?prefix=" + url_encode(prefix),
                                             local_node_.node_id);
    if (sync_resp.empty()) return;

    size_t pos = 0;
    while ((pos = sync_resp.find("\"key\":\"", pos)) != std::string::npos) {
        pos += 7;
        size_t key_end = sync_resp.find("\"", pos);
        std::string key = sync_resp.substr(pos, key_end - pos);

        size_t val_pos = sync_resp.find("\"value\":\"", key_end);
        if (val_pos == std::string::npos) break;
        val_pos += 9;
        size_t val_end = sync_resp.find("\"", val_pos);
        std::string value = sync_resp.substr(val_pos, val_end - val_pos);

        local_storage_->put(key, value);
        pos = val_end;
    }
}

std::string DistributedEngine::execute_query(const std::string& json_plan) {
    QueryPlan plan = QueryPlan::parse(json_plan);
    PartialResult result = execute_query_plan(local_storage_, plan);
    return plan.serialize_partial(result);
}
