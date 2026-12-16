#include <doctest/doctest.h>

#include <cstddef>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "corvus/agent_builder.h"
#include "corvus/llm_client.h"
#include "corvus/mock_llm.h"
#include "corvus/tool.h"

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

// ---- The loop commits whole exchanges ------------------------------------------------------

namespace {

// Every tool call in memory is followed, in order, by its result, and no
// result is left without its call. This is what providers require.
void checkEveryCallPaired(const std::vector<Message>& ctx) {
    std::size_t calls = 0;
    std::size_t results = 0;
    for (std::size_t i = 0; i < ctx.size(); ++i) {
        if (ctx[i].role == "tool") {
            ++results;
        }
        const auto& toolCalls = ctx[i].toolCalls;
        calls += toolCalls.size();
        for (std::size_t k = 0; k < toolCalls.size(); ++k) {
            REQUIRE(i + 1 + k < ctx.size());
            CHECK(ctx[i + 1 + k].role == "tool");
            CHECK(ctx[i + 1 + k].toolCallId == toolCalls[k].id);
        }
    }
    CHECK(calls == results);
}

ToolPtr counting(std::string name, std::shared_ptr<int> count) {
    return makeTool(std::move(name), "counts calls", "{}",
                    [count](const std::string&) -> std::string {
                        ++*count;
                        return "ok";
                    });
}

LLMError serverError() { return LLMError(LLMError::Kind::Server, 500, "server error"); }

LLMResponse stoppedWith(StopReason reason, std::string text) {
    LLMResponse r;
    r.text = std::move(text);
    r.stopReason = reason;
    return r;
}

}  // namespace

TEST_CASE("commit: an answer after a tool turn stores task, call, result, answer") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").reply("done");
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withTool(counting("probe", count)).build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::Answered);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 4);
    CHECK(ctx[0].content == "go");
    CHECK(ctx[3].content == "done");
    checkEveryCallPaired(ctx);
}

TEST_CASE("commit: a failed first call stores nothing, and a retry stores the task once") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->fail(serverError()).reply("hello");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    CHECK_THROWS_AS(agent.run("hi"), LLMError);
    CHECK(memory->context().empty());

    RunResult res = agent.run("hi");
    CHECK(res.end == RunEnd::Answered);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[0].content == "hi");
    CHECK(ctx[1].content == "hello");
}

TEST_CASE("commit: a failure on the third call keeps the two finished exchanges") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").callTool("probe", "{}").fail(serverError());
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withTool(counting("probe", count)).build();

    CHECK_THROWS_AS(agent.run("go"), LLMError);

    const auto ctx = memory->context();
    CHECK(ctx.size() == 5);  // task, then two pairs of call and result
    checkEveryCallPaired(ctx);
    // The third request carried both committed exchanges.
    REQUIRE(mock->requests().size() == 3);
    CHECK(mock->requests()[2].messages.size() == 5);
}

TEST_CASE("commit: LLMError{Cancelled} on the first call ends the run as Cancelled") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->fail(LLMError(LLMError::Kind::Cancelled, 0, "cancelled"));
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::Cancelled);
    CHECK(res.output == "[cancelled]");
    CHECK_FALSE(res.completed);
    CHECK(res.iterations == 1);
    CHECK(memory->context().empty());
}

TEST_CASE("commit: LLMError{Cancelled} on a later call keeps earlier exchanges only") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").fail(LLMError(LLMError::Kind::Cancelled, 0, "cancelled"));
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withTool(counting("probe", count)).build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::Cancelled);
    CHECK(res.iterations == 2);
    const auto ctx = memory->context();
    CHECK(ctx.size() == 3);  // task, call, result
    checkEveryCallPaired(ctx);
}

TEST_CASE("commit: cancel while the first of three tools runs stores the whole exchange") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->callTools({{"stopper", "{}"}, {"stopper", "{}"}, {"stopper", "{}"}}).reply("never");
    CancelToken token;
    ToolPtr stopper = makeTool("stopper", "cancels the run", "{}",
                               [token](const std::string&) mutable -> std::string {
                                   token.cancel();
                                   return "stopped";
                               });
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).withTool(stopper).build();

    RunResult res = agent.runAsync("go", token).get();

    CHECK(res.end == RunEnd::Cancelled);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 5);  // task, reply, three results
    CHECK(ctx[2].content == "stopped");
    CHECK(ctx[3].content == "ERROR: skipped: run cancelled");
    CHECK(ctx[4].content == "ERROR: skipped: run cancelled");
    checkEveryCallPaired(ctx);
}

TEST_CASE("commit: cut off with text stores the task and the partial reply") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->respond(stoppedWith(StopReason::MaxTokens, "The answer is"));
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::MaxTokens);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[0].content == "go");
    CHECK(ctx[1].content == "The answer is");
}

TEST_CASE("commit: cut off with a tool call stores nothing from that exchange") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    LLMResponse cut = stoppedWith(StopReason::MaxTokens, "Let me");
    cut.toolCalls.push_back(ToolCall{"", "probe", "{\"half"});

    std::size_t expected = 0;
    SUBCASE("on the first call") { mock->respond(cut); }
    SUBCASE("on a later call") {
        mock->callTool("probe", "{}").respond(cut);
        expected = 3;  // the first exchange only
    }
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withTool(counting("probe", count)).build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::MaxTokens);
    const auto ctx = memory->context();
    CHECK(ctx.size() == expected);
    checkEveryCallPaired(ctx);
}

TEST_CASE("commit: a throwing onToolResult callback stores nothing from that exchange") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").reply("never");
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withTool(counting("probe", count)).build();
    AgentCallbacks cb;
    cb.onToolResult = [](const std::string&, const std::string&) {
        throw std::runtime_error("display failed");
    };

    CHECK_THROWS_WITH_AS(agent.run("go", cb), "display failed", std::runtime_error);
    CHECK(*count == 1);  // the tool ran; memory can't undo that (spec: known limits)
    CHECK(memory->context().empty());
}

TEST_CASE("commit: a client throwing something other than LLMError: same exception, nothing new") {
    struct Broken : LLMClient {
        std::string name() const override { return "broken"; }
        LLMResponse complete(const LLMRequest&) override { throw std::out_of_range("bad index"); }
    };
    auto memory = inMemory();
    auto agent = AgentBuilder().withModel(std::make_shared<Broken>()).withMemory(memory).build();

    CHECK_THROWS_WITH_AS(agent.run("go"), "bad index", std::out_of_range);
    CHECK(memory->context().empty());
}

TEST_CASE("commit: reaching maxIterations keeps each finished exchange") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").callTool("probe", "{}").reply("never");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(counting("probe", count))
                     .withMaxIterations(2)
                     .build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::MaxIterations);
    const auto ctx = memory->context();
    CHECK(ctx.size() == 5);
    checkEveryCallPaired(ctx);
}

TEST_CASE("LLMError reaches the caller through run() and future.get(); the agent runs again") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->fail(LLMError(LLMError::Kind::Auth, 401, "invalid key", "authentication_error", "req_1"))
        .fail(LLMError(LLMError::Kind::Quota, 429, "out of credit"))
        .reply("fine");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    try {
        agent.run("one");
        FAIL("expected LLMError");
    } catch (const LLMError& e) {
        CHECK(e.kind() == LLMError::Kind::Auth);
        CHECK(e.httpStatus() == 401);
        CHECK(e.providerCode() == "authentication_error");
        CHECK(e.requestId() == "req_1");
    }

    auto future = agent.runAsync("two", CancelToken{});
    try {
        future.get();
        FAIL("expected LLMError");
    } catch (const LLMError& e) {
        CHECK(e.kind() == LLMError::Kind::Quota);
    }

    RunResult res = agent.run("three");
    CHECK(res.end == RunEnd::Answered);
    CHECK(res.output == "fine");
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[0].content == "three");
}

// ---- A throwing tool becomes an error result -----------------------------------------------

namespace {

// Hand-written Tool subclasses break the "never throw" rule on purpose.
struct ThrowsStd : Tool {
    std::string name() const override { return "throws_std"; }
    std::string description() const override { return "throws std::runtime_error"; }
    std::string inputSchema() const override { return "{}"; }
    ToolResult execute(const std::string&, const ToolContext&) override {
        throw std::runtime_error("boom");
    }
};

struct ThrowsInt : Tool {
    std::string name() const override { return "throws_int"; }
    std::string description() const override { return "throws an int"; }
    std::string inputSchema() const override { return "{}"; }
    ToolResult execute(const std::string&, const ToolContext&) override { throw 42; }
};

}  // namespace

TEST_CASE("throwing tool: the model sees the error and the run goes on to its answer") {
    std::string tool = "throws_std";
    std::string expected = "ERROR: boom";
    SUBCASE("std::exception") {}
    SUBCASE("anything else") {
        tool = "throws_int";
        expected = "ERROR: unknown exception in tool";
    }

    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->callTool(tool, "{}").reply("recovered");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(std::make_shared<ThrowsStd>())
                     .withTool(std::make_shared<ThrowsInt>())
                     .build();
    std::vector<std::string> observations;
    AgentCallbacks cb;
    cb.onToolResult = [&](const std::string&, const std::string& r) { observations.push_back(r); };

    RunResult res = agent.run("go", cb);

    CHECK(res.end == RunEnd::Answered);
    CHECK(res.output == "recovered");
    CHECK(res.toolCallsExecuted == 1);
    REQUIRE(observations.size() == 1);
    CHECK(observations[0] == expected);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 4);
    CHECK(ctx[2].content == expected);
    checkEveryCallPaired(ctx);
    // The second request carried the error back to the model.
    REQUIRE(mock->requests().size() == 2);
    CHECK(mock->requests()[1].messages.back().content == expected);
}

TEST_CASE("throwing tool: a working tool before it keeps its result too") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTools({{"probe", "{}"}, {"throws_std", "{}"}}).reply("recovered");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(counting("probe", count))
                     .withTool(std::make_shared<ThrowsStd>())
                     .build();

    RunResult res = agent.run("go");

    CHECK(res.end == RunEnd::Answered);
    CHECK(*count == 1);
    CHECK(res.toolCallsExecuted == 2);
    const auto ctx = memory->context();
    REQUIRE(ctx.size() == 5);  // task, reply, two results, answer
    CHECK(ctx[2].content == "ok");
    CHECK(ctx[3].content == "ERROR: boom");
    checkEveryCallPaired(ctx);
}

// ---- System prompt -------------------------------------------------------------------------

TEST_CASE("system prompt: first message of every request, first request is prompt + task") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}").reply("done");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(counting("probe", count))
                     .withSystemPrompt("Be brief.")
                     .build();

    agent.run("go");

    const auto& requests = mock->requests();
    REQUIRE(requests.size() == 2);
    for (const auto& request : requests) {
        REQUIRE_FALSE(request.messages.empty());
        CHECK(request.messages[0].role == "system");
        CHECK(request.messages[0].content == "Be brief.");
    }
    REQUIRE(requests[0].messages.size() == 2);
    CHECK(requests[0].messages[1].role == "user");
    CHECK(requests[0].messages[1].content == "go");
    CHECK(requests[1].messages.size() == 4);  // prompt, task, call, result
}

TEST_CASE("system prompt: never stored in memory, still sent after clear()") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->reply("one").reply("two");
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withSystemPrompt("Be brief.").build();

    agent.run("first");
    for (const auto& m : memory->context()) {
        CHECK(m.role != "system");
    }
    CHECK(memory->context().size() == 2);

    memory->clear();
    agent.run("second");

    REQUIRE(mock->requests().size() == 2);
    const auto& second = mock->requests()[1].messages;
    REQUIRE(second.size() == 2);
    CHECK(second[0].content == "Be brief.");
    CHECK(second[1].content == "second");
}

TEST_CASE("system prompt: none, or an empty one, sends no system message") {
    auto mock = std::make_shared<MockLLM>();
    mock->reply("ok");
    AgentBuilder builder;
    builder.withModel(mock);
    SUBCASE("not set") {}
    SUBCASE("empty") { builder.withSystemPrompt(""); }
    SUBCASE("set, then cleared") { builder.withSystemPrompt("x").withSystemPrompt(""); }
    auto agent = builder.build();

    agent.run("go");

    REQUIRE(mock->requests().size() == 1);
    const auto& messages = mock->requests()[0].messages;
    REQUIRE(messages.size() == 1);
    CHECK(messages[0].role == "user");
}

TEST_CASE("system prompt: a second call replaces the first") {
    auto mock = std::make_shared<MockLLM>();
    mock->reply("ok");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withSystemPrompt("old")
                     .withSystemPrompt("new")
                     .build();

    agent.run("go");

    const auto& messages = mock->requests().at(0).messages;
    REQUIRE(messages.size() == 2);
    CHECK(messages[0].content == "new");
}

TEST_CASE("system prompt: a system message the user put in memory is sent after it") {
    auto memory = inMemory();
    Message own;
    own.role = "system";
    own.content = "User's own note.";
    memory->append(own);
    auto mock = std::make_shared<MockLLM>();
    mock->reply("ok");
    auto agent =
        AgentBuilder().withModel(mock).withMemory(memory).withSystemPrompt("Agent's.").build();

    agent.run("go");

    const auto& messages = mock->requests().at(0).messages;
    REQUIRE(messages.size() == 3);
    CHECK(messages[0].content == "Agent's.");
    CHECK(messages[1].content == "User's own note.");
    CHECK(messages[2].content == "go");
}
