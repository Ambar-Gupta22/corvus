// The real transport against a real socket on 127.0.0.1. Only for behavior a
// mock can't show; everything else belongs in test_transport_contract.cpp.

#include "local_server.h"

#include <doctest/doctest.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <string>
#include <utility>

#ifndef _WIN32
#include <pthread.h>
#include <signal.h>
#endif

#include "corvus/http_transport.h"

using namespace corvus;
using corvus_test::Connection;
using corvus_test::LocalServer;

namespace {

constexpr std::size_t kLargeBody = 8 * 1024 * 1024;  // more than socket buffers hold

HttpRequest post(const LocalServer& server, std::size_t bodySize) {
    HttpRequest r;
    r.url = server.url();
    r.body = std::string(bodySize, 'x');
    r.readTimeout = std::chrono::seconds(10);
    return r;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Lets the client start its upload, then hangs up in the middle of it.
void hangUpMidUpload(Connection& c) {
    const std::string head = lower(c.readHead());
    if (head.find("expect: 100-continue") != std::string::npos) {
        c.send("HTTP/1.1 100 Continue\r\n\r\n");
    }
    c.readBody(1000);
    c.close();
}

#ifndef _WIN32
bool sigpipeBlocked() {
    sigset_t mask;
    sigemptyset(&mask);
    pthread_sigmask(SIG_BLOCK, nullptr, &mask);
    return sigismember(&mask, SIGPIPE) == 1;
}
#endif

}  // namespace

TEST_CASE("localhost: request and response cross a real socket whole, without waiting") {
    std::string head;
    std::string body;
    LocalServer server([&](Connection& c) {
        head = lower(c.readHead());
        body = c.readBody(5000);
        c.send("HTTP/1.1 200 OK\r\nrequest-id: r1\r\nContent-Length: 2\r\n\r\nok");
    });

    const auto r = defaultHttpTransport()->post(post(server, 5000), nullptr, {});
    server.wait();

    CHECK(r.status == 200);
    CHECK(r.body == "ok");
    CHECK(std::count(r.headers.begin(), r.headers.end(),
                     std::pair<std::string, std::string>("request-id", "r1")) == 1);
    CHECK(body == std::string(5000, 'x'));
    // This header would make the client wait up to a second for a server that
    // ignores it, before sending the body.
    CHECK(head.find("expect:") == std::string::npos);
}

TEST_CASE("localhost: a streamed reply arrives through onChunk") {
    LocalServer server([](Connection& c) {
        c.readHead();
        c.readBody(2);
        c.send("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n");
        c.send("3\r\ndef\r\n0\r\n\r\n");
    });

    std::string streamed;
    const auto r = defaultHttpTransport()->post(
        post(server, 2),
        [&](const char* data, std::size_t len) {
            streamed.append(data, len);
            return true;
        },
        {});

    CHECK(r.status == 200);
    CHECK(streamed == "abcdef");
    CHECK(r.body.empty());
}

TEST_CASE("localhost: a large upload refused early still reports the server's status") {
    LocalServer server([](Connection& c) {
        c.readHead();
        c.send("HTTP/1.1 413 Payload Too Large\r\nContent-Length: 7\r\n\r\ntoo big");
        c.close();
    });

    const auto r = defaultHttpTransport()->post(post(server, kLargeBody), nullptr, {});

    CHECK(r.status == 413);
    CHECK(r.body == "too big");
}

TEST_CASE("localhost: a server hanging up mid-upload is an error, not a crash") {
    // On Linux and macOS, writing to a closed connection raises SIGPIPE, which
    // kills the process unless someone handles it.
    LocalServer server(hangUpMidUpload);

    const auto r = defaultHttpTransport()->post(post(server, kLargeBody), nullptr, {});

    CHECK(r.status == 0);
    CHECK_FALSE(r.error.empty());
}

#ifndef _WIN32
TEST_CASE("localhost: the caller's signal setup is left as it was") {
    REQUIRE_FALSE(sigpipeBlocked());

    SUBCASE("onChunk runs with the caller's own mask") {
        LocalServer server([](Connection& c) {
            c.readHead();
            c.readBody(2);
            c.send("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok");
        });
        bool blockedInCallback = true;
        const auto r = defaultHttpTransport()->post(
            post(server, 2),
            [&](const char*, std::size_t) {
                blockedInCallback = sigpipeBlocked();
                return true;
            },
            {});
        CHECK(r.status == 200);
        CHECK_FALSE(blockedInCallback);
    }

    SUBCASE("no SIGPIPE is left pending for a caller that blocks it") {
        sigset_t pipe;
        sigemptyset(&pipe);
        sigaddset(&pipe, SIGPIPE);
        pthread_sigmask(SIG_BLOCK, &pipe, nullptr);

        LocalServer server(hangUpMidUpload);
        const auto r = defaultHttpTransport()->post(post(server, kLargeBody), nullptr, {});

        sigset_t pending;
        sigemptyset(&pending);
        sigpending(&pending);
        const bool leftPending = sigismember(&pending, SIGPIPE) == 1;
        const bool stillBlocked = sigpipeBlocked();
        // Unblocking would deliver a leftover signal and kill the test run.
        if (!leftPending) pthread_sigmask(SIG_UNBLOCK, &pipe, nullptr);

        CHECK(r.status == 0);
        CHECK(stillBlocked);
        CHECK_FALSE(leftPending);
    }

    CHECK_FALSE(sigpipeBlocked());
}
#endif
