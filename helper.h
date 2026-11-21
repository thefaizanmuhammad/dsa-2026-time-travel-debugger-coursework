#pragma once

#include <arpa/inet.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace wire {
constexpr size_t BUFFER_SIZE = 64 * 1024;
constexpr uint64_t MAX_UPLOAD = 15ULL * 1024 * 1024;

inline uint32_t crcUpdate(uint32_t crc, const char *data, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<unsigned char>(data[i]);
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return crc;
}

inline bool sendAll(int fd, const char *data, size_t size) {
    while (size) {
        ssize_t sent = send(fd, data, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return false;
        data += sent;
        size -= static_cast<size_t>(sent);
    }
    return true;
}

inline bool sendTrailer(int fd, uint32_t crc) {
    uint32_t value = htonl(~crc);
    return sendAll(fd, reinterpret_cast<const char *>(&value), sizeof(value));
}

inline bool sendText(int fd, unsigned char status, const std::string &message) {
    char first = static_cast<char>(status);
    uint32_t crc = crcUpdate(0xffffffffU, &first, 1);
    crc = crcUpdate(crc, message.data(), message.size());
    return sendAll(fd, &first, 1) && sendAll(fd, message.data(), message.size()) && sendTrailer(fd, crc);
}

inline bool sendFile(int fd, const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    char first = 0;
    uint32_t crc = crcUpdate(0xffffffffU, &first, 1);
    if (!sendAll(fd, &first, 1)) return false;
    char buf[BUFFER_SIZE];
    while (file) {
        file.read(buf, sizeof(buf));
        std::streamsize n = file.gcount();
        if (n) {
            crc = crcUpdate(crc, buf, static_cast<size_t>(n));
            if (!sendAll(fd, buf, static_cast<size_t>(n))) return false;
        }
    }
    return !file.bad() && sendTrailer(fd, crc);
}

// The final four bytes are retained until EOF, so payload consumers never see the trailer.
class TrailerChecker {
    char tail[4]{};
    size_t tailSize = 0;
    uint32_t crc = 0xffffffffU;
public:
    bool feed(const char *data, size_t size, const std::function<bool(const char *, size_t)> &payload) {
        char ready[BUFFER_SIZE];
        size_t count = 0;
        for (size_t i = 0; i < size; ++i) {
            if (tailSize < 4) { tail[tailSize++] = data[i]; continue; }
            ready[count++] = tail[0];
            std::memmove(tail, tail + 1, 3);
            tail[3] = data[i];
        }
        crc = crcUpdate(crc, ready, count);
        if (count && !payload(ready, count)) return false;
        return true;
    }
    bool valid() const {
        if (tailSize != 4) return false;
        uint32_t expected;
        std::memcpy(&expected, tail, 4);
        return ntohl(expected) == ~crc;
    }
    uint32_t runningCrc() const { return crc; }
};

inline bool receive(int fd, const std::function<bool(const char *, size_t)> &payload,
                    size_t maxBytes = SIZE_MAX) {
    TrailerChecker checker;
    char buf[BUFFER_SIZE];
    size_t bytes = 0;
    while (true) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) return checker.valid();
        bytes += static_cast<size_t>(n);
        if (maxBytes != SIZE_MAX && bytes > maxBytes + 5) return false;
        if (!checker.feed(buf, static_cast<size_t>(n), payload)) return false;
    }
}

inline int listenOn(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) || listen(fd, 16)) {
        close(fd); return -1;
    }
    return fd;
}

inline int connectTo(const std::string &host, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
        connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr))) {
        close(fd); return -1;
    }
    return fd;
}

inline void setSocketTimeout(int fd, int seconds) {
    timeval timeout{seconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

inline bool validPort(const char *text, int &port) {
    try {
        std::string s(text);
        size_t used = 0;
        int value = std::stoi(s, &used);
        if (used != s.size() || value < 1 || value > 65535) return false;
        port = value;
        return true;
    } catch (...) { return false; }
}
}
