#pragma once

// A tiny HTTP peer on 127.0.0.1 for transport tests. It exists for what a
// mock can't show: the bytes that really go out, and what happens when the
// other side hangs up. Nothing leaves the machine; the port is chosen by the
// OS, so parallel test runs don't collide.
//
// It serves one connection on its own thread. The handler must not use
// doctest checks: record what you saw, call wait(), then check.

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace corvus_test {

#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket kNoSocket = INVALID_SOCKET;
inline void closeSocket(Socket s) { ::closesocket(s); }
#else
using Socket = int;
constexpr Socket kNoSocket = -1;
inline void closeSocket(Socket s) { ::close(s); }
#endif

// The server's side of one connection. Every read gives up after 5 seconds,
// so a broken test fails instead of hanging.
class Connection {
public:
    explicit Connection(Socket s) : socket_(s) {
#ifdef _WIN32
        const DWORD timeout = 5000;
#else
        const timeval timeout{5, 0};
#endif
        ::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
                     sizeof timeout);
#ifdef SO_NOSIGPIPE
        const int on = 1;
        ::setsockopt(socket_, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
    }
    ~Connection() { close(); }
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // The request line and headers, including the blank line.
    std::string readHead() {
        std::size_t end = std::string::npos;
        while ((end = buffer_.find("\r\n\r\n")) == std::string::npos) {
            if (!readMore()) return {};
        }
        return take(end + 4);
    }

    // The next `size` body bytes (fewer if the client stops sending).
    std::string readBody(std::size_t size) {
        while (buffer_.size() < size && readMore()) {
        }
        return take(std::min(size, buffer_.size()));
    }

    void send(const std::string& bytes) {
#ifdef MSG_NOSIGNAL
        const int flags = MSG_NOSIGNAL;
#else
        const int flags = 0;
#endif
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            const auto n = ::send(socket_, bytes.data() + sent,
                                  static_cast<int>(bytes.size() - sent), flags);
            if (n <= 0) return;
            sent += static_cast<std::size_t>(n);
        }
    }

    // Says "I'm done sending" first, then closes. Closing with unread input
    // resets the connection, so the client's next write fails.
    void close() {
        if (socket_ == kNoSocket) return;
#ifdef _WIN32
        ::shutdown(socket_, SD_SEND);
#else
        ::shutdown(socket_, SHUT_WR);
#endif
        closeSocket(socket_);
        socket_ = kNoSocket;
    }

private:
    bool readMore() {
        char chunk[4096];
        const auto n = ::recv(socket_, chunk, sizeof chunk, 0);
        if (n <= 0) return false;
        buffer_.append(chunk, static_cast<std::size_t>(n));
        return true;
    }

    std::string take(std::size_t n) {
        std::string out = buffer_.substr(0, n);
        buffer_.erase(0, n);
        return out;
    }

    Socket socket_;
    std::string buffer_;
};

class LocalServer {
public:
    using Handler = std::function<void(Connection&)>;

    explicit LocalServer(Handler handler) : handler_(std::move(handler)) {
#ifdef _WIN32
        WSADATA data;
        if (::WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("WSAStartup");
#endif
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listener_ == kNoSocket) throw std::runtime_error("socket");
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;  // the OS picks a free port
        socklen_t length = sizeof address;
        auto* raw = reinterpret_cast<sockaddr*>(&address);
        if (::bind(listener_, raw, sizeof address) != 0 || ::listen(listener_, 1) != 0 ||
            ::getsockname(listener_, raw, &length) != 0) {
            closeSocket(listener_);
            throw std::runtime_error("cannot listen on 127.0.0.1");
        }
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { serve(); });
    }

    ~LocalServer() {
        stop_ = true;
        wait();
        closeSocket(listener_);
#ifdef _WIN32
        ::WSACleanup();
#endif
    }
    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/v1/x"; }

    // Returns once the handler has finished.
    void wait() {
        if (thread_.joinable()) thread_.join();
    }

private:
    void serve() {
        // Polls instead of blocking in accept(), so a test whose client never
        // connects can still shut the server down.
        while (!stop_) {
            fd_set ready;
            FD_ZERO(&ready);
            FD_SET(listener_, &ready);
            timeval pause{0, 20'000};
            if (::select(static_cast<int>(listener_) + 1, &ready, nullptr, nullptr, &pause) <= 0) {
                continue;
            }
            const Socket s = ::accept(listener_, nullptr, nullptr);
            if (s == kNoSocket) continue;
            Connection connection(s);
            handler_(connection);
            return;
        }
    }

    Handler handler_;
    Socket listener_ = kNoSocket;
    int port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace corvus_test
