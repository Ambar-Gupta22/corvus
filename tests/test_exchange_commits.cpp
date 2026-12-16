#include <doctest/doctest.h>

#include <stdexcept>
#include <string>

#include "corvus/llm_client.h"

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
