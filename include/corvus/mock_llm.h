#pragma once

#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "corvus/llm_client.h"

namespace corvus {

// MockLLM — deterministic backend for tests and examples. Queue the responses
// you want; complete() returns them in order. No network, no API key. This is
// the backbone of the offline test harness.
//
//   MockLLM llm;
//   llm.callTool("calc", R"({"expr":"2+2"})").reply("The answer is 4.");
class MockLLM : public LLMClient {
public:
    std::string name() const override { return "mock"; }

    // Queue a final text answer (no tool calls).
    MockLLM& reply(std::string text);

    // Queue a turn that asks for a single tool call.
    MockLLM& callTool(std::string toolName, std::string argumentsJson);

    // Queue a turn that returns text AND asks for a tool call (models often
    // narrate before acting) — lets tests exercise mid-run assistant text.
    MockLLM& replyAndCallTool(std::string text, std::string toolName, std::string argumentsJson);

    // Queue one turn that asks for several tool calls at once, in order.
    // Each pair is {toolName, argumentsJson}.
    MockLLM& callTools(std::vector<std::pair<std::string, std::string>> calls);

    // Queue any response as-is, e.g. one carrying providerContent or a
    // stopReason. Tool calls with an empty id get a unique one, like callTool.
    MockLLM& respond(LLMResponse response);

    // Queue a turn that throws `error` instead of answering, in order with
    // the other turns, so a test can fail any chosen call.
    MockLLM& fail(LLMError error);

    // Every request complete() received, oldest first, including calls that
    // threw or found the queue empty.
    const std::vector<LLMRequest>& requests() const { return requests_; }

    // Records the request, then pops the next queued turn: throws it if it is
    // a failure, otherwise answers instantly, ignoring the request's cancel
    // token. Its text (if any) is sent to onToken as one chunk. An empty queue
    // returns the text "[MockLLM] no queued response" rather than throwing.
    // Not thread-safe.
    LLMResponse complete(const LLMRequest& request) override;

private:
    struct Step {
        LLMResponse response;
        std::optional<LLMError> error;  // set: complete() throws this instead
    };
    void enqueue(LLMResponse response) { queue_.push_back(Step{std::move(response), {}}); }

    std::deque<Step> queue_;
    std::vector<LLMRequest> requests_;
    std::size_t nextId_ = 0;  // monotonic: ids stay unique across consume/enqueue
};

}  // namespace corvus
