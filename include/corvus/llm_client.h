#pragma once

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "corvus/types.h"

namespace corvus {

// Why the model stopped. Each client maps its provider's own field
// (stop_reason, finish_reason, finishReason, ...); anything it doesn't
// recognise maps to Complete, so a new provider value never breaks a run.
enum class StopReason {
    Complete,   // the model finished its turn: a final answer or tool calls
    MaxTokens,  // cut off by the output token limit (a tool call may be half-written)
    Refusal,    // the model declined to answer
    Filtered,   // the provider's safety filter blocked or cut the output
};

// Token counts for one model call, copied from the provider's reply and
// converted to these meanings. corvus never counts tokens itself.
struct Usage {
    int promptTokens = 0;      // everything sent, cached or not
    int completionTokens = 0;  // everything the model wrote
    int cacheReadTokens = 0;   // part of promptTokens, read from the provider's cache
    int cacheWriteTokens = 0;  // part of promptTokens, written to the cache
};

// One model turn. If toolCalls is empty, `text` is the final answer.
// When stopReason is not Complete the loop runs none of the tool calls and
// ends the run (RunResult::end says why).
struct LLMResponse {
    std::string text;
    std::vector<ToolCall> toolCalls;
    // The provider's exact copy of this turn (see ProviderContent in types.h).
    // The loop stores it on the assistant message it records. Empty if the
    // client has nothing to round-trip.
    ProviderContent providerContent;
    StopReason stopReason = StopReason::Complete;
    Usage usage;  // all zero if the provider sent none
};

// A failed model call. LLMClient::complete reports every failure by throwing
// this. what() and the other fields never contain the API key or the request
// body. The loop handles only Cancelled (the run ends with RunEnd::Cancelled);
// every other kind reaches the caller of run() or future.get().
class LLMError : public std::runtime_error {
public:
    enum class Kind {
        Auth,             // bad, missing or unauthorised key
        RateLimit,        // too many requests right now; waiting helps
        Quota,            // out of credit or over a spend limit; waiting doesn't help
        Network,          // no usable response: DNS, TLS, timeout, dropped connection
        Server,           // the provider failed or is overloaded
        ContextOverflow,  // the conversation is too long for the model
        InvalidRequest,   // the provider rejected the request; a bug or bad input
        Cancelled,        // the CancelToken fired during the call
    };

    LLMError(Kind kind, int httpStatus, const std::string& message,
             std::string providerCode = "", std::string requestId = "");

    Kind kind() const noexcept;
    int httpStatus() const noexcept;                   // 0 when there was no HTTP response
    const std::string& providerCode() const noexcept;  // provider's own name, e.g. "overloaded_error"
    const std::string& requestId() const noexcept;     // provider's id for this request, for support

private:
    Kind kind_;
    int httpStatus_;
    std::string providerCode_;
    std::string requestId_;
};

// Tool description handed to the model so it knows what it may call.
struct ToolSpec {
    std::string name;
    std::string description;
    std::string parametersJson;  // JSON Schema string
};

// Streaming callback: invoked per token/chunk as the model emits text.
using TokenCallback = std::function<void(const std::string& chunk)>;

// Everything one model call needs. A struct, so later additions don't break
// every LLMClient implementation again.
struct LLMRequest {
    std::vector<Message> messages;
    std::vector<ToolSpec> tools;  // may be empty
    TokenCallback onToken;        // optional: receives streamed text chunks
    // The run's token. A client passes it to HttpTransport::post, which stops
    // the request within one received chunk once it fires.
    CancelToken cancel;
};

// LLMClient — the backend abstraction. Anthropic/OpenAI/Ollama/llama.cpp
// implement this. Phase 1 wires the real HTTP/native backends; Phase 0 ships
// MockLLM for deterministic, offline, key-free tests.
class LLMClient {
public:
    virtual ~LLMClient() = default;
    // Short backend identifier for logs/traces (e.g. "mock", "anthropic").
    virtual std::string name() const = 0;

    // One completion turn. Implementations must support native tool calling,
    // stream text to `request.onToken` if set, honor `request.cancel`, and
    // fill `stopReason`.
    // Rendering each message: use `providerContent.json` in place of the
    // portable fields when `providerContent.format` is this client's own id;
    // otherwise render `content` or, if non-empty, `blocks` (re-check image
    // blocks and apply the provider's size limits).
    // Failures: throw LLMError (Cancelled if request.cancel fired), with no API
    // key or request body in any field. Fill `usage` from the provider's counts.
    virtual LLMResponse complete(const LLMRequest& request) = 0;
};

using LLMClientPtr = std::shared_ptr<LLMClient>;

// Backend factories. Implemented in Phase 1 — declared now so the public API
// is stable from the start. Until then each throws std::runtime_error.
LLMClientPtr anthropic(const std::string& model, const std::string& key = "");
LLMClientPtr openai(const std::string& model, const std::string& key = "");
LLMClientPtr ollama(const std::string& model, const std::string& host = "http://localhost:11434");

}  // namespace corvus
