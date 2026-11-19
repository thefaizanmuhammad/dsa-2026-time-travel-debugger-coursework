#include "helper.h"
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

constexpr int MAX_VARS_PER_FRAME = 16;
constexpr int MAX_STACK_DEPTH = 64;
constexpr int MAX_JUMP = 1000000000;

struct Variable { std::string name; int32_t value; };
struct Frame {
    std::string func_name;
    int32_t argc;
    Variable argv[MAX_VARS_PER_FRAME];
    int32_t returnLine;
    Variable locals[MAX_VARS_PER_FRAME];
    int32_t localCount;
};
struct Snapshot { Frame callStack[MAX_STACK_DEPTH]; int32_t stackDepth; };
struct TTDBHeader { char magic[4]; int32_t version; int32_t stepCount; int64_t indexOffset; };
struct TdbgReader {
    std::ifstream file;
    TTDBHeader header{};
    std::vector<int64_t> index;
    std::string path;
};
struct DebugSession {
    bool active = false;
    TdbgReader reader;
    int32_t currentStep = 0;
};

namespace {
std::string lbHost;
int lbPort;

bool readExact(std::ifstream &file, char *out, size_t size) {
    return static_cast<bool>(file.read(out, static_cast<std::streamsize>(size)));
}
template <typename T> bool readValue(std::ifstream &file, T &value) {
    return readExact(file, reinterpret_cast<char *>(&value), sizeof(value));
}
bool readString(std::ifstream &file, std::string &value) {
    int32_t size;
    if (!readValue(file, size) || size < 0 || size > 1024 * 1024) return false;
    value.resize(static_cast<size_t>(size));
    return size == 0 || readExact(file, &value[0], static_cast<size_t>(size));
}
bool readVariable(std::ifstream &file, Variable &value) {
    return readString(file, value.name) && readValue(file, value.value);
}
bool readFrame(std::ifstream &file, Frame &frame) {
    if (!readString(file, frame.func_name) || !readValue(file, frame.argc) ||
        !readValue(file, frame.returnLine) || !readValue(file, frame.localCount) ||
        frame.argc < 0 || frame.argc > MAX_VARS_PER_FRAME ||
        frame.localCount < 0 || frame.localCount > MAX_VARS_PER_FRAME) return false;
    for (int i = 0; i < frame.argc; ++i)
        if (!readVariable(file, frame.argv[i])) return false;
    for (int i = 0; i < frame.localCount; ++i)
        if (!readVariable(file, frame.locals[i])) return false;
    return true;
}

bool openTdbg(const std::string &path, TdbgReader &reader) {
    reader.file.open(path, std::ios::binary);
    if (!reader.file) return false;
    reader.path = path;
    TTDBHeader &h = reader.header;
    if (!readExact(reader.file, h.magic, 4) || !readValue(reader.file, h.version) ||
        !readValue(reader.file, h.stepCount) || !readValue(reader.file, h.indexOffset) ||
        std::string(h.magic, 4) != "TTDB" || h.version != 1 ||
        h.stepCount < 1 || h.stepCount > 1000000 || h.indexOffset < 20) return false;
    reader.file.seekg(0, std::ios::end);
    std::streamoff length = reader.file.tellg();
    if (length < 0 || h.indexOffset > length ||
        static_cast<uint64_t>(length - h.indexOffset) !=
            static_cast<uint64_t>(h.stepCount) * sizeof(int64_t)) return false;
    reader.file.seekg(h.indexOffset);
    reader.index.resize(h.stepCount);
    int64_t previous = 19;
    for (int i = 0; i < h.stepCount; ++i) {
        if (!readValue(reader.file, reader.index[i]) || reader.index[i] <= previous ||
            reader.index[i] >= h.indexOffset) return false;
        previous = reader.index[i];
    }
    return reader.index.front() == 20;
}

bool readSnapshotAt(TdbgReader &reader, int32_t step, Snapshot &snapshot) {
    if (step < 0 || step >= reader.header.stepCount) return false;
    reader.file.clear();
    reader.file.seekg(reader.index[step]);
    if (!readValue(reader.file, snapshot.stackDepth) || snapshot.stackDepth < 0 ||
        snapshot.stackDepth > MAX_STACK_DEPTH) return false;
    for (int i = 0; i < snapshot.stackDepth; ++i)
        if (!readFrame(reader.file, snapshot.callStack[i])) return false;
    int64_t end = step + 1 < reader.header.stepCount ?
        reader.index[step + 1] : reader.header.indexOffset;
    return reader.file.tellg() == end;
}

void closeSession(DebugSession &session) {
    if (!session.active) return;
    session.reader.file.close();
    std::remove(session.reader.path.c_str());
    session.active = false;
}

void printSnapshot(int32_t step, int32_t total, const Snapshot &snapshot) {
    std::cout << "Step " << step + 1 << '/' << total << " | stack depth "
              << snapshot.stackDepth << '\n';
    for (int i = 0; i < snapshot.stackDepth; ++i) {
        const Frame &frame = snapshot.callStack[i];
        std::cout << "  " << frame.func_name << " (return " << frame.returnLine << ")\n";
        for (int j = 0; j < frame.argc; ++j)
            std::cout << "    arg " << frame.argv[j].name << " = " << frame.argv[j].value << '\n';
        for (int j = 0; j < frame.localCount; ++j)
            std::cout << "    " << frame.locals[j].name << " = " << frame.locals[j].value << '\n';
    }
}

bool showCurrent(DebugSession &session) {
    Snapshot snapshot{};
    if (!readSnapshotAt(session.reader, session.currentStep, snapshot)) {
        std::cout << "damaged .tdbg file\n";
        return false;
    }
    printSnapshot(session.currentStep, session.reader.header.stepCount, snapshot);
    return true;
}

bool receiveResponse(int fd, const std::string &path, std::string &error) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) { error = "cannot create download file"; return false; }
    bool gotStatus = false;
    unsigned char status = 0;
    std::string message;
    bool valid = wire::receive(fd, [&](const char *data, size_t size) {
        if (!gotStatus && size) {
            status = static_cast<unsigned char>(*data);
            gotStatus = true;
            ++data; --size;
        }
        if (status == 0) out.write(data, size);
        else if (status == 1 && message.size() + size < 65536) message.append(data, size);
        else return false;
        return static_cast<bool>(out);
    });
    out.close();
    if (!valid || !gotStatus) {
        error = "checksum mismatch, response corrupted";
        std::remove(path.c_str());
        return false;
    }
    if (status == 1) {
        error = message;
        std::remove(path.c_str());
        return false;
    }
    return true;
}

bool requestDebugFile(const std::string &source, const std::string &download,
                      std::string &error) {
    int fd = wire::connectTo(lbHost, lbPort);
    if (fd < 0) { error = "cannot connect to load balancer"; return false; }
    timeval timeout{30, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    if (!wire::sendFile(fd, source)) {
        error = "cannot upload source file";
        close(fd);
        return false;
    }
    shutdown(fd, SHUT_WR);
    bool ok = receiveResponse(fd, download, error);
    close(fd);
    return ok;
}

bool cmdStart(DebugSession &session, const std::string &source) {
    static unsigned counter = 0;
    std::string path = "ttdb_session_" + std::to_string(++counter) + ".tdbg";
    std::string error;
    if (!requestDebugFile(source, path, error)) {
        std::cout << error << '\n';
        return false;
    }
    TdbgReader candidate;
    Snapshot first{};
    if (!openTdbg(path, candidate) || !readSnapshotAt(candidate, 0, first)) {
        candidate.file.close();
        std::remove(path.c_str());
        std::cout << "server sent a damaged .tdbg file\n";
        return false;
    }
    closeSession(session);
    session.reader = std::move(candidate);
    session.currentStep = 0;
    session.active = true;
    printSnapshot(0, session.reader.header.stepCount, first);
    return true;
}

bool moveBy(DebugSession &session, int64_t delta) {
    if (!session.active) { std::cout << "start a session first\n"; return false; }
    int64_t target = static_cast<int64_t>(session.currentStep) + delta;
    if (target < 0 || target >= session.reader.header.stepCount) {
        std::cout << "step out of range\n";
        return false;
    }
    session.currentStep = static_cast<int32_t>(target);
    return showCurrent(session);
}

void printHelp() {
    std::cout << "Commands: start <file>, next, prv, jmp next <n>, jmp prv <n>, help, quit\n";
}

bool runCommand(DebugSession &session, const std::string &line, bool &quit) {
    std::istringstream input(line);
    std::vector<std::string> words;
    std::string word;
    while (input >> word) words.push_back(word);
    if (!words.empty() && words.front() == "ttdb") words.erase(words.begin());
    if (words.empty()) return true;
    if (words.size() == 2 && words[0] == "start") return cmdStart(session, words[1]);
    if (words.size() == 1 && words[0] == "next") return moveBy(session, 1);
    if (words.size() == 1 && words[0] == "prv") return moveBy(session, -1);
    if (words.size() == 3 && words[0] == "jmp" &&
        (words[1] == "next" || words[1] == "prv")) {
        try {
            size_t used = 0;
            long long amount = std::stoll(words[2], &used);
            if (used == words[2].size() && amount > 0 && amount <= MAX_JUMP)
                return moveBy(session, words[1] == "next" ? amount : -amount);
        } catch (...) {}
    }
    if (words.size() == 1 && words[0] == "help") { printHelp(); return true; }
    if (words.size() == 1 && (words[0] == "quit" || words[0] == "exit")) {
        quit = true; return true;
    }
    std::cout << "unknown command\n";
    printHelp();
    return false;
}
}

int main(int argc, char *argv[]) {
    if (argc != 3 || !wire::validPort(argv[2], lbPort)) {
        std::cerr << "Usage: client <lb_ip> <lb_port>\n";
        return 2;
    }
    lbHost = argv[1];
    DebugSession session;
    std::cout << "Time-Travel Debugger\n";
    printHelp();
    bool quit = false;
    std::string line;
    while (!quit && std::cout << "ttdb> " && std::getline(std::cin, line))
        runCommand(session, line, quit);
    closeSession(session);
    return 0;
}
