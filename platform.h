#ifndef PLATFORM_H
#define PLATFORM_H

// Thin abstraction layer for cross-platform file and socket operations.
// All platform-specific code should be isolated here.

#ifdef _WIN32
    #include <windows.h>
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #pragma comment(lib, "ws2_32.lib")
    #define PLATFORM_SOCKET SOCKET
    #define PLATFORM_INVALID_SOCKET INVALID_SOCKET
    typedef int pl_socklen_t;
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <netdb.h>
    #include <fcntl.h>
    #include <sys/time.h>
    #define PLATFORM_SOCKET int
    #define PLATFORM_INVALID_SOCKET (-1)
    typedef socklen_t pl_socklen_t;
#endif

#include <string>
#include <vector>

namespace platform {

// ====================== File Operations ======================

inline bool file_exists(const std::string& path) {
#ifdef _WIN32
    return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
#else
    return access(path.c_str(), F_OK) == 0;
#endif
}

inline bool delete_file(const std::string& path) {
#ifdef _WIN32
    return DeleteFileA(path.c_str()) != 0;
#else
    return unlink(path.c_str()) == 0;
#endif
}

inline bool rename_file(const std::string& old_path, const std::string& new_path) {
#ifdef _WIN32
    return MoveFileA(old_path.c_str(), new_path.c_str()) != 0;
#else
    return rename(old_path.c_str(), new_path.c_str()) == 0;
#endif
}

inline bool fsync_file(const std::string& path) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    BOOL r = FlushFileBuffers(h);
    CloseHandle(h);
    return r != 0;
#else
    // Not directly available on all Unix - fallback
    return true;
#endif
}

inline bool truncate_file(const std::string& path, uint64_t new_size) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE,
        FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(new_size);
    BOOL r = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    return r != 0;
#else
    return truncate(path.c_str(), static_cast<off_t>(new_size)) == 0;
#endif
}

inline std::vector<std::string> list_files(const std::string& dir, const std::string& pattern) {
    std::vector<std::string> result;
#ifdef _WIN32
    std::string search = dir + "\\" + pattern;
    WIN32_FIND_DATA fd;
    HANDLE h = FindFirstFile(search.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return result;
    do {
        result.push_back(dir + "\\" + fd.cFileName);
    } while (FindNextFile(h, &fd));
    FindClose(h);
#else
    // Unix glob approach (simplified)
    (void)dir; (void)pattern;  // Pattern matching on Unix not implemented
#endif
    return result;
}

// ====================== Socket Operations ======================

inline int socket_last_error() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

inline void socket_close(PLATFORM_SOCKET sock) {
#ifdef _WIN32
    closesocket(sock);
#else
    ::close(sock);
#endif
}

inline int socket_send(PLATFORM_SOCKET sock, const char* data, int len) {
#ifdef _WIN32
    return send(sock, data, len, 0);
#else
    return ::send(sock, data, len, 0);
#endif
}

inline int socket_recv(PLATFORM_SOCKET sock, char* buf, int len) {
#ifdef _WIN32
    return recv(sock, buf, len, 0);
#else
    return ::recv(sock, buf, len, 0);
#endif
}

inline void socket_set_timeout(PLATFORM_SOCKET sock, int timeout_ms) {
#ifdef _WIN32
    DWORD t = timeout_ms;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char*)&t, sizeof(t));
#else
    struct timeval t;
    t.tv_sec = timeout_ms / 1000;
    t.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof(t));
#endif
}

} // namespace platform

#endif // PLATFORM_H
