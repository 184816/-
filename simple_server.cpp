#include "simple_server.h"

#define HAS_EXECUTE_QUERY 1

#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
#endif

#include "memtable_wal.h"
#include "compaction_manager.h"
#include "platform.h"

#include <iostream>
#include <sstream>
#include <vector>
#include <cstring>
#include <algorithm>

// ====================== Helper Functions ======================

static std::vector<std::string> split_lines(const std::string& data) {
    std::vector<std::string> lines;
    std::istringstream stream(data);
    std::string line;
    while (std::getline(stream, line)) {
        lines.push_back(line);
    }
    return lines;
}

// ====================== SimpleServer Implementation ======================

SimpleServer::SimpleServer(StorageEngine* engine, CompactionManager* cm, int port)
    : engine_(engine), cm_(cm), port_(port) {
#ifdef _WIN32
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
#endif
}

SimpleServer::~SimpleServer() {
#ifdef _WIN32
    WSACleanup();
#endif
}

void SimpleServer::serve() {
    platform::PLATFORM_SOCKET server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == platform::PLATFORM_INVALID_SOCKET) {
        std::cerr << "Failed to create socket" << std::endl;
        return;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&opt, sizeof(opt));

    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port_));

    if (bind(server_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        std::cerr << "Failed to bind to port " << port_ << std::endl;
        platform::socket_close(server_fd);
        return;
    }

    if (listen(server_fd, 10) < 0) {
        std::cerr << "Failed to listen on port " << port_ << std::endl;
        platform::socket_close(server_fd);
        return;
    }

    std::cout << "SimpleServer listening on localhost:" << port_ << std::endl;

    while (true) {
        struct sockaddr_in client_addr;
        pl_socklen_t client_len = sizeof(client_addr);
        platform::PLATFORM_SOCKET client_fd = accept(server_fd, (struct sockaddr*)&client_addr, &client_len);

        if (client_fd == platform::PLATFORM_INVALID_SOCKET) {
            std::cerr << "Failed to accept connection" << std::endl;
            continue;
        }

        handle_connection(static_cast<int>(client_fd));

        platform::socket_close(client_fd);
    }

    platform::socket_close(server_fd);
}

void SimpleServer::handle_connection(int client_fd) {
    std::string command = read_command(client_fd);
    if (command.empty()) {
        return;
    }

    std::vector<std::string> lines = split_lines(command);
    if (lines.empty()) {
        send_response(client_fd, "ERR empty command");
        return;
    }

    std::string cmd = lines[0];

    if (cmd == "PUT") {
        if (lines.size() >= 3) {
            std::string key = lines[1];
            std::string value = lines[2];
            engine_->put(key, value);
            send_response(client_fd, "OK");
        } else {
            send_response(client_fd, "ERR invalid PUT format");
        }
    }
    else if (cmd == "GET") {
        if (lines.size() >= 2) {
            std::string key = lines[1];
            auto [value, found] = engine_->get(key);
            if (found) {
                send_response(client_fd, "VALUE " + value);
            } else {
                send_response(client_fd, "NOT_FOUND");
            }
        } else {
            send_response(client_fd, "ERR invalid GET format");
        }
    }
    else if (cmd == "DELETE") {
        if (lines.size() >= 2) {
            std::string key = lines[1];
            engine_->del(key);
            send_response(client_fd, "OK");
        } else {
            send_response(client_fd, "ERR invalid DELETE format");
        }
    }
    else if (cmd == "SCAN") {
        if (lines.size() >= 3) {
            std::string start_key = lines[1];
            std::string end_key = lines[2];
            std::vector<KVEntry> results = engine_->scan(start_key, end_key);
            std::ostringstream resp;
            resp << "SCAN\n" << results.size();
            for (const auto& entry : results) {
                resp << "\n" << entry.key << "\n" << entry.value;
            }
            send_response(client_fd, resp.str());
        } else {
            send_response(client_fd, "SCAN\n0");
        }
    }
    else if (cmd == "WRITE_BATCH") {
        if (lines.size() >= 2) {
            int count = std::stoi(lines[1]);
            WriteBatch batch;
            size_t idx = 2;
            bool valid = true;
            for (int i = 0; i < count; i++) {
                if (idx + 1 >= lines.size()) {
                    valid = false;
                    break;
                }
                std::string k = lines[idx];
                std::string v = lines[idx + 1];
                batch.put(k, v);
                idx += 2;
            }
            if (valid) {
                engine_->write(batch);
                send_response(client_fd, "OK");
            } else {
                send_response(client_fd, "ERR invalid WRITE_BATCH format");
            }
        } else {
            send_response(client_fd, "ERR invalid WRITE_BATCH format");
        }
    }
    else if (cmd == "USAGE_RATIO") {
        double ratio = engine_->usage_ratio();
        std::ostringstream resp;
        resp << std::fixed << ratio;
        send_response(client_fd, resp.str());
    }
    else if (cmd == "BACKPRESSURE") {
        bool active = engine_->backpressure_active();
        send_response(client_fd, active ? "ACTIVE" : "INACTIVE");
    }
    else if (cmd == "FLUSH") {
        cm_->flush_memtable(engine_->memtable());
        send_response(client_fd, "OK");
    }
    else if (cmd == "QUERY") {
        if (lines.size() >= 2) {
            std::string json = lines[1];
            #ifdef HAS_EXECUTE_QUERY
            std::string result = engine_->execute_query(json);
            send_response(client_fd, result);
            #else
            send_response(client_fd, "ERR not implemented");
            #endif
        } else {
            send_response(client_fd, "ERR invalid QUERY format");
        }
    }
    else {
        send_response(client_fd, "ERR unknown command: " + cmd);
    }
}

std::string SimpleServer::read_command(int fd) {
    std::string data;
    char buf[1024];
    const std::string end_marker = "\nEND\n";
    const std::string end_marker_alt = "\nEND\r\n";

    while (true) {
        int n = platform::socket_recv(fd, buf, sizeof(buf) - 1);
        if (n <= 0) {
            return "";
        }
        buf[n] = '\0';
        data += buf;

        if (data.find(end_marker) != std::string::npos ||
            data.find(end_marker_alt) != std::string::npos) {
            size_t pos = data.find(end_marker);
            if (pos != std::string::npos) {
                data = data.substr(0, pos);
            } else {
                pos = data.find(end_marker_alt);
                if (pos != std::string::npos) {
                    data = data.substr(0, pos);
                }
            }
            break;
        }
    }

    if (!data.empty() && data.back() == '\r') {
        data.pop_back();
    }

    return data;
}

void SimpleServer::send_response(int fd, const std::string& resp) {
    std::string to_send = resp + "\n";
    platform::socket_send(fd, to_send.c_str(), static_cast<int>(to_send.size()));
}
