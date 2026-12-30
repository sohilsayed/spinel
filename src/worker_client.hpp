#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#ifdef _MSC_VER
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cstdint>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace spinel {

#ifdef _WIN32
using sock_t = SOCKET;
static constexpr sock_t INVALID_SOCK = INVALID_SOCKET;
inline void close_sock(sock_t s) { closesocket(s); }
#else
using sock_t = int;
static constexpr sock_t INVALID_SOCK = -1;
inline void close_sock(sock_t s) { close(s); }
#endif

struct RpcResult {
    int code = -1;
    long worker_ms = 0;
    std::string header_line;
    std::vector<std::string> files;
};

inline RpcResult worker_rpc(int port, const std::string& cmd, const std::vector<std::string>& lines, bool quiet = false) {
    RpcResult r;
    sock_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCK) return r;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        close_sock(fd);
        return r;
    }

    std::ostringstream payload;
    payload << cmd << "\n";
    for (const auto& l : lines) payload << l << "\n";
    payload << "END\n";
    std::string data = payload.str();
    size_t sent = 0;
    while (sent < data.size()) {
        int n = static_cast<int>(send(fd, data.data() + sent, static_cast<int>(data.size() - sent), 0));
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }

    std::string resp;
    char buf[4096];
    int n;
    while ((n = static_cast<int>(recv(fd, buf, sizeof(buf), 0))) > 0) {
        resp.append(buf, static_cast<size_t>(n));
    }
    close_sock(fd);

    if (resp.empty()) {
        if (!quiet && cmd != "SHUTDOWN" && cmd != "PING") {
            std::cerr << "[spinel] ERROR: SpinelWorker dropped the connection during " << cmd
                      << " (likely OutOfMemoryError or JVM crash — try restarting with a larger --worker-xmx).\n";
        }
        r.code = -1;
        return r;
    }

    std::istringstream iss(resp);
    std::string line;
    r.code = 1;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("CODE=", 0) == 0) {
            r.header_line = line;
            size_t sp = line.find(' ');
            r.code = std::stoi(line.substr(5, sp == std::string::npos ? std::string::npos : sp - 5));
            size_t msp = line.find("MS=");
            if (msp != std::string::npos) {
                size_t endp = line.find(' ', msp + 3);
                r.worker_ms = std::stol(line.substr(msp + 3, endp == std::string::npos ? std::string::npos : endp - (msp + 3)));
            }
        } else if (line.rfind("FILE:", 0) == 0) {
            r.files.push_back(line.substr(5));
        } else if (line.rfind("LOG:", 0) == 0 && !quiet) {
            std::cerr << "  " << line.substr(4) << "\n";
        }
    }
    return r;
}

} // namespace spinel
