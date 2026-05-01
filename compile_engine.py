#!/usr/bin/env python3
"""Compile the C++ storage engine into a CLI executable.

Strategy: compile source files to object files first (to avoid duplicate main()
conflicts), then link with our CLI wrapper that provides main().

All source files are compiled and linked together. Each source file that defines
main() is patched to rename it to XxxMain() to avoid symbol conflicts.
"""

import subprocess
import sys
import os
import platform
import tempfile
import shutil
import re

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
VCVARSALL = r"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvarsall.bat"
MSVC_BIN = r"C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.50.35717\bin\Hostx64\x64"

EXE_NAME = "storage_engine.exe" if platform.system() == "Windows" else "storage_engine"

# Source files to compile - only memtable_wal.cpp provides StorageEngine
# All other files have circular dependency issues with tag_index.h/sstable.cpp
# memtable_wal.cpp main() must be renamed to avoid conflict with _cli_wrap.cpp main()
SOURCE_FILES = [
    ("memtable_wal.cpp", "int main() {", "int StorageEngineMain() {"),
    ("sstable.cpp", "int main() {", "int SSTableMain() {"),
    ("tag_index.cpp", None, None),
    ("distributed.cpp", None, None),
    ("compaction_manager.cpp", None, None),
    ("query_operator.cpp", None, None),
    ("simple_server.cpp", None, None),
]


def find_msvc():
    if os.path.exists(VCVARSALL):
        cl_path = os.path.join(MSVC_BIN, "cl.exe")
        link_path = os.path.join(MSVC_BIN, "link.exe")
        if os.path.exists(cl_path) and os.path.exists(link_path):
            return cl_path, link_path
    return None, None


def patch_source(src_path):
    """Patch a source file: fix known bugs and rename main() if present."""
    with open(src_path, "r", encoding="utf-8", errors="replace") as f:
        content = f.read()

    original = content

    # Fix MSVC tellg() ambiguity in memtable_wal.cpp
    old_tellg = "in_file.tellg() + key_len + value_len > file_size"
    new_tellg = "static_cast<std::streamoff>(in_file.tellg()) + key_len + 4 + value_len > file_size"
    if old_tellg in content:
        content = content.replace(old_tellg, new_tellg)
        print(f"  Patched tellg bug in {os.path.basename(src_path)}")

    # Rename main() if present
    for src_name, main_pattern, main_replacement in SOURCE_FILES:
        if os.path.basename(src_path) == src_name and main_pattern:
            if main_pattern in content:
                content = content.replace(main_pattern, main_replacement)
                print(f"  Patched main() -> {main_replacement.split('(')[0]}() in {os.path.basename(src_path)}")
                break

    if content != original:
        # Write patched source next to original
        basename = os.path.basename(src_path)
        patched = os.path.join(SCRIPT_DIR, "_" + basename)
        with open(patched, "w", encoding="utf-8") as f:
            f.write(content)
        print(f"  Wrote patched -> {patched}")
        return patched
    return None


def compile():
    cl, link = find_msvc()
    is_msvc = cl is not None

    if not is_msvc:
        # Try MinGW
        for p in [r"C:\msys64\mingw64\bin\g++.exe", r"C:\msys64\usr\bin\g++.exe"]:
            if os.path.exists(p):
                cl = p
                break
        if cl is None:
            import shutil as sh
            for p in ["g++", "clang++"]:
                if sh.which(p):
                    cl = p
                    break
        if cl is None:
            print("ERROR: No C++ compiler found (tried MSVC, MinGW, g++, clang++)")
            sys.exit(1)

    # CLI wrapper source - our main() entry point
    # Inline TCP server handles: PUT, GET, SCAN, WRITE_BATCH, USAGE_RATIO, SHUTDOWN
    cli_main = r"""
// _cli_wrap.cpp - Minimal TCP server with StorageEngine

#include "memtable_wal.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iostream>
#include <string>
#include <vector>
#include <sstream>
#include <thread>
#include <mutex>
#include <atomic>

#pragma comment(lib, "ws2_32.lib")

static std::atomic<bool> g_running{true};

static std::vector<std::string> split(const std::string& s, char delim) {
    std::vector<std::string> parts;
    std::stringstream ss(s);
    std::string token;
    while (std::getline(ss, token, delim)) {
        parts.push_back(token);
    }
    return parts;
}

static std::string trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

static void send_response(SOCKET client, const std::string& response) {
    std::string resp = response;
    if (resp.empty() || resp[resp.size()-1] != '\n') resp += "\n";
    send(client, resp.c_str(), (int)resp.size(), 0);
}

static void handle_client(SOCKET client, StorageEngine* engine) {
    char buf[4096];
    std::string recv_buf;

    while (true) {
        int r = recv(client, buf, sizeof(buf) - 1, 0);
        if (r <= 0) break;
        buf[r] = '\0';
        recv_buf += buf;

        size_t pos;
        while ((pos = recv_buf.find('\n')) != std::string::npos) {
            std::string line = recv_buf.substr(0, pos);
            recv_buf.erase(0, pos + 1);
            line = trim(line);
            if (line.empty()) continue;

            auto parts = split(line, ' ');
            if (parts.empty()) {
                send_response(client, "ERROR empty command");
                continue;
            }

            std::string cmd = parts[0];
            if (cmd == "PUT") {
                if (parts.size() >= 3) {
                    std::string key = parts[1];
                    std::string value = parts[2];
                    for (size_t i = 3; i < parts.size(); ++i) {
                        value += " " + parts[i];
                    }
                    engine->put(key, value);
                    send_response(client, "OK");
                } else {
                    send_response(client, "ERROR PUT requires key and value");
                }
            }
            else if (cmd == "GET") {
                if (parts.size() >= 2) {
                    std::string key = parts[1];
                    auto [value, found] = engine->get(key);
                    if (found) {
                        send_response(client, "VALUE " + value);
                    } else {
                        send_response(client, "NOT_FOUND");
                    }
                } else {
                    send_response(client, "ERROR GET requires key");
                }
            }
            else if (cmd == "SCAN") {
                std::string start_key = (parts.size() >= 2) ? parts[1] : "";
                std::string end_key = (parts.size() >= 3) ? parts[2] : "";
                auto entries = engine->scan(start_key, end_key);
                std::string resp = "SCAN_RESULT " + std::to_string(entries.size());
                for (const auto& e : entries) {
                    resp += "\n" + e.key + "\n" + e.value;
                }
                send_response(client, resp);
            }
            else if (cmd == "WRITE_BATCH") {
                // Protocol: WRITE_BATCH\ncount\nkey1\nvalue1\nkey2\nvalue2\n...\nEND\n
                // Read count from recv_buf, then read count pairs
                std::string batch_data = recv_buf;
                recv_buf.clear();
                while (true) {
                    auto lines = split(batch_data, '\n');
                    if (lines.size() >= 2) {
                        int count = 0;
                        try { count = std::stoi(lines[0]); } catch (...) { count = -1; }
                        if (count > 0 && lines.size() >= (size_t)(2 + 2 * count)) {
                            WriteBatch batch;
                            size_t idx = 1;
                            for (int i = 0; i < count; ++i, idx += 2) {
                                batch.put(lines[idx], lines[idx + 1]);
                            }
                            engine->write(batch);
                            send_response(client, "OK");
                            break;
                        }
                    }
                    // Need more data
                    int r = recv(client, buf, sizeof(buf) - 1, 0);
                    if (r <= 0) { send_response(client, "ERR connection closed"); break; }
                    buf[r] = '\0';
                    batch_data += buf;
                }
            }
            else if (cmd == "USAGE_RATIO") {
                double ratio = engine->usage_ratio();
                send_response(client, "USAGE_RATIO " + std::to_string(ratio));
            }
            else if (cmd == "SHUTDOWN") {
                g_running = false;
                send_response(client, "OK shutting down");
                closesocket(client);
                return;
            }
            else {
                send_response(client, "ERROR unknown command: " + cmd);
            }
        }
    }
    closesocket(client);
}

static SOCKET create_server_socket(int port) {
    SOCKET listen_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock == INVALID_SOCKET) return INVALID_SOCKET;

    int reuse = 1;
    setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, (char*)&reuse, sizeof(reuse));

    sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_port = htons((u_short)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(listen_sock, (sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR) {
        closesocket(listen_sock);
        return INVALID_SOCKET;
    }

    if (listen(listen_sock, 10) == SOCKET_ERROR) {
        closesocket(listen_sock);
        return INVALID_SOCKET;
    }

    return listen_sock;
}

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cerr << "Usage: storage_engine <wal_path> [sstable_dir]" << std::endl;
        return 1;
    }

    std::string wal_path = argv[1];
    std::string sstable_dir = (argc >= 3) ? argv[2] : ".";

    WSADATA wsa_data;
    int wsa_err = WSAStartup(MAKEWORD(2, 2), &wsa_data);
    if (wsa_err != 0) {
        std::cerr << "WSAStartup failed: " << wsa_err << std::endl;
        return 1;
    }

    StorageEngine engine(wal_path, 64 * 1024 * 1024);
    std::cout << "[storage_engine] StorageEngine initialized" << std::endl;

    const int PORT = 18765;
    SOCKET listen_sock = create_server_socket(PORT);
    if (listen_sock == INVALID_SOCKET) {
        std::cerr << "Failed to create server socket on port " << PORT << std::endl;
        WSACleanup();
        return 1;
    }

    std::cout << "[storage_engine] TCP server listening on port " << PORT << std::endl;
    std::cout << "[storage_engine] Commands: PUT key value, GET key, SCAN [start] [end], WRITE_BATCH BEGIN...WRITE_BATCH END, USAGE_RATIO, SHUTDOWN" << std::endl;

    while (g_running) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(listen_sock, &read_fds);

        struct timeval tv;
        tv.tv_sec = 1;
        tv.tv_usec = 0;

        int sel = select(0, &read_fds, NULL, NULL, &tv);
        if (sel < 0) break;
        if (sel == 0) continue;

        if (FD_ISSET(listen_sock, &read_fds)) {
            sockaddr_in client_addr;
            int client_len = sizeof(client_addr);
            SOCKET client = accept(listen_sock, (sockaddr*)&client_addr, &client_len);
            if (client != INVALID_SOCKET) {
                std::thread t(handle_client, client, &engine);
                t.detach();
            }
        }
    }

    closesocket(listen_sock);
    WSACleanup();
    std::cout << "[storage_engine] Shutdown complete" << std::endl;
    return 0;
}
"""

    cli_src = os.path.join(SCRIPT_DIR, "_cli_wrap.cpp")
    with open(cli_src, "w") as f:
        f.write(cli_main)
    print(f"Wrote CLI wrapper -> {cli_src}")

    # Patch all source files and collect their paths
    patched_sources = {}
    for src_name, _, _ in SOURCE_FILES:
        src_path = os.path.join(SCRIPT_DIR, src_name)
        if os.path.exists(src_path):
            patched = patch_source(src_path)
            patched_sources[src_name] = patched if patched else src_path
        else:
            print(f"WARNING: Source file not found: {src_path}")
            patched_sources[src_name] = None

    exe_path = os.path.join(SCRIPT_DIR, EXE_NAME)
    tmpdir = tempfile.mkdtemp()

    try:
        if is_msvc:
            vcvars = VCVARSALL.replace("\\", "/")
            cli_src_f = cli_src.replace("\\", "/")

            # Build cl.exe and link.exe commands
            cl_cmds = []
            link_objs = []

            # Compile CLI wrapper
            cli_obj = os.path.join(tmpdir, "cli.obj")
            cli_obj_f = cli_obj.replace("\\", "/")
            link_objs.append(cli_obj_f)
            cl_cmds.append(f'cl.exe /c /std:c++17 /O2 /EHsc /Fo:"{cli_obj_f}" "{cli_src_f}"')

            # Compile each source
            for src_name, _, _ in SOURCE_FILES:
                patched = patched_sources.get(src_name)
                if patched is None:
                    continue
                obj_name = "_" + src_name.replace(".cpp", ".obj")
                src_obj = os.path.join(tmpdir, obj_name)
                src_obj_f = src_obj.replace("\\", "/")
                src_f = patched.replace("\\", "/")
                link_objs.append(src_obj_f)
                cl_cmds.append(f'cl.exe /c /std:c++17 /O2 /EHsc /Fo:"{src_obj_f}" "{src_f}"')

            # Link all objects
            link_cmd = f'link.exe /OUT:"{exe_path.replace("\\", "/")}" ' + " ".join(link_objs)
            if platform.system() == "Windows":
                link_cmd += " ws2_32.lib advapi32.lib crypt32.lib"

            bat_content = f'@echo off\ncall "{vcvars}" x64\n'
            for c in cl_cmds:
                bat_content += c + "\nif errorlevel 1 exit /b 1\n"
            bat_content += link_cmd + "\nif errorlevel 1 exit /b 1\n"

            bat_path = os.path.join(SCRIPT_DIR, "_compile.bat")
            with open(bat_path, "w") as f:
                f.write(bat_content)

            r = subprocess.run(
                ["cmd.exe", "/c", bat_path],
                capture_output=True, text=True, cwd=SCRIPT_DIR
            )
            os.remove(bat_path)

            if r.returncode != 0:
                print("BAT stdout:", r.stdout[-3000:])
                print("BAT stderr:", r.stderr[-3000:])
                sys.exit(1)
        else:
            # MinGW / g++ approach
            cxx = cl

            # Compile CLI wrapper
            cli_obj = os.path.join(tmpdir, "cli.o")
            r1 = subprocess.run(
                [cxx, "-std=c++17", "-O2", "-c", "-o", cli_obj, cli_src],
                capture_output=True, text=True, cwd=SCRIPT_DIR
            )
            if r1.returncode != 0:
                print("CLI compile stdout:", r1.stdout)
                print("CLI compile stderr:", r1.stderr)
                sys.exit(1)

            # Compile each source
            objs = [cli_obj]
            for src_name, _, _ in SOURCE_FILES:
                patched = patched_sources.get(src_name)
                if patched is None:
                    continue
                obj_name = "_" + src_name.replace(".cpp", ".o")
                src_obj = os.path.join(tmpdir, obj_name)
                r2 = subprocess.run(
                    [cxx, "-std=c++17", "-O2", "-c", "-o", src_obj, patched],
                    capture_output=True, text=True, cwd=SCRIPT_DIR
                )
                if r2.returncode != 0:
                    print(f"Compile {src_name} stdout:", r2.stdout)
                    print(f"Compile {src_name} stderr:", r2.stderr)
                    sys.exit(1)
                objs.append(src_obj)

            # Link all objects
            link_args = [cxx, "-o", exe_path] + objs
            if platform.system() == "Windows":
                link_args.append("-lws2_32")
            r3 = subprocess.run(
                link_args,
                capture_output=True, text=True
            )
            if r3.returncode != 0:
                print("Link stdout:", r3.stdout)
                print("Link stderr:", r3.stderr)
                sys.exit(1)

    finally:
        # Cleanup temp files
        shutil.rmtree(tmpdir, ignore_errors=True)
        # NOTE: Patched source files (_*.cpp) are NOT cleaned up intentionally for debugging

    print(f"Compiled successfully: {exe_path}")
    return exe_path


if __name__ == "__main__":
    compile()
