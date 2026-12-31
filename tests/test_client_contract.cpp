#include <doctest/doctest.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "corvus/agent_builder.h"
#include "corvus/mock_llm.h"
#include "corvus/tool.h"

using namespace corvus;

namespace {

ToolPtr countingTool(std::string name, std::shared_ptr<int> count) {
    return makeTool(std::move(name), "counts calls", "{}",
                    [count](const std::string&) -> std::string {
                        ++*count;
                        return "ok";
                    });
}

LLMResponse stopped(StopReason reason, std::string text = "") {
    LLMResponse r;
    r.text = std::move(text);
    r.stopReason = reason;
    return r;
}

ToolCall call(std::string name) { return ToolCall{"", std::move(name), "{}"}; }

}  // namespace

// ---- LLMRequest: what the client receives --------------------------------------------------

TEST_CASE("request: the client gets memory, tool specs, the caller's onToken, the run's token") {
    struct Spy : LLMClient {
        std::vector<Message> messages;
        std::vector<ToolSpec> tools;
        CancelToken cancel;
        std::string name() const override { return "spy"; }
        LLMResponse complete(const LLMRequest& request) override {
            messages = request.messages;
            tools = request.tools;
            cancel = request.cancel;
            if (request.onToken) {
                request.onToken("streamed");
            }
            LLMResponse r;
            r.text = "ok";
            return r;
        }
    };
    auto spy = std::make_shared<Spy>();
    auto count = std::make_shared<int>(0);
    auto agent = AgentBuilder().withModel(spy).withTool(countingTool("echo", count)).build();

    std::string streamed;
    AgentCallbacks cb;
    cb.onToken = [&](const std::string& chunk) { streamed += chunk; };
    CancelToken token;
    RunResult res = agent.runAsync("go", token, cb).get();

    CHECK(res.completed);
    REQUIRE(spy->messages.size() == 1);
    CHECK(spy->messages[0].role == "user");
    CHECK(spy->messages[0].content == "go");
    REQUIRE(spy->tools.size() == 1);
    CHECK(spy->tools[0].name == "echo");
    CHECK(streamed == "streamed");  // onToken is the caller's callback

    // The client holds a copy of the run's token: cancelling the caller's copy
    // is visible inside the client (how a real client aborts its socket).
    CHECK_FALSE(spy->cancel.cancelled());
    token.cancel();
    CHECK(spy->cancel.cancelled());
}

// ---- Stop reasons ---------------------------------------------------------------------------

TEST_CASE("stop: max_tokens with text ends the run and keeps the partial answer") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->respond(stopped(StopReason::MaxTokens, "The log shows three err"));
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run("summarize");

    CHECK_FALSE(res.completed);
    CHECK(res.end == RunEnd::MaxTokens);
    CHECK(res.output == "The log shows three err");
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);  // stored, so the user can say "continue"
    CHECK(ctx[1].role == "assistant");
    CHECK(ctx[1].content == "The log shows three err");
}

TEST_CASE("stop: max_tokens with a tool call runs no tool and stores no turn") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    LLMResponse cut = stopped(StopReason::MaxTokens);
    cut.toolCalls.push_back(call("move_arm"));
    mock->respond(cut).reply("never reached");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(countingTool("move_arm", count))
                     .build();
    int steps = 0;
    int toolEvents = 0;
    AgentCallbacks cb;
    cb.onStep = [&](int) { ++steps; };
    cb.onToolCall = [&](const ToolCall&) { ++toolEvents; };

    RunResult res = agent.run("go", cb);

    CHECK(*count == 0);
    CHECK(toolEvents == 0);
    CHECK(res.toolCallsExecuted == 0);
    CHECK_FALSE(res.completed);
    CHECK(res.end == RunEnd::MaxTokens);
    CHECK(res.output == "[stopped: max_tokens]");
    CHECK(steps == 1);                       // the model was not called again
    CHECK(memory->context().empty());        // nothing: the task is stored only with a reply
}

TEST_CASE("stop: refusal and filtered with no content store nothing and say why") {
    StopReason reason = StopReason::Refusal;
    RunEnd expectedEnd = RunEnd::Refusal;
    std::string marker = "[stopped: refusal]";
    SUBCASE("refusal") {}
    SUBCASE("filtered") {
        reason = StopReason::Filtered;
        expectedEnd = RunEnd::Filtered;
        marker = "[stopped: filtered]";
    }

    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->respond(stopped(reason));
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run("go");

    CHECK_FALSE(res.completed);
    CHECK(res.end == expectedEnd);
    CHECK(res.output == marker);
    CHECK(memory->context().empty());  // not even the task: it is stored only with a reply
}

TEST_CASE("stop: a refused or filtered partial answer is returned but never stored") {
    StopReason reason = StopReason::Refusal;
    RunEnd expectedEnd = RunEnd::Refusal;
    SUBCASE("refusal") {}
    SUBCASE("filtered") {
        reason = StopReason::Filtered;
        expectedEnd = RunEnd::Filtered;
    }

    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    LLMResponse r = stopped(reason, "Sure, first you");
    r.providerContent.format = "test-format";
    r.providerContent.json = "[]";
    mock->respond(r).reply("Paris");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run("something the model declines");

    CHECK(res.end == expectedEnd);
    CHECK(res.output == "Sure, first you");
    CHECK(memory->context().empty());

    // The next task goes out without the refused one, so it isn't declined too.
    CHECK(agent.run("Capital of France?").output == "Paris");
    REQUIRE(mock->requests().size() == 2);
    REQUIRE(mock->requests()[1].messages.size() == 1);
    CHECK(mock->requests()[1].messages[0].content == "Capital of France?");
}

TEST_CASE("stop: a refusal keeps the exchanges already committed in the run") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->callTool("probe", "{}");
    mock->respond(stopped(StopReason::Refusal, "I can't"));
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(countingTool("probe", count))
                     .build();

    agent.run("go");

    CHECK(*count == 1);
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 3);  // task, tool call, result: the tool really ran
    CHECK(ctx[2].role == "tool");
}

TEST_CASE("stop: a cut-off turn with only provider content is still stored") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    LLMResponse r = stopped(StopReason::MaxTokens);
    r.providerContent.format = "test-format";
    r.providerContent.json = R"([{"type":"thinking","signature":"s"}])";
    mock->respond(r);
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    agent.run("go");

    auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[1].providerContent.json == R"([{"type":"thinking","signature":"s"}])");
}

TEST_CASE("stop: with no text, output falls back to the best answer so far") {
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->replyAndCallTool("Checking the sensor.", "probe", "{}");
    mock->respond(stopped(StopReason::MaxTokens));
    auto agent = AgentBuilder().withModel(mock).withTool(countingTool("probe", count)).build();

    RunResult res = agent.run("go");

    CHECK(*count == 1);
    CHECK(res.end == RunEnd::MaxTokens);
    CHECK(res.output == "Checking the sensor.");
}

// ---- Cancel ---------------------------------------------------------------------------------

TEST_CASE("cancel during the model call: the response is dropped and no tool runs") {
    auto memory = inMemory();
    auto count = std::make_shared<int>(0);
    auto mock = std::make_shared<MockLLM>();
    mock->replyAndCallTool("Moving now.", "move_arm", "{}").reply("never reached");
    auto agent = AgentBuilder()
                     .withModel(mock)
                     .withMemory(memory)
                     .withTool(countingTool("move_arm", count))
                     .build();
    CancelToken token;
    AgentCallbacks cb;
    cb.onToken = [token](const std::string&) mutable { token.cancel(); };  // mid-stream

    RunResult res = agent.runAsync("go", token, cb).get();

    CHECK(*count == 0);
    CHECK_FALSE(res.completed);
    CHECK(res.end == RunEnd::Cancelled);
    CHECK(res.output == "[cancelled]");
    CHECK(res.iterations == 1);
    CHECK(memory->context().empty());  // the late response was dropped, and the task with it
}

TEST_CASE("cancel during a tool: later calls in the turn are skipped but still paired") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->callTools({{"stopper", "{}"}, {"stopper", "{}"}, {"stopper", "{}"}}).reply("never");
    CancelToken token;
    auto runs = std::make_shared<int>(0);
    ToolPtr stopper = makeTool("stopper", "cancels the run", "{}",
                               [token, runs](const std::string&) mutable -> std::string {
                                   ++*runs;
                                   token.cancel();
                                   return "stopped";
                               });
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).withTool(stopper).build();
    int steps = 0;
    int callEvents = 0;
    std::vector<std::string> observations;
    AgentCallbacks cb;
    cb.onStep = [&](int) { ++steps; };
    cb.onToolCall = [&](const ToolCall&) { ++callEvents; };
    cb.onToolResult = [&](const std::string&, const std::string& r) { observations.push_back(r); };

    RunResult res = agent.runAsync("go", token, cb).get();

    CHECK(*runs == 1);
    CHECK(res.toolCallsExecuted == 1);
    CHECK(res.toolCallsSkipped == 2);
    CHECK(callEvents == 3);
    REQUIRE(observations.size() == 3);
    CHECK(observations[0] == "stopped");
    CHECK(observations[1] == "ERROR: skipped: run cancelled");
    CHECK(observations[2] == "ERROR: skipped: run cancelled");
    CHECK(steps == 1);  // the model was not asked again
    CHECK(res.end == RunEnd::Cancelled);
    CHECK_FALSE(res.completed);

    // user, assistant(3 calls), 3 paired tool results
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 5);
    for (std::size_t k = 0; k < 3; ++k) {
        CHECK(ctx[2 + k].toolCallId == ctx[1].toolCalls[k].id);
    }
}

// ---- RunEnd on every path -------------------------------------------------------------------

TEST_CASE("end: answered, cancelled before the first turn, and max iterations") {
    SUBCASE("answered") {
        auto mock = std::make_shared<MockLLM>();
        mock->reply("done");
        RunResult res = AgentBuilder().withModel(mock).build().run("go");
        CHECK(res.completed);
        CHECK(res.end == RunEnd::Answered);
    }
    SUBCASE("cancelled before the first turn") {
        auto mock = std::make_shared<MockLLM>();
        mock->reply("never");
        CancelToken token;
        token.cancel();
        RunResult res = AgentBuilder().withModel(mock).build().runAsync("go", token).get();
        CHECK_FALSE(res.completed);
        CHECK(res.end == RunEnd::Cancelled);
        CHECK(res.iterations == 0);
    }
    SUBCASE("max iterations") {
        auto count = std::make_shared<int>(0);
        auto mock = std::make_shared<MockLLM>();
        mock->callTool("t", "{}").callTool("t", "{}");
        RunResult res = AgentBuilder()
                            .withModel(mock)
                            .withTool(countingTool("t", count))
                            .withMaxIterations(2)
                            .build()
                            .run("go");
        CHECK_FALSE(res.completed);
        CHECK(res.end == RunEnd::MaxIterations);
        CHECK(res.output == "[stopped: reached maxIterations]");
    }
}
