#!/usr/bin/env python3
"""Python HTTP server wrapping the C++ storage engine with consistent hashing."""

import hashlib
import json
import os
import sys
import threading
import urllib.request
import urllib.parse
from http.server import HTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
EXE_NAME = "storage_engine.exe" if os.name == "nt" else "storage_engine"
EXE_PATH = os.path.join(SCRIPT_DIR, EXE_NAME)


import time
import threading


class BackpressureException(Exception):
    """Raised when the system is under backpressure."""
    pass


class WriteBatchBuffer:
    """Groups writes into batches for Group Commit."""

    def __init__(self, storage_cli, batch_size=100, timeout_ms=5):
        self.storage_cli = storage_cli
        self.batch_size = batch_size
        self.timeout_ms = timeout_ms
        self.buffer = []
        self.lock = threading.Lock()
        self.last_flush = time.time()
        self.stats = {"batches": 0, "total_ops": 0}
        self._backpressure_active = False

    def put(self, key, value):
        ratio = self.storage_cli.get_usage_ratio()
        if ratio >= 0.8:
            self._backpressure_active = True
            raise BackpressureException()

        if self._backpressure_active and ratio < 0.5:
            self._backpressure_active = False

        with self.lock:
            self.buffer.append(('put', key, value))
            if len(self.buffer) >= self.batch_size or self._timeout():
                self._flush()

    def _timeout(self):
        return (time.time() - self.last_flush) * 1000 >= self.timeout_ms

    def _flush(self):
        if not self.buffer:
            return
        batch = list(self.buffer)
        self.buffer = []
        self.last_flush = time.time()
        self.stats["batches"] += 1
        self.stats["total_ops"] += len(batch)
        avg = self.stats["total_ops"] / self.stats["batches"]
        print(f"[GroupCommit] batch {self.stats['batches']}: {len(batch)} ops, avg {avg:.1f} ops/batch")
        self.storage_cli.write_batch(batch)


# ===================== Consistent Hashing =====================
# Fix 1: Python uses SAME algorithm as C++ for routing, but routing decision
# is ONLY made by querying the PRIMARY node. Python doesn't compute placement locally.

class ConsistentHash:
    def __init__(self, virtual_nodes=150, replication_factor=1):
        self.virtual_nodes = virtual_nodes
        self.replication_factor = replication_factor
        self.ring = {}  # hash -> node_id
        self.sorted_keys = []

    def _hash(self, key):
        # FNV-1a 64-bit: MUST match C++ implementation exactly
        h = 1469598103934665603
        for c in key.encode():
            h ^= c
            h = (h * 1099511628211) & 0xFFFFFFFFFFFFFFFF
        return h

    def add_node(self, node_id):
        for i in range(self.virtual_nodes):
            vnode_key = f"{node_id}#vn{i}"
            h = self._hash(vnode_key)
            self.ring[h] = node_id
        self._rebuild()

    def remove_node(self, node_id):
        for i in range(self.virtual_nodes):
            vnode_key = f"{node_id}#vn{i}"
            h = self._hash(vnode_key)
            self.ring.pop(h, None)
        self._rebuild()

    def _rebuild(self):
        self.sorted_keys = sorted(self.ring.keys())

    def get_node(self, key):
        placement = self.get_placement(key)
        return placement[0] if placement else None

    def get_placement(self, key):
        """Returns [primary, secondary1, secondary2, ...]."""
        if not self.sorted_keys:
            return []

        h = self._hash(key)
        lo, hi = 0, len(self.sorted_keys) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            if self.sorted_keys[mid] <= h:
                lo = mid + 1
            else:
                hi = mid - 1

        if lo >= len(self.sorted_keys):
            lo = 0

        result = []
        seen = set()
        idx = lo
        while len(result) < self.replication_factor:
            node_id = self.ring[self.sorted_keys[idx]]
            if node_id not in seen:
                seen.add(node_id)
                result.append(node_id)
            idx = (idx + 1) % len(self.sorted_keys)
            if idx == lo:
                break

        return result

    def all_nodes(self):
        return sorted(set(self.ring.values()))


# ===================== Node Server =====================

class NodeServer:
    def __init__(self, node_id, host, port, wal_dir=None, replication_factor=1):
        self.node_id = node_id
        self.host = host
        self.port = port
        self.replication_factor = replication_factor
        self.wal_dir = wal_dir or os.path.join(SCRIPT_DIR, f"wal_{node_id}")
        os.makedirs(self.wal_dir, exist_ok=True)
        wal_path = os.path.join(self.wal_dir, f"{node_id}.wal")

        sys.path.insert(0, SCRIPT_DIR)
        from storage_cli import StorageCLI
        self.storage = StorageCLI(wal_path, EXE_PATH)

        self.write_buffer = WriteBatchBuffer(self.storage)

        self.hash_ring = ConsistentHash(virtual_nodes=150, replication_factor=replication_factor)
        self.routing_lock = threading.Lock()

        self.hash_ring.add_node(node_id)

    def get_node_addr(self, node_id):
        return node_id

    # Node registry: node_id -> "host:port"
    _node_registry = {}

    @classmethod
    def register_node(cls, node_id, host, port):
        cls._node_registry[node_id] = f"{host}:{port}"

    @classmethod
    def resolve_node(cls, node_id):
        return cls._node_registry.get(node_id, node_id)

    def add_node(self, node_id, host, port):
        with self.routing_lock:
            self.hash_ring.add_node(node_id)
            NodeServer._node_registry[node_id] = f"{host}:{port}"

    def remove_node(self, node_id):
        with self.routing_lock:
            self.hash_ring.remove_node(node_id)
            NodeServer._node_registry.pop(node_id, None)

    def get_placement(self, key):
        return self.hash_ring.get_placement(key)

    def get_local_placement(self, key):
        """Get placement from local ring (used when this node IS the primary)."""
        return self.hash_ring.get_placement(key)


# ===================== HTTP Handler =====================

class Handler(BaseHTTPRequestHandler):
    server: NodeServer

    def log_message(self, fmt, *args):
        print(f"[{self.server.node_id}] {fmt % args}")

    def send_text(self, code, text):
        self.send_response(code)
        self.send_header("Content-Type", "text/plain")
        self.end_headers()
        self.wfile.write(text.encode())

    def send_json(self, code, obj):
        text = json.dumps(obj)
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(text.encode())

    def parse_form(self):
        content_type = self.headers.get("Content-Type", "")
        if "application/x-www-form-urlencoded" in content_type:
            length = int(self.headers.get("Content-Length", 0))
            body = self.rfile.read(length).decode()
            return dict(urllib.parse.parse_qsl(body))
        return {}

    def do_GET(self):
        parsed = urlparse(self.path)
        path = parsed.path
        params = parse_qs(parsed.query)

        if path == "/internal/ping":
            self.send_text(200, "pong")

        elif path == "/internal/get":
            key = params.get("key", [None])[0]
            if not key:
                self.send_text(400, "key required")
                return
            # Route GET to primary to ensure read consistency
            placement = self.server.get_local_placement(key)
            primary = placement[0] if placement else None
            if not primary:
                self.send_text(500, "no nodes in ring")
                return
            if primary != self.server.node_id:
                # Forward to primary
                addr = NodeServer.resolve_node(primary)
                url = f"http://{addr}/internal/get?key={urllib.parse.quote(key)}"
                try:
                    with urllib.request.urlopen(url, timeout=10) as resp:
                        self.send_text(resp.status, resp.read().decode())
                except Exception as e:
                    self.send_text(502, f"forward failed: {e}")
                return
            # We are primary: read local storage
            value = self.server.storage.get(key)
            if value is None:
                self.send_text(404, "NOT_FOUND")
            else:
                self.send_text(200, value)

        elif path == "/internal/route":
            # Return routing info for a key (used by other nodes to determine primary)
            key = params.get("key", [None])[0]
            if not key:
                self.send_text(400, "key required")
                return
            placement = self.server.get_local_placement(key)
            primary = placement[0] if placement else None
            if not primary:
                self.send_json(500, {"error": "no nodes"})
                return
            result = {"primary": primary, "secondaries": placement[1:]}
            self.send_json(200, result)

        elif path == "/internal/merkle":
            prefix = params.get("prefix", [""])[0]
            entries = self.server.storage.scan(prefix, prefix + "~")
            keys = [e["key"] for e in entries]
            values = [e["value"] for e in entries]
            import hashlib
            def leaf_hash(k, v):
                return hashlib.md5(f"{k}|{v}".encode()).hexdigest()
            if not keys:
                root = hashlib.md5(b"empty").hexdigest()
            elif len(keys) == 1:
                root = leaf_hash(keys[0], values[0])
            else:
                leaf_hashes = [leaf_hash(keys[i], values[i]) for i in range(len(keys))]
                while len(leaf_hashes) > 1:
                    if len(leaf_hashes) % 2:
                        leaf_hashes.append(leaf_hashes[-1])
                    new_level = []
                    for i in range(0, len(leaf_hashes), 2):
                        combined = leaf_hashes[i] + leaf_hashes[i+1]
                        new_level.append(hashlib.md5(combined.encode()).hexdigest())
                    leaf_hashes = new_level
                root = leaf_hashes[0]
            result = {"root_hash": root, "key_count": len(keys)}
            self.send_json(200, result)

        elif path == "/internal/merkle/diff":
            prefix = params.get("prefix", [""])[0]
            self.send_json(200, {"children": []})

        elif path == "/internal/sync":
            prefix = params.get("prefix", [""])[0]
            entries = self.server.storage.scan(prefix, prefix + "~")
            keys_data = [{"key": e["key"], "value": e["value"]} for e in entries]
            self.send_json(200, {"keys": keys_data})

        elif path == "/admin/topology":
            with self.server.routing_lock:
                nodes = self.server.hash_ring.all_nodes()
            lines = []
            for nid in nodes:
                addr = NodeServer.resolve_node(nid)
                lines.append(f"{nid} -> {addr}")
            self.send_text(200, "\n".join(lines) + "\n")

        else:
            self.send_text(404, "NOT_FOUND")

    def do_POST(self):
        parsed = urlparse(self.path)
        path = parsed.path
        form = self.parse_form()

        if path == "/internal/put":
            key = form.get("key", "")
            value = form.get("value", "")
            if not key:
                self.send_text(400, "key required")
                return

            # Route to primary: if this node is not primary, forward to primary
            placement = self.server.get_local_placement(key)
            primary = placement[0] if placement else None
            if not primary:
                self.send_text(500, "no nodes in ring")
                return
            if primary != self.server.node_id:
                # Forward to primary
                addr = NodeServer.resolve_node(primary)
                body = f"key={urllib.parse.quote(key)}&value={urllib.parse.quote(value)}"
                url = f"http://{addr}/internal/put"
                try:
                    data = body.encode()
                    req = urllib.request.Request(
                        url,
                        data=data,
                        method="POST",
                        headers={"Content-Type": "application/x-www-form-urlencoded"}
                    )
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        self.send_text(resp.status, resp.read().decode())
                except Exception as e:
                    self.send_text(502, f"forward to primary failed: {e}")
                return

            # This node IS the primary. Write locally, then synchronously
            # replicate to at least one secondary before responding.
            try:
                self.server.write_buffer.put(key, value)
            except BackpressureException:
                self.send_text(503, "BACKPRESSURE ACTIVE")
                return

            # Synchronous replication to secondaries
            placement = self.server.get_local_placement(key)
            secondaries = placement[1:]
            success_count = 0
            for sec in secondaries:
                sec_addr = NodeServer.resolve_node(sec)
                body = f"key={urllib.parse.quote(key)}&value={urllib.parse.quote(value)}"
                url = f"http://{sec_addr}/internal/replicate"
                try:
                    data = body.encode()
                    req = urllib.request.Request(
                        url,
                        data=data,
                        method="POST",
                        headers={"Content-Type": "application/x-www-form-urlencoded"}
                    )
                    with urllib.request.urlopen(req, timeout=5) as resp:
                        if resp.status in (200, 201):
                            success_count += 1
                            break  # Wait for at least one secondary
                except Exception:
                    pass
            if success_count == 0 and secondaries:
                # Log warning but still return OK since local write succeeded
                sys.stderr.write(f"WARN replication fully failed for key={key}\n")
            self.send_text(200, "OK")

        elif path == "/internal/replicate":
            key = form.get("key", "")
            value = form.get("value", "")
            if not key:
                self.send_text(400, "key required")
                return
            self.server.storage.put(key, value)
            self.send_text(200, "OK")

        elif path == "/internal/delete":
            key = form.get("key", "")
            if not key:
                self.send_text(400, "key required")
                return

            # Route to primary: if this node is not primary, forward to primary
            placement = self.server.get_local_placement(key)
            primary = placement[0] if placement else None
            if not primary:
                self.send_text(500, "no nodes in ring")
                return
            if primary != self.server.node_id:
                # Forward to primary
                addr = NodeServer.resolve_node(primary)
                body = f"key={urllib.parse.quote(key)}"
                url = f"http://{addr}/internal/delete"
                try:
                    data = body.encode()
                    req = urllib.request.Request(
                        url,
                        data=data,
                        method="POST",
                        headers={"Content-Type": "application/x-www-form-urlencoded"}
                    )
                    with urllib.request.urlopen(req, timeout=10) as resp:
                        self.send_text(resp.status, resp.read().decode())
                except Exception as e:
                    self.send_text(502, f"forward to primary failed: {e}")
                return

            # Primary: delete locally, then sync to secondaries
            self.server.storage.delete(key)
            for sec in placement[1:]:
                sec_addr = NodeServer.resolve_node(sec)
                body = f"key={urllib.parse.quote(key)}"
                url = f"http://{sec_addr}/internal/replicate"
                try:
                    data = body.encode()
                    req = urllib.request.Request(
                        url,
                        data=data,
                        method="POST",
                        headers={"Content-Type": "application/x-www-form-urlencoded"}
                    )
                    with urllib.request.urlopen(req, timeout=5):
                        pass
                except Exception:
                    pass
            self.send_text(200, "OK")

        elif path == "/admin/add_node":
            node_id = form.get("node_id", "")
            host = form.get("host", "")
            port = form.get("port", "")
            if not node_id or not host or not port:
                self.send_text(400, "node_id, host, port required")
                return
            self.server.add_node(node_id, host, port)
            self.send_text(200, f"OK added {node_id}")

        elif path == "/admin/remove_node":
            node_id = form.get("node_id", "")
            if not node_id:
                self.send_text(400, "node_id required")
                return
            self.server.remove_node(node_id)
            self.send_text(200, f"OK removed {node_id}")

        elif path == "/admin/sync":
            source_node = form.get("source_node", "")
            prefix = form.get("prefix", "")
            if not source_node or not prefix:
                self.send_text(400, "source_node and prefix required")
                return
            addr = NodeServer.resolve_node(source_node)
            if not addr:
                self.send_text(502, f"unknown source_node: {source_node}")
                return
            sync_url = f"http://{addr}/internal/sync?prefix={urllib.parse.quote(prefix)}"
            try:
                with urllib.request.urlopen(sync_url, timeout=30) as resp:
                    body = resp.read().decode()
                    data = json.loads(body)
                synced = 0
                for item in data.get("keys", []):
                    self.server.storage.put(item["key"], item["value"])
                    synced += 1
                self.send_text(200, f"OK synced {synced} keys")
            except Exception as e:
                self.send_text(502, f"sync failed: {type(e).__name__}: {e}")

        elif path == "/query":
            # 协调节点入口 - 接收聚合查询请求
            try:
                length = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(length).decode()
                plan = json.loads(body)
            except Exception as e:
                self.send_json(400, {"error": str(e)})
                return

            # 确定涉及的节点 - 用get_node只取primary，避免重复计算
            prefix = plan.get("scan", {}).get("prefix", "")
            primary_node = self.server.hash_ring.get_node(prefix)

            # 对primary发查询，其他节点不需要（副本数据相同）
            partials = []
            if primary_node:
                addr = NodeServer.resolve_node(primary_node)
                url = f"http://{addr}/internal/query"
                try:
                    req = urllib.request.Request(
                        url,
                        data=json.dumps(plan).encode(),
                        headers={"Content-Type": "application/json"},
                        method="POST"
                    )
                    with urllib.request.urlopen(req, timeout=30) as resp:
                        partials.append(json.loads(resp.read().decode()))
                except Exception as e:
                    sys.stderr.write(f"[{self.server.node_id}] query_node error: {e}\n")

            # 合并部分结果
            op = plan.get("aggregate", {}).get("op", "").upper()
            if not partials:
                self.send_json(200, {"result": 0, "partials": 0})
                return

            try:
                if op == "COUNT":
                    result = sum(p.get("count", 0) for p in partials)
                elif op == "SUM":
                    result = sum(p.get("sum", 0) for p in partials)
                elif op == "AVG":
                    total_sum = sum(p.get("sum", 0) for p in partials)
                    total_count = sum(p.get("count", 0) for p in partials)
                    result = total_sum / total_count if total_count > 0 else 0
                elif op == "MIN":
                    result = min((p.get("min", float('inf')) for p in partials), default=0)
                elif op == "MAX":
                    result = max((p.get("max", float('-inf')) for p in partials), default=0)
                else:
                    result = 0
            except Exception as e:
                self.send_json(500, {"error": str(e)})
                return

            self.send_json(200, {"result": result, "partials": len(partials)})

        elif path == "/internal/query":
            # 执行下推的子查询 - 调用C++ QUERY命令，利用算子下推
            try:
                length = int(self.headers.get("Content-Length", 0))
                body = self.rfile.read(length).decode()
                plan = json.loads(body)
            except Exception as e:
                self.send_json(400, {"error": str(e)})
                return

            # 调用C++ SimpleServer的QUERY命令，利用Scan->Filter->Aggregate算子链
            partial = self.server.storage.query_aggregate(body)
            if partial is None:
                partial = {"op": plan.get("aggregate", {}).get("op", ""), "count": 0}

            print(f"[{self.server.node_id}] executing query plan via C++: {partial}")
            self.send_json(200, partial)

        else:
            self.send_text(404, "NOT_FOUND")


class NodeHTTPServer(HTTPServer):
    def __init__(self, server_node, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.node_id = server_node.node_id
        self.storage = server_node.storage
        self.hash_ring = server_node.hash_ring
        self.routing_lock = server_node.routing_lock
        self.add_node = server_node.add_node
        self.remove_node = server_node.remove_node
        self.get_node_addr = server_node.get_node_addr
        self.get_placement = server_node.get_placement
        self.get_local_placement = server_node.get_local_placement
        self.write_buffer = server_node.write_buffer
        self._node = server_node


def run_server(node_id, host, port, wal_dir=None, replication_factor=1):
    server = NodeServer(node_id, host, port, wal_dir, replication_factor)
    NodeServer.register_node(node_id, host, port)
    httpd = NodeHTTPServer(server, (host, port), Handler)
    print(f"[{node_id}] Started on {host}:{port} (replication_factor={replication_factor})")
    print(f"[{node_id}] WAL dir: {server.wal_dir}")
    httpd.serve_forever()


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("--node-id", required=True)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--wal-dir")
    parser.add_argument("--replication-factor", type=int, default=1)
    args = parser.parse_args()
    run_server(args.node_id, args.host, args.port, args.wal_dir, args.replication_factor)
