#!/usr/bin/env python3
"""Python TCP client for storage engine commands."""

import socket
import json

DEFAULT_TCP_PORT = 18765


class StorageCLI:
    """TCP client for storage engine commands."""

    def __init__(self, wal_path=None, exe_path=None, tcp_port=DEFAULT_TCP_PORT):
        self.wal_path = wal_path
        self.exe_path = exe_path
        self.tcp_port = tcp_port

    def _send_command(self, *args, multi_line=False):
        """Send command via TCP, receive response.
        By default uses space-separated single-line format.
        Set multi_line=True for commands like WRITE_BATCH that need newlines.
        """
        if multi_line:
            # Multi-line format: each arg on its own line, END marker
            lines = list(args)
            if lines[-1] != "END":
                lines.append("END")
            cmd = "\n".join(lines) + "\n"
        else:
            # Space-separated single-line format
            cmd = " ".join(args) + "\n"

        try:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.settimeout(10)
            sock.connect(("127.0.0.1", self.tcp_port))
            sock.sendall(cmd.encode())
            data = b""
            while True:
                chunk = sock.recv(4096)
                if not chunk:
                    break
                data += chunk
                if b"\n" in data:
                    break
            sock.close()
            return data.decode().strip()
        except ConnectionRefusedError:
            return "ERR: connection refused - is storage_engine running?"
        except Exception as e:
            return f"ERR: {e}"

    def put(self, key, value):
        resp = self._send_command("PUT", key, value)
        return "OK" in resp

    def get(self, key):
        resp = self._send_command("GET", key)
        if resp.startswith("VALUE "):
            return resp[6:]
        return None

    def delete(self, key):
        resp = self._send_command("DELETE", key)
        return "OK" in resp

    def scan(self, start_key, end_key):
        resp = self._send_command("SCAN", start_key, end_key)
        results = []
        if resp.startswith("SCAN_RESULT "):
            # Format: SCAN_RESULT count\nkey1\nvalue1\nkey2\nvalue2\n...
            lines = resp.split("\n")
            if len(lines) >= 1:
                parts = lines[0].split(" ", 1)
                if len(parts) >= 2:
                    count = int(parts[1])
                    # key/value pairs on alternating lines: lines[1]=key, lines[2]=value, etc.
                    idx = 1
                    for i in range(count):
                        if idx + 1 < len(lines):
                            key = lines[idx].strip()
                            value = lines[idx + 1].strip()
                            results.append({"key": key, "value": value})
                            idx += 2
        return results

    def write_batch(self, operations):
        """operations = [('put', key, value), ...]"""
        count = len(operations)
        lines = ["WRITE_BATCH", str(count)]
        for op in operations:
            lines.append(op[1])
            lines.append(op[2] if len(op) > 2 else "")
        resp = self._send_command(*lines, multi_line=True)
        return "OK" in resp

    def get_usage_ratio(self):
        resp = self._send_command("USAGE_RATIO")
        try:
            # Response is "USAGE_RATIO <value>" - extract the value
            parts = resp.split()
            if len(parts) >= 2:
                return float(parts[1])
            return float(resp)
        except:
            return 0.0

    def is_backpressure_active(self):
        resp = self._send_command("BACKPRESSURE")
        return "ACTIVE" in resp

    def query_aggregate(self, json_plan):
        resp = self._send_command("QUERY", json_plan)
        try:
            return json.loads(resp)
        except:
            return None

    def flush(self):
        resp = self._send_command("FLUSH")
        return "OK" in resp
