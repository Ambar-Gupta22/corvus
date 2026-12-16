#include <doctest/doctest.h>

#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "corvus/llm_client.h"
#include "corvus/mock_llm.h"

using namespace corvus;

// ---- LLMError and Usage --------------------------------------------------------------------

TEST_CASE("LLMError: every field comes back unchanged, what() is the message") {
    const LLMError e(LLMError::Kind::RateLimit, 429, "slow down", "rate_limit_error", "req_123");
    CHECK(e.kind() == LLMError::Kind::RateLimit);
    CHECK(e.httpStatus() == 429);
    CHECK(std::string(e.what()) == "slow down");
    CHECK(e.providerCode() == "rate_limit_error");
    CHECK(e.requestId() == "req_123");
}

TEST_CASE("LLMError: providerCode and requestId default to empty") {
    const LLMError e(LLMError::Kind::Network, 0, "connection refused");
    CHECK(e.httpStatus() == 0);
    CHECK(e.providerCode().empty());
    CHECK(e.requestId().empty());
}

TEST_CASE("LLMError: can be caught as std::runtime_error") {
    bool caught = false;
    try {
        throw LLMError(LLMError::Kind::Auth, 401, "bad key");
    } catch (const std::runtime_error& e) {
        caught = true;
        CHECK(std::string(e.what()) == "bad key");
    }
    CHECK(caught);
}

TEST_CASE("LLMResponse: usage counts default to zero") {
    const LLMResponse r;
    CHECK(r.usage.promptTokens == 0);
    CHECK(r.usage.completionTokens == 0);
    CHECK(r.usage.cacheReadTokens == 0);
    CHECK(r.usage.cacheWriteTokens == 0);
}

// ---- MockLLM: fail() and requests() --------------------------------------------------------

namespace {

LLMRequest requestWith(std::string text) {
    LLMRequest request;
    Message m;
    m.role = "user";
    m.content = std::move(text);
    request.messages.push_back(std::move(m));
    return request;
}

}  // namespace

TEST_CASE("MockLLM: fail() keeps its place among replies") {
    MockLLM llm;
    llm.reply("a").fail(LLMError(LLMError::Kind::Server, 529, "overloaded")).reply("b");

    CHECK(llm.complete(requestWith("1")).text == "a");
    bool threw = false;
    try {
        llm.complete(requestWith("2"));
    } catch (const LLMError& e) {
        threw = true;
        CHECK(e.kind() == LLMError::Kind::Server);
        CHECK(e.httpStatus() == 529);
        CHECK(std::string(e.what()) == "overloaded");
    }
    CHECK(threw);
    CHECK(llm.complete(requestWith("3")).text == "b");
}

TEST_CASE("MockLLM: requests() records every call, including the one that threw") {
    MockLLM llm;
    llm.reply("a").fail(LLMError(LLMError::Kind::Network, 0, "dropped")).reply("b");

    llm.complete(requestWith("1"));
    CHECK_THROWS_AS(llm.complete(requestWith("2")), LLMError);
    llm.complete(requestWith("3"));

    const auto& requests = llm.requests();
    REQUIRE(requests.size() == 3);
    CHECK(requests[0].messages.at(0).content == "1");
    CHECK(requests[1].messages.at(0).content == "2");
    CHECK(requests[2].messages.at(0).content == "3");
}

TEST_CASE("MockLLM: a call on an empty queue is recorded too") {
    MockLLM llm;
    CHECK(llm.complete(requestWith("x")).text == "[MockLLM] no queued response");
    REQUIRE(llm.requests().size() == 1);
    CHECK(llm.requests()[0].messages.at(0).content == "x");
}
