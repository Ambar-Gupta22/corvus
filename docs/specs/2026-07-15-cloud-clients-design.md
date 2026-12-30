# Cloud client subsystem — design spec

**Date:** 2026-07-15 · **Revised:** 2026-10-08 (aligned with memory design v2 — system prompt via builder, atomic exchange commits, consecutive-turn merging, prompt caching, cache-aware usage) · 2026-12-08 (message content: blocks + provider content) · 2026-12-09 (client contract: `LLMRequest`, `StopReason`, OpenAI on the Responses API, generic OpenAI-compatible client) · 2026-12-14 (`feat/exchange-commits` split out, `LLMError` additions) · 2026-12-30 (Anthropic client has its own spec; see Revision log)
**Scope:** Phase 1 branches 1–4 + 11 — `feat/http-transport`, `feat/anthropic-client`, `feat/openai-client`, `feat/retries-backoff`, `feat/usage-cost` — plus `feat/openai-compatible-client` (added 2026-12-09).
**Out of scope (separate specs):** per-tool timeout, SqliteMemory, memory trim/backstop, arg validation, Calculator, ToolGuard/HttpRequest.

## Goal

Replace the throwing backend stubs with real `AnthropicClient`, `OpenAIClient` and (since 2026-12-09) `OpenAICompatibleClient` implementations: native tool-calling, token streaming, sub-second cancellation, retries with backoff, and token/cost accounting — all testable offline through a mockable HTTP transport. Milestone served: the 12-line quickstart completes a multi-tool task against a real API.

## Decisions (locked during brainstorming)

1. **Seam at the HTTP boundary** (approach A). One small `HttpTransport` interface; clients own all provider knowledge (request JSON, SSE grammar, error mapping). A shared internal `SseParser` removes the only real duplication between clients. Rejected: a higher-level "provider transport" seam (Anthropic and OpenAI SSE grammars differ enough that the abstraction leaks) and localhost test servers (port/firewall flakiness; violates offline-test rule).
2. **Error contract: typed exception.** `LLMClient::complete()` throws `LLMError` (kind enum + HTTP status + provider message) after client-internal retries are exhausted. *(Revised 2026-12-09: the signature becomes `complete(const LLMRequest&)`, see [client-contract spec](2026-12-08-client-contract-design.md) decision 1; the request carries the run's `CancelToken`.)* `run()` propagates; `runAsync()` rethrows at `future.get()`. The memory overflow backstop (branch 7) branches on `Kind::ContextOverflow`.
3. **Cost: tokens always, pricing user-supplied.** `RunResult` always reports token counts; dollar cost computed only when the user configures pricing. No built-in price table to go stale.
4. **OpenAI surface: ~~Chat Completions~~ Responses API** (revised 2026-12-09). Originally Chat Completions, for wire-format reuse. Reversed because only the Responses API sends OpenAI's reasoning back (encrypted reasoning items with `store: false`), and current OpenAI reasoning models lose quality without it. The reuse argument survives as its own client: `OpenAICompatibleClient` speaks Chat Completions for every provider that clones it (DeepSeek, Grok legacy, Gemini's OpenAI endpoint, OpenRouter, Mistral, Groq, Together, vLLM, llama.cpp server, LM Studio, Ollama `/v1`). See the [client-contract spec](2026-12-08-client-contract-design.md) decision 8.

## Components

| Unit | Location | Role |
|------|----------|------|
| `HttpRequest` / `HttpResponse` / `ChunkCallback` | `include/corvus/http_transport.h` | Value types for one HTTP exchange (std types only) |
| `HttpTransport` | same | The seam: `post(req, onChunk, cancel) -> HttpResponse` |
| `HttplibTransport` | `src/httplib_transport.cpp` | Real impl over cpp-httplib (OpenSSL TLS on all platforms) |
| `MockHttpTransport` | `include/corvus/mock_http_transport.h` | Scripted responses/chunks; records requests for assertions |
| `LLMError`, `Usage` | `include/corvus/llm_client.h` | Typed error + usage additions |
| `SseParser` | `src/sse_parser.h` (internal) | Bytes in → complete SSE events out; shared by both clients |
| `AnthropicClient` | `src/anthropic_client.cpp` | Messages API wire format |
| `OpenAIClient` | `src/openai_client.cpp` | Responses API wire format |
| `OpenAICompatibleClient` | `src/openai_compatible_client.cpp` | Chat Completions wire format, any base URL |
| `RetryPolicy` | `src/retry_policy.h` (internal) | Attempts, backoff + jitter, `Retry-After` |

**Dependencies added** (FetchContent, pinned release tags): cpp-httplib, nlohmann/json. Neither appears in any public header — `include/corvus/` stays dependency-light (std types only).

`MockLLM` is untouched and remains the agent-loop test backend; `MockHttpTransport` tests the clients themselves.

## Transport contract

```cpp
// include/corvus/http_transport.h
struct HttpRequest {
    std::string url;                       // full https URL
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;                      // JSON, already serialized
    std::chrono::milliseconds connectTimeout{10'000};
    std::chrono::milliseconds readTimeout{120'000};   // per-read; generous for streaming
};

struct HttpResponse {
    int status = 0;                        // 0 = transport failure (no HTTP exchange)
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;                      // full body; empty when streamed via onChunk
    std::string error;                     // transport-level failure text (status == 0)
};

// Return false to abort the socket (cancel / early stop).
using ChunkCallback = std::function<bool(const char* data, size_t len)>;

class HttpTransport {
public:
    virtual ~HttpTransport() = default;
    // Blocking POST. If onChunk is set, body bytes stream through it as they
    // arrive and HttpResponse.body stays empty. Implementations check `cancel`
    // between chunks; an abort yields status 0 + error "cancelled".
    virtual HttpResponse post(const HttpRequest& req, const ChunkCallback& onChunk,
                              const CancelToken& cancel) = 0;
};
using HttpTransportPtr = std::shared_ptr<HttpTransport>;
```

Rules:

- The transport **never throws**; failures land in `status`/`error` so retry logic branches on values.
- The transport knows nothing of SSE, JSON, or providers — raw bytes only.
- Cancel path: the cpp-httplib content receiver returns false → socket closes → sub-second cancellation. This satisfies the design-doc requirement "thread the token into the client, abort the socket".
- POST only; `get()` is added when a consumer exists.

`MockHttpTransport`: FIFO of scripted `HttpResponse`s or chunk sequences; records every request; optional per-call hook to simulate cancellation or mid-stream failure.

## Error and usage contract

*Revised 2026-12-14: [exchange commits](2026-12-14-exchange-commits-design.md) is now the source of truth for `LLMError`, `Usage` and the loop changes below. It adds `Kind::Quota`, `providerCode()` and `requestId()`.*

```cpp
// include/corvus/llm_client.h additions
class LLMError : public std::runtime_error {
public:
    enum class Kind {
        Auth,             // 401/403 — bad or missing key; never retried
        RateLimit,        // 429 — retried with backoff first
        Quota,            // out of credit / spend limit reached; never retried
        Network,          // no HTTP exchange (DNS, TLS, refused, timeout)
        Server,           // 5xx / 529 overloaded — retried first
        ContextOverflow,  // prompt too long; memory backstop branches on this
        InvalidRequest,   // other 4xx — bug or bad input; never retried
        Cancelled         // CancelToken fired mid-request
    };
    LLMError(Kind kind, int httpStatus, const std::string& message,
             std::string providerCode = "", std::string requestId = "");
    Kind kind() const noexcept;
    int httpStatus() const noexcept;   // 0 when no HTTP exchange happened
    const std::string& providerCode() const noexcept;
    const std::string& requestId() const noexcept;
};

struct Usage {
    int promptTokens = 0;       // ALL input tokens, cached or not (provider-neutral)
    int completionTokens = 0;
    int cacheReadTokens = 0;    // subset of promptTokens served from the prompt cache
    int cacheWriteTokens = 0;   // subset of promptTokens written to the cache (Anthropic)
};

struct LLMResponse {
    std::string text;
    std::vector<ToolCall> toolCalls;
    ProviderContent providerContent;    // since feat/message-content
    StopReason stopReason;              // since feat/client-contract
    Usage usage;                        // zeros if provider omitted usage
};
```

Provider mapping (inside each client): 401/403 → `Auth`; 402, and a 429 whose error code says the balance or spend limit is exhausted → `Quota`; other 429 → `RateLimit`; 5xx and Anthropic 529 → `Server`; transport `status == 0` → `Network`. **ContextOverflow detection:** Anthropic — 400 whose message contains "prompt is too long"; OpenAI — 400 with `code == "context_length_exceeded"`. Any other 4xx → `InvalidRequest`.

Usage normalization: Anthropic reports `input_tokens` *excluding* cache tokens plus `cache_creation_input_tokens` / `cache_read_input_tokens` — the client sums all three into `promptTokens` and fills the cache fields. OpenAI's `prompt_tokens` (Chat Completions) / `input_tokens` (Responses) already include cached tokens; `prompt_tokens_details.cached_tokens` / `input_tokens_details.cached_tokens` → `cacheReadTokens`.

Agent loop changes:

- `Kind::Cancelled` is caught and converted to a graceful `RunResult{completed = false}` — the same semantics as today's loop-top cancel check, now effective mid-request. Every other kind propagates to the caller (`ContextOverflow` first passes through the memory backstop, branch 7).
- **Atomic exchange commits** ([memory spec §6](2026-07-04-memory-design.md#6-atomic-exchange-commits-always-on)): because `complete()` can now throw, the loop buffers each in-flight exchange (user task on iteration 1 + assistant turn + all tool results) and commits it with one `Memory::appendAll`. A throw or cancel discards the uncommitted buffer, so a failed first call leaves memory untouched and nothing half-written is ever stored.
- **System prompt** comes from `AgentBuilder::withSystemPrompt` and is prepended to every request as a leading `role == "system"` message; it is never stored in memory ([memory spec §4.1](2026-07-04-memory-design.md#41-the-system-prompt-is-agent-configuration-not-memory)).

```cpp
struct RunResult {
    std::string output;
    int iterations = 0;
    bool completed = false;
    Usage usage;           // summed over every complete() call in the run
    double costUSD = 0.0;  // 0 unless pricing configured
};
```

`AgentBuilder::withPricing(double inPerMTok, double outPerMTok)` enables cost: `costUSD = promptTokens × inPerMTok / 1e6 + completionTokens × outPerMTok / 1e6`. Optional `withCachePricing(double readPerMTok, double writePerMTok)` prices the cache subsets at their own rates (the uncached remainder stays at `inPerMTok`); without it, cached tokens are billed at `inPerMTok` — a documented overestimate, never an underestimate.

~~Deliberately omitted: a normalized `stopReason` field — no consumer yet.~~ *Revised 2026-12-09:* `LLMResponse::stopReason` (`Complete` / `MaxTokens` / `Refusal` / `Filtered`) landed in `feat/client-contract`; the loop runs no tools from a non-`Complete` response and reports it in `RunResult::end`. Every client fills it from its provider's field, unknown values → `Complete`; the starting map is in the [client-contract spec](2026-12-08-client-contract-design.md) decision 2.

## Clients

Every client shares one internal shape: build request JSON from the `LLMRequest`'s messages and tools → `transport->post(…, request.cancel)` wrapped by `RetryPolicy` → parse response or SSE stream → `LLMResponse`, or throw `LLMError`. Streaming is used only when `onToken` is set; otherwise the plain JSON (non-stream) path is taken.

### AnthropicClient — `POST {base}/v1/messages`

*Revised 2026-12-30: the [Anthropic client spec](2026-12-30-anthropic-client-design.md) is now the source of truth for this section and for `ClientOptions`. Where the two differ, that one wins; its last table lists the differences.*

- Headers: `x-api-key`, `anthropic-version: 2023-06-01`, `content-type: application/json`.
- Request: a leading `role == "system"` message becomes the top-level `system` parameter. `Message.toolCalls` → assistant `tool_use` content blocks; `role == "tool"` messages → a user turn containing a `tool_result` block carrying `toolCallId`. `ToolSpec` → `tools[]` entries with `input_schema` parsed from `parametersJson`. `max_tokens` (required by the API) comes from options. *Revised 2026-12-09:* the 4096 default is too low now that thinking counts toward it (answers get cut off); `feat/anthropic-client` sets a higher default from the target models' limits.
- **Stop reason:** `max_tokens` and `model_context_window_exceeded` → `MaxTokens`, `refusal` → `Refusal`, everything else → `Complete`.
- **Consecutive-turn merging:** the transcript can legitimately contain adjacent user-role turns (tool results followed by the next user task, e.g. after an early stop). The client always merges adjacent same-role turns into one message's content blocks (`tool_result` blocks first, then text), so the request has one canonical, strictly alternating shape instead of relying on how the API happens to treat adjacency. This is wire-format work, so it lives in the client, not in memory.
- **Prompt caching** (`ClientOptions.promptCaching`, default `true`): the client marks `cache_control: {"type": "ephemeral"}` on the last `tools` entry, the `system` block, and the final message of the request, so an agent loop that resends the same prefix every iteration reads it from cache. Effective because memory trims in batches ([memory spec §7](2026-07-04-memory-design.md#7-view-rules-apply-to-every-policy)) and keeps the prefix stable. OpenAI caches automatically; nothing to send.
- Streaming events: `content_block_delta`/`text_delta` → `onToken`; `content_block_start` (tool_use) + `input_json_delta` → accumulate tool-call arguments; `message_start` + `message_delta` → usage; `error` event → mapped `LLMError`.

### OpenAIClient — `POST {base}/v1/responses` (revised 2026-12-09)

Exact item and event names are re-checked against OpenAI's current docs in `feat/openai-client`.

- Header: `Authorization: Bearer <key>`.
- Request: `store: false` (stateless; corvus owns the history) and `include: ["reasoning.encrypted_content"]` so reasoning comes back as sendable items. A leading `role == "system"` message → `instructions`. History → `input` items: user/assistant messages; assistant `toolCalls` → `function_call` items (`call_id`, `name`, `arguments`); `role == "tool"` → `function_call_output` items (`call_id`, `output`). `ToolSpec` → `tools[]` entries `{type: "function", name, description, parameters}`.
- **Provider content:** format id `openai-responses`. The turn's output items, in order (reasoning items with `encrypted_content`, messages, function calls), are stored as `providerContent.json` and sent back verbatim in `input` for messages with that id.
- Stop reason: `status == "incomplete"` with reason `max_output_tokens` → `MaxTokens`, with reason `content_filter` → `Filtered`; a `refusal` content item → `Refusal`; else `Complete`.
- Streaming: `response.output_text.delta` → `onToken`; function-call argument deltas accumulated per item; `response.completed` carries the full output and usage.

### OpenAICompatibleClient — `POST {base}/v1/chat/completions` (added 2026-12-09)

One client for every Chat-Completions-style endpoint (branch `feat/openai-compatible-client`).

- Configured by base URL (required) and extra headers (some providers want their own auth header); `Authorization: Bearer <key>` when a key is set.
- Request: roles map 1:1. Assistant `toolCalls` → `tool_calls[]` (type `function`, arguments as a JSON string); `role == "tool"` → `tool_call_id`. `ToolSpec` → `tools[]` function entries.
- **Provider content:** format id derived from the endpoint (e.g. `openai-chat@api.deepseek.com`), since sealed reasoning only works with whoever issued it. The **whole raw assistant message object, unknown fields included** (`reasoning_content`, `reasoning_details`, `extra_content`, …) is stored and sent back verbatim. This is where generic OpenAI SDKs lose Gemini thought signatures and DeepSeek reasoning.
- **Tool-call ids** ([client-contract](2026-12-08-client-contract-design.md) decision 7): an id the provider would reject (e.g. Mistral's 9-character rule) is mapped to a valid one for that request only, the same original id always mapping to the same new id in both the call and its result; a missing id is generated. Stored messages keep the original ids.
- Stop reason: `finish_reason` `length` → `MaxTokens`, `content_filter` → `Filtered`, `message.refusal` set → `Refusal`, else `Complete`.
- Streaming: `delta.content` → `onToken`; `delta.tool_calls` assembled by index; `stream_options: {"include_usage": true}` so the final chunk carries usage; `data: [DONE]` terminates.

### Shared internals and configuration

- `SseParser` (internal): stateful byte feeder — buffers chunks, splits events on blank lines, emits `(event, data)` pairs; handles CRLF and multi-line `data:`. Both clients drive it from their `ChunkCallback`.
- **Message content (revised 2026-12-08).** `Message` gained `blocks` (text + image parts) and `providerContent` (the provider's exact copy of an assistant turn); `LLMResponse` gained `providerContent`. Both clients follow the handoff in the [message-content spec](2026-12-05-message-content-design.md#handoff-to-the-client-prs-requirements-not-code-in-this-pr):
  - **Anthropic:** format id `anthropic-messages`. Store the full assistant `content` array (assembled from stream deltas, `thinking_delta` and `signature_delta` included) in `providerContent.json`, fill `text`/`toolCalls` as before, and send it back verbatim for messages with that id. Image blocks → `{"type":"image","source":{"type":"base64",…}}`. On the "block is bound to a different conversation" 400, drop provider content from the request and retry once. Turn merging still applies.
  - **OpenAI:** image blocks → `input_image` data URLs (Responses API, see above). **OpenAI-compatible:** image blocks → `image_url` parts with data URLs.
  - Every client re-checks image blocks and applies its provider's size limits before sending.

```cpp
struct ClientOptions {
    std::string baseUrl;        // override for proxies / compatible endpoints
    int maxTokens = 4096;       // sent on every request; the API requires it for Anthropic
    int maxRetries = 3;         // retries after the initial attempt; 0 disables
    bool promptCaching = true;  // Anthropic cache_control breakpoints; ignored by OpenAI
    HttpTransportPtr transport; // inject a mock in tests; null = HttplibTransport
};
LLMClientPtr anthropic(const std::string& model, const std::string& key = "",
                       ClientOptions opts = {});
LLMClientPtr openai(const std::string& model, const std::string& key = "",
                    ClientOptions opts = {});
// Added 2026-12-09; exact shape (e.g. extra headers in ClientOptions) settled in its branch.
LLMClientPtr openaiCompatible(const std::string& baseUrl, const std::string& model,
                              const std::string& key = "", ClientOptions opts = {});
```

Empty `key` falls back to `ANTHROPIC_API_KEY` / `OPENAI_API_KEY`; a missing key throws `LLMError{Auth}` at first `complete()`. Ollama/vLLM/OpenRouter and other compatible endpoints go through `openaiCompatible` (revised 2026-12-09; previously the `baseUrl` override on `OpenAIClient`).

## Retry policy (internal)

Wraps each `transport->post()` in both clients:

- **Retries:** `RateLimit` (429), `Server` (5xx/529), `Network` (status 0).
- **Never retries:** `Auth`, `Quota`, `InvalidRequest`, `ContextOverflow`, `Cancelled` — retrying cannot help.
- **Backoff:** exponential with full jitter — `delay = rand(0, min(cap, base × 2^attempt))`, base 1 s, cap 30 s. A provider `Retry-After` header (429/529) is honored instead, capped at 60 s.
- **Cancel-aware waiting:** backoff sleeps in ~100 ms slices checking the `CancelToken`; cancellation during backoff throws `Cancelled` promptly.
- **Streaming rule:** retry only while zero bytes have reached `onToken`. After visible output, a mid-stream failure is a `Network` error with no retry — replaying would duplicate tokens.
- Exhausted retries rethrow the last `LLMError` unchanged.

`RetryPolicy` is not public API; only `ClientOptions.maxRetries` is user-visible, so the policy shape can change without an API break.

## Testing

All default-suite tests are offline and deterministic (repo rule). New files:

- **`tests/test_sse_parser.cpp`** — events split at hostile byte boundaries (mid-line, mid-UTF-8, one byte at a time), CRLF vs LF, multi-line `data:`, `[DONE]`, ignored comments/heartbeats.
- **`tests/test_anthropic_client.cpp` / `tests/test_openai_client.cpp`** — via `MockHttpTransport`:
  - Request wire format: exact JSON assertions — system extraction, tool_use/tool_result round-trip (Anthropic), tool_calls/tool_call_id (OpenAI), tools schema embedding, headers/auth, adjacent user-role turns merged (Anthropic), `cache_control` breakpoints present when `promptCaching` is on and absent when off.
  - Response parsing: text answer, single and parallel tool calls, usage extraction including cache read/write normalization.
  - Streaming: scripted chunk sequences → `onToken` ordering, tool-argument assembly from deltas, usage from final events.
  - Error-mapping matrix: each (status, body) → expected `LLMError::Kind`, including both ContextOverflow detections.
  - Cancel: transport hook fires the token mid-stream → socket abort → `Kind::Cancelled`.
- **`tests/test_retry_policy.cpp`** — sleep and RNG injected via `std::function` hooks so tests run instantly: retries on 429/5xx/network, honors `Retry-After`, never retries the non-retryable kinds, cancel during backoff exits promptly, zero-bytes-streamed rule, gives up after `maxRetries` rethrowing the last error.
- **`tests/test_agent.cpp`** (extended) — end-to-end: real `AnthropicClient` + `MockHttpTransport` under the real `Agent` loop completes a multi-tool task offline; `RunResult.usage` summed across turns; `costUSD` math with `withPricing` and `withCachePricing`; mid-run cancel yields `completed == false`; atomic commits (throw on the first call → memory unchanged; throw on a later call → only complete exchanges stored; a throwing `Tool` subclass leaves no orphaned `toolCalls`); `withSystemPrompt` is sent first on every request and never appears in `memory->context()`.

~~**Known gap (accepted):** `HttplibTransport` itself has no default-suite test.~~ *Revised 2026-12-14:* `feat/anthropic-client` adds tests that run the real transport against a small misbehaving `httplib::Server`, started by the test on `127.0.0.1` and a free port. Cases: nothing listening, reply slower than the timeout, connection dropped mid-reply, cancel mid-stream, total deadline, streamed-bytes cap. Traffic never leaves the machine, so the suite stays offline. Still not covered: DNS failures (depend on the machine's network) and TLS certificate errors (need OpenSSL; possible later in CI). `examples/real_quickstart.cpp` runs only when `ANTHROPIC_API_KEY` is set and is never wired into CTest.

CI: existing 3-OS matrix + sanitizers unchanged; FetchContent pins exact release tags.

## Delivery

| PR | Branch | Contents |
|----|--------|----------|
| 1 | `feat/http-transport` | transport header + `HttplibTransport` + `MockHttpTransport` + deps |
| 1f | `feat/exchange-commits` | `LLMError`/`Usage`, loop Cancelled handling, atomic exchange commits (`Memory::appendAll`), `withSystemPrompt` — [spec](2026-12-14-exchange-commits-design.md) |
| 2 | `feat/anthropic-client` | `SseParser`, `AnthropicClient` (incl. turn merging + prompt caching), factory, `ClientOptions` |
| 3 | `feat/openai-client` | `OpenAIClient` on the Responses API + factory (parallel with 4 after 2 merges the error types) |
| 3b | `feat/openai-compatible-client` | `OpenAICompatibleClient` (Chat Completions, any base URL) + factory; tool-call id mapping |
| 4 | `feat/retries-backoff` | `RetryPolicy` wired into both clients |
| 5 | `feat/usage-cost` | `RunResult` usage/cost aggregation + `withPricing` / `withCachePricing` |

Each PR: green 3-OS CI, tests included, squash-merged. Milestone when all merged: quickstart against a real API.

## Revision log

- **2026-10-08:** aligned with memory design v2 (system prompt via builder, atomic exchange commits, consecutive-turn merging, prompt caching, cache-aware usage).
- **2026-12-08:** pre-code revision for [message content](2026-12-05-message-content-design.md): "`Message` … no type changes" replaced by the provider-content and image handoff (Clients → Shared internals).
- **2026-12-09:** pre-code revision for the [client contract](2026-12-08-client-contract-design.md): `complete(const LLMRequest&)` carries the cancel token (decision 2 no longer "signature unchanged"); `stopReason` added instead of omitted; OpenAI client moved from Chat Completions to the Responses API (decision 4 reversed, with reasons); new `OpenAICompatibleClient` section, factory and delivery row; tool-call id rule; Anthropic `max_tokens` default to be raised.
- **2026-12-14:** pre-code revision for [exchange commits](2026-12-14-exchange-commits-design.md): the core half of PR 2 moved to its own branch; `LLMError` gained `Quota` (never retried), `providerCode` and `requestId`. The untested-transport gap is closed by localhost tests in `feat/anthropic-client`.
- **2026-12-30:** pre-code revision for the [Anthropic client](2026-12-30-anthropic-client-design.md): always stream, API version `2026-10-21`, new `ClientOptions` (`streamToolArguments`, `readTimeout`, `totalTimeout`, `extraBodyJson`, `extraHeaders`; no `maxRetries` yet), automatic cache placement, thinking-only retry, transport time and size limits.
