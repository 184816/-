#ifndef SIMPLE_SERVER_H
#define SIMPLE_SERVER_H

#include <string>

class StorageEngine;
class CompactionManager;

class SimpleServer {
public:
    SimpleServer(StorageEngine* engine, CompactionManager* cm, int port);
    ~SimpleServer();
    void serve();

private:
    void handle_connection(int client_fd);
    std::string read_command(int fd);
    void send_response(int fd, const std::string& resp);

    StorageEngine* engine_;
    CompactionManager* cm_;
    int port_;
};

#endif // SIMPLE_SERVER_H
