#include "helper.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <thread>

struct ClientInfo {
    int sock;
    std::string address;
    int port;
    std::time_t arrivedAt;
};

template <typename T> class Queue {
    struct Node { T value; Node *next; };
    Node *front = nullptr, *rear = nullptr;
    int count = 0;
public:
    ~Queue() { while (!isEmpty()) dequeue(); }
    void enqueue(const T &value) {
        Node *node = new Node{value, nullptr};
        if (rear) rear->next = node; else front = node;
        rear = node;
        ++count;
    }
    T dequeue() {
        if (!front) throw std::runtime_error("empty queue");
        Node *node = front;
        T value = node->value;
        front = node->next;
        if (!front) rear = nullptr;
        delete node;
        --count;
        return value;
    }
    bool isEmpty() const { return !front; }
    int size() const { return count; }
};

namespace {
constexpr int MAX_PENDING = 8;
constexpr int WAIT_SECONDS = 30;
volatile std::sig_atomic_t running = 1;
Queue<ClientInfo> pending;
std::mutex queueMutex;
std::condition_variable queueReady;
std::string serverHost;
int serverPort;

void onSignal(int) { running = 0; }

int backend() {
    int fd = wire::connectTo(serverHost, serverPort);
    if (fd >= 0) { wire::setSocketTimeout(fd, WAIT_SECONDS); return fd; }
    std::string command = "./server " + std::to_string(serverPort) + " &";
    if (std::system(command.c_str()) != 0) return -1;
    for (int attempt = 0; attempt < 50; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fd = wire::connectTo(serverHost, serverPort);
        if (fd >= 0) { wire::setSocketTimeout(fd, WAIT_SECONDS); return fd; }
    }
    return -1;
}

// A bad trailer is withheld, so the receiver cannot accept a truncated stream.
bool relayVerified(int from, int to, size_t limit) {
    wire::TrailerChecker checker;
    char buf[wire::BUFFER_SIZE];
    size_t total = 0;
    while (true) {
        ssize_t n = recv(from, buf, sizeof(buf), 0);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (n == 0) break;
        total += static_cast<size_t>(n);
        if (total > limit + 5) return false;
        if (!checker.feed(buf, static_cast<size_t>(n), [&](const char *data, size_t size) {
            return wire::sendAll(to, data, size);
        })) return false;
    }
    return checker.valid() && wire::sendTrailer(to, checker.runningCrc());
}

void relayOne(ClientInfo client) {
    int server = backend();
    if (server < 0) {
        wire::sendText(client.sock, 1, "backend server failed to start");
        close(client.sock);
        return;
    }
    bool uploaded = relayVerified(client.sock, server, wire::MAX_UPLOAD + 1);
    shutdown(server, SHUT_WR);
    if (!uploaded) {
        close(server);
        wire::sendText(client.sock, 1, "upload checksum mismatch");
        close(client.sock);
        return;
    }
    relayVerified(server, client.sock, SIZE_MAX - 5);
    close(server);
    close(client.sock);
}

void acceptLoop(int listener) {
    while (running) {
        pollfd ready{listener, POLLIN, 0};
        int polled = poll(&ready, 1, 200);
        if (polled <= 0 || !(ready.revents & POLLIN)) continue;
        sockaddr_in addr{};
        socklen_t length = sizeof(addr);
        int fd = accept(listener, reinterpret_cast<sockaddr *>(&addr), &length);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (running) std::perror("accept");
            continue;
        }
        wire::setSocketTimeout(fd, WAIT_SECONDS);
        char address[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &addr.sin_addr, address, sizeof(address));
        ClientInfo client{fd, address, ntohs(addr.sin_port), std::time(nullptr)};
        std::unique_lock<std::mutex> lock(queueMutex);
        if (pending.size() >= MAX_PENDING) {
            lock.unlock();
            wire::sendText(fd, 1, "server busy, try again later");
            close(fd);
        } else {
            pending.enqueue(client);
            lock.unlock();
            queueReady.notify_one();
        }
    }
}

void dispatcherLoop() {
    while (running) {
        std::unique_lock<std::mutex> lock(queueMutex);
        queueReady.wait_for(lock, std::chrono::milliseconds(200), [] {
            return !pending.isEmpty() || !running;
        });
        if (pending.isEmpty()) continue;
        ClientInfo client = pending.dequeue();
        lock.unlock();
        if (std::time(nullptr) - client.arrivedAt >= WAIT_SECONDS) {
            close(client.sock);
            continue;
        }
        relayOne(client);
    }
    std::lock_guard<std::mutex> lock(queueMutex);
    while (!pending.isEmpty()) close(pending.dequeue().sock);
}
}

int main(int argc, char *argv[]) {
    int listenPort = 5000;
    if (argc != 3 && argc != 4) {
        std::cerr << "Usage: load_balancer <server_ip> <server_port> [listen_port]\n";
        return 2;
    }
    serverHost = argv[1];
    if (!wire::validPort(argv[2], serverPort) ||
        (argc == 4 && !wire::validPort(argv[3], listenPort))) return 2;
    int listener = wire::listenOn(listenPort);
    if (listener < 0) {
        std::cerr << "Cannot listen on port " << listenPort << '\n';
        return 1;
    }
    std::signal(SIGINT, onSignal);
    std::thread acceptor(acceptLoop, listener);
    dispatcherLoop();
    shutdown(listener, SHUT_RDWR);
    close(listener);
    acceptor.join();
    return 0;
}
