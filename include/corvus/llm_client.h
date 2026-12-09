#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "corvus/types.h"

namespace corvus {

// One model turn. If toolCalls is empty, `text` is the final answer.
struct LLMResponse {
    std::string text;
    std::vector<ToolCall> toolCalls;
    // The provider's exact copy of this turn (see ProviderContent in types.h).
    // The loop stores it on the assistant message it records. Empty if the
    // client has nothing to round-trip.
    ProviderContent providerContent;
};

// Tool description handed to the model so it knows what it may call.
struct ToolSpec {
    std::string name;
    std::string description;
    std::string parametersJson;  // JSON Schema string
};

// Streaming callback: invoked per token/chunk as the model emits text.
using TokenCallback = std::function<void(const std::string& chunk)>;

// LLMClient — the backend abstraction. Anthropic/OpenAI/Ollama/llama.cpp
// implement this. Phase 1 wires the real HTTP/native backends; Phase 0 ships
// MockLLM for deterministic, offline, key-free tests.
class LLMClient {
public:
    virtual ~LLMClient() = default;
    // Short backend identifier for logs/traces (e.g. "mock", "anthropic").
    virtual std::string name() const = 0;

    // One completion turn. `tools` may be empty. `onToken`, if set, receives
    // streamed text chunks. Implementations must support native tool calling.
    // Rendering each message: use `providerContent.json` in place of the
    // portable fields when `providerContent.format` is this client's own id;
    // otherwise render `content` or, if non-empty, `blocks` (re-check image
    // blocks and apply the provider's size limits).
    virtual LLMResponse complete(const std::vector<Message>& messages,
                                 const std::vector<ToolSpec>& tools,
                                 const TokenCallback& onToken = nullptr) = 0;
};

using LLMClientPtr = std::shared_ptr<LLMClient>;

// Backend factories. Implemented in Phase 1 — declared now so the public API
// is stable from the start. Until then each throws std::runtime_error.
LLMClientPtr anthropic(const std::string& model, const std::string& key = "");
LLMClientPtr openai(const std::string& model, const std::string& key = "");
LLMClientPtr ollama(const std::string& model, const std::string& host = "http://localhost:11434");

}  // namespace corvus
