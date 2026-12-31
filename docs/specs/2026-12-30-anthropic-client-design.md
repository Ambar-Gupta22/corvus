# Anthropic client — design spec

**Date:** 2026-12-30
**Revised:** 2026-12-31 (see the revision log at the end)
**Status:** Draft, awaiting approval
**Scope:** `feat/anthropic-client` — the first real backend. `corvus::anthropic(...)` stops being a
stub and talks to Anthropic's Messages API: tool calls, images, streaming, cancel, token counts,
prompt caching, typed errors. Also the transport hardening that was parked until a client sends a
real secret.
**Depends on:** `feat/http-transport` (#1), `feat/message-content` (#11), `feat/client-contract`
(#12), `feat/exchange-commits` (#13), and the fixes to existing code that this client relies on:
`fix/loop-safety` (#14), `fix/transport` (#15) and `fix/build-packaging` (#17). All merged.
**Out of scope:** retries on rate limits and server errors (`feat/retries-backoff`); usage totals and
cost in `RunResult` (`feat/usage-cost`); trimming and the overflow backstop
(`feat/memory-trim-backstop`); interrupting a silent server on cancel (`feat/per-tool-timeout`);
server-side tools, documents, citations, structured outputs as typed features.
**Replaces:** the `AnthropicClient` and `ClientOptions` parts of the
[cloud-clients spec](2026-07-15-cloud-clients-design.md). See "Changes from the earlier spec".

API facts were checked against Anthropic's documentation on 2026-12-29 and 2026-12-30. Nothing here
has been checked against the live API.

## Usage

```cpp
auto llm = corvus::anthropic("claude-opus-5-6");  // key from ANTHROPIC_API_KEY

corvus::ClientOptions options;
options.maxTokens = 8000;
options.extraBodyJson = R"({"output_config": {"effort": "high"}})";
auto tuned = corvus::anthropic("claude-opus-5-6", key, options);
```

## Terms

- **Content block:** one part of a message: text, an image, a tool call, a tool result or thinking.
- **SSE (server-sent events):** the text format streamed replies arrive in: `event:` and `data:`
  lines, with a blank line after each event.
- **Thinking block:** Claude's private reasoning, with a **signature** (the "seal"). The seal is
  valid only while the system prompt, the tools and every earlier message are unchanged.
- **Exact copy:** the reply's content blocks as Anthropic sent them, kept in
  `Message::providerContent` and sent back on later requests.

## Structure

```
LLMRequest -> request writer -> HttpTransport -> SseParser -> reply builder -> LLMResponse
                                      \-> error translator -> LLMError
```

| Unit | Job | File |
|---|---|---|
| Request writer | `LLMRequest` → JSON body | `src/anthropic_wire.h/.cpp` |
| `SseParser` | bytes → complete events; knows nothing about Anthropic | `src/sse_parser.h/.cpp` |
| Reply builder | events → `LLMResponse` | `src/anthropic_wire.h/.cpp` |
| Error translator | status + body, or an `error` event → `LLMError` | `src/anthropic_wire.h/.cpp` |
| `AnthropicClient` | calls the others in order; owns the retry in decision 7 | `src/anthropic_client.cpp` |

All of it is internal. `nlohmann/json` stays out of `include/corvus/`.

The client never changes after creation, and each `complete()` call has its own parser and reply
builder. Several agents may therefore share one client across threads if its transport is
thread-safe, as the default one is.

**Alternatives rejected:** one class doing everything (every test would need a fake network); a
shared base class for all providers (we would be guessing what they share after seeing one; only
`SseParser` is clearly common today).

## Decisions

### 1. Always stream

Every request sends `"stream": true`, whether or not `onToken` is set. There is one path to write and
test, the full output limit is available, and cancel is checked on every chunk. Data keeps arriving
during long answers, so the connection rarely goes silent (see `streamToolArguments` in decision 2).

### 2. `ClientOptions`

```cpp
// include/corvus/llm_client.h
struct ClientOptions {
    std::string baseUrl;         // empty = the provider's own address
    int maxTokens = 64000;       // most tokens one reply may use, thinking included
    bool promptCaching = true;   // ask the provider to cache the repeated start of a request
    bool streamToolArguments = true;  // receive tool arguments as they are written
    std::chrono::milliseconds readTimeout = std::chrono::seconds(120);  // longest silence allowed
    std::chrono::milliseconds totalTimeout = std::chrono::hours(1);     // per HTTP request; 0 = none
    std::string extraBodyJson;   // JSON object merged into the request body
    std::vector<std::pair<std::string, std::string>> extraHeaders;
    std::shared_ptr<HttpTransport> transport;  // null = defaultHttpTransport()
};

LLMClientPtr anthropic(const std::string& model, const std::string& key = "",
                       ClientOptions options = {});
```

`HttpTransport` is forward-declared, so `llm_client.h` doesn't include the transport header.

- **`maxTokens`:** 64000 is within the output limit of every current model.
- **`streamToolArguments`:** by default Anthropic holds back each tool argument until the model has
  finished writing it, so a large one (a whole file, for example) arrives after a long silence. That
  silence could hit `readTimeout`, and it would delay cancel, which is checked when bytes arrive.
  With this on, every tool is sent with `"eager_input_streaming": true` and the pieces arrive as they
  are written. Anthropic documents it for every model; turn it off for a server that rejects the
  field, and raise `readTimeout` then if tools take large arguments.
- **`readTimeout`:** the same 120 s the transport already uses. Real-time callers should lower it: it
  is also the longest that cancel can take on a silent connection.
- **`extraBodyJson`:** merged at the top level. It gives access to provider features without a corvus
  release.
- **No `maxRetries`:** it would do nothing until `feat/retries-backoff`.

The factory throws `std::invalid_argument` for:
- an empty model name, `maxTokens` < 1, `readTimeout` ≤ 0, or a negative `totalTimeout`;
- a `baseUrl` that breaks decision 8, or contains user info, a query or a fragment;
- an `extraBodyJson` that isn't a JSON object, or that sets `model`, `max_tokens`, `messages`,
  `system`, `tools` or `stream`; `cache_control` too, unless `promptCaching` is off;
- an `extraHeaders` entry named `x-api-key`, `anthropic-version` or `content-type`, in any case, or
  one whose name or value the transport would refuse. Caught later, it would look like a `Network`
  error, which the retry branch would retry;
- a key containing a control character, such as a newline read from a file.

These messages never repeat the key or the URL.

An empty `key` is replaced by `ANTHROPIC_API_KEY`, read once at creation. If that is empty too,
creation succeeds and `complete()` throws `LLMError{Auth}` without sending anything.

Two consequences of that, both to be stated in the header comment:
- With a custom `baseUrl` and no `key` argument, the key from the environment is sent to that server.
- A local server that needs no key (Ollama, for example) still needs a non-empty dummy one.

### 3. Request format

`POST {baseUrl}/v1/messages` with the headers `x-api-key`, `anthropic-version: 2026-10-21` and
`content-type: application/json`, plus `extraHeaders`. A trailing `/` on `baseUrl` is ignored.

| corvus | Anthropic |
|---|---|
| Leading `system` messages | top-level `system`, one text block each |
| A later `system` message | `role: "system"`, in place. Only some models accept it; the others return an error |
| `user` | `user`; `content` → text block, `blocks` → text and base64 image blocks |
| `assistant` with an exact copy in our format | the copy, unchanged (except for decision 7) |
| `assistant` otherwise | text block, then one `tool_use` block per call |
| `tool` | `user`, with a `tool_result` block |
| `ToolSpec` | `tools[]` entry; `parametersJson` → `input_schema`; `eager_input_streaming` as set in decision 2 |

Rules:
- **Merging:** neighbours that end up with the same role become one message. In a user message, tool
  results come first, then everything else in its original order. Anthropic rejects text before a
  tool result.
- **Empty or whitespace-only text blocks** are left out, and so is a message with nothing left in it.
  Anthropic's reference requires at least one character. Users also report 400 errors for
  whitespace-only text, though no official page says so. One such message in memory would otherwise
  fail every later request. A tool result with only such text is sent without `content`.
- **Broken UTF-8** is replaced with U+FFFD. The JSON library would otherwise throw.
- **Same input, same bytes:** keys are written in a fixed order. Caching and the seal both need it.
  Tools already arrive sorted by name.
- **Tool arguments** that aren't a JSON object are sent as `{"INVALID_JSON": "<original text>"}`;
  empty arguments as `{}`.
- **Tool schemas:** Anthropic requires `"type": "object"`. If `parametersJson` is an object without a
  `type`, the writer adds it. `Tool::inputSchema()` returns `{}` by default, and one such tool would
  otherwise get every request rejected. Any other `type`, or a `parametersJson` that isn't a JSON
  object, throws `LLMError{InvalidRequest}` naming the tool.
- **Tool-call ids:** Anthropic accepts only letters, digits, `_` and `-`. In rebuilt turns, any other
  character in an id becomes `_`, and a number is added if that clashes with another id in the
  request. The call and its result always get the same new id. Memory keeps the original (client
  contract, decision 7).
- **Images:** an image block with no data or an unsupported media type throws
  `LLMError{InvalidRequest}`.
- Nothing is sent when a rule here throws.
- **An exact copy that can't be read** (a damaged saved session, for example) is ignored, and the
  turn is rebuilt.

Tool errors are sent as their text (`ERROR: ...`). Anthropic's `is_error` flag is not set, because a
`Message` doesn't record whether the tool failed.

### 4. Prompt caching

When `promptCaching` is on, the request carries `"cache_control": {"type": "ephemeral"}` in two
places:

1. **Top level.** Anthropic places it on the last block it can cache, so it follows the conversation.
   Each loop step reuses the step before.
2. **The last `system` block.** A new conversation with the same tools and system prompt reuses them.

The cache itself belongs to Anthropic; corvus only adds the field. Writing to the cache costs about
25% extra, so callers who send one-off questions may turn it off. Platforms and servers that don't
support the top-level field also need it off.

### 5. Reading the reply

`SseParser` accepts LF, CRLF and CR line endings, joins several `data:` lines, and ignores comments.
An event is complete only at its blank line.

| Event | Action |
|---|---|
| `message_start` | read input token counts |
| `content_block_start` | open a block at `index` |
| `text_delta` | append to the block and to `text`; pass to `onToken` |
| `input_json_delta` | append to that call's argument text |
| `thinking_delta`, `signature_delta` | append to the block; never shown |
| `content_block_stop` | close the block |
| `message_delta` | read the stop reason and output token count |
| `message_stop` | the reply is complete; close the connection |
| `error` | the reply has failed (decision 6); close the connection |
| `ping`, unknown events | ignore |

- `text` is every text block joined with nothing between them, so the pieces given to `onToken`
  always add up to exactly `text`.
- `ToolCall::arguments` is the argument text as received, or `{}` if there was none. With
  `streamToolArguments` Anthropic doesn't check that it is valid JSON, so a tool must still reject
  bad input (`typedTool` does; `feat/arg-validation` will do it for every tool). A call cut off
  by the output limit is still listed, so the loop sees it and drops that exchange, as it does today.
- **Exact copy:** `providerContent.format` is `anthropic-messages`, and `json` is
  `{"content": [...]}`. If any block can't be copied exactly, no copy is kept and the turn is later
  rebuilt from `text` and `toolCalls`. That happens for a delta type we don't know, a block that
  never closed, or tool arguments that aren't a JSON object. A block type we don't know is copied
  as it is.
- **Stop reason:** `max_tokens` and `model_context_window_exceeded` → `MaxTokens`; `refusal` →
  `Refusal`; everything else → `Complete`, except the next one.
- **`schema_enforcement_failed`** throws `LLMError{Server}` with that name as `providerCode`. It is
  possible only with structured outputs, set through `extraBodyJson`. Anthropic says to discard the
  reply, run none of its tools, keep it out of the history and send the request again. Throwing does
  the first three, because the loop drops the exchange.
- **How the call ends:** once `message_stop` has arrived the call succeeds, whatever the transport
  reports. After an `error` event it fails with that error. Closing at once in both cases means a
  server that keeps the connection open can't delay the result. The request id isn't lost: the
  transport keeps the headers it has already received (decision 8).
- **Usage:** `promptTokens` = `input_tokens` + `cache_read_input_tokens` +
  `cache_creation_input_tokens`; the last two also fill `cacheReadTokens` and `cacheWriteTokens`.
  Counts in `message_delta` are running totals, so they replace earlier ones.
- **No `message_stop`:** the reply is incomplete, so `LLMError{Network}`, even with status 200. This
  also catches a proxy that answers with a web page. An event whose data isn't valid JSON is treated
  the same way.
- **`onToken` throws:** the exception is caught inside the chunk callback, the connection is closed,
  and the exception is rethrown from `complete()`. It never passes through the HTTP library.

### 6. Errors

| Anthropic | `LLMError::Kind` |
|---|---|
| 401, 403 | `Auth` |
| 402; 429 with `error_code` `enforced_spend_limit_reached` | `Quota` |
| other 429 | `RateLimit` |
| 413; 400 `invalid_request_error` whose message contains `prompt is too long` | `ContextOverflow` |
| 5xx, including 529 | `Server` |
| other 4xx; 3xx, since redirects are never followed | `InvalidRequest` |
| no HTTP response, or a reply without `message_stop` or an `error` event | `Network` |
| the `CancelToken` fired | `Cancelled` |

An `error` event arrives after status 200, so its `error.type` decides instead:
`authentication_error` and `permission_error` → `Auth`; `billing_error` → `Quota`;
`rate_limit_error`, `request_too_large` and `invalid_request_error` as in the table;
`not_found_error` → `InvalidRequest`; everything else → `Server`. `httpStatus` is 200 for these
errors and for `schema_enforcement_failed`.

- **The text match** is the only place the client reads message text. Anthropic gives this error no
  code of its own. If the wording changes, the error becomes `InvalidRequest`: still reported, but
  the later automatic trimming won't start.
- **`providerCode`** is `error.details.error_code` if present, otherwise `error.type`.
  **`requestId`** comes from the body, or from the `request-id` header.
- **`what()`** holds the provider's message, cut at 500 bytes on a character boundary, with control
  characters removed and the API key replaced if it appears. A body that isn't Anthropic's JSON is
  not included.

### 7. One retry without thinking

A broken seal makes Anthropic reject the whole request with a 400. The transcript rule from
`feat/message-content` covers changes to messages, but not a changed system prompt or tool list
between two runs. This error has no code of its own either.

On HTTP status 400 with `invalid_request_error` that isn't `ContextOverflow`, if the request carried
thinking blocks, the client removes every `thinking` and `redacted_thinking` block and sends the
request once more. Text, tool calls and tool results stay. The status arrives before any output, so
`onToken` has received nothing. An `error` event in mid-reply never triggers this retry.

If the second attempt also fails:
- with `InvalidRequest`, the **first** error is thrown, because thinking wasn't the cause;
- with any other kind (`Network`, `Cancelled`, ...), that error is thrown, because it says what
  really happened.

**Not failing again on every request.** The broken blocks are still in memory. When a reply comes
from such a retry, its exact copy also records that:

```json
{"content": [ ... ], "earlierThinkingRemoved": true}
```

The request writer finds the last message with this note, leaves out thinking in every message
before it, and keeps thinking from that message on. The kept seals are valid, because those blocks
were written for exactly that shortened conversation. The note is stored with the message, so the
client stays unchanging and the note is saved wherever the conversation is saved.

If the reply has no exact copy, there is nowhere to put the note. The next request then repeats the
retry.

**Alternatives rejected:** Anthropic's `drop_block` setting (needs a beta header and per-model
knowledge); reporting the error only (adding a tool could make every later run fail).

### 8. Transport safety

- **No key over plain HTTP.** `baseUrl` must be `https://`. `http://` is accepted only when the whole
  host is `localhost`, an IPv4 address in `127.0.0.0/8`, or `[::1]`. `http://localhost.example.com`
  is refused.
- **Total time limit.** `HttpRequest` gains `std::chrono::milliseconds totalTimeout{0}` (0 = none),
  filled from `ClientOptions`. Today only silence is limited (`readTimeout`), so a server sending one
  byte a minute could hold a run forever.
- **Size limit.** `HttpRequest` gains `std::size_t maxResponseBytes = 64 MiB`. It covers streamed and
  non-streamed bodies; streamed ones have no limit today. The body of a streamed request that fails
  (non-2xx) is still cut at 256 KB and keeps its HTTP status.
- **Headers survive a failure.** When a request fails after the response headers arrived (we closed
  the connection, it dropped, or a limit was reached), `HttpResponse::headers` still holds them.
  `status` stays 0. Today they are lost, and the provider's request id with them.

`MockHttpTransport` does the same for `maxResponseBytes` and headers. Reaching either limit gives
status 0, which becomes `LLMError{Network}`.

**A trap in cpp-httplib 0.65.0.** `set_max_timeout` alone does nothing for corvus. The library
measures from `Request::start_time_`, which its `Post`/`Get` helpers set but `send(Request)`, the
call we use, does not. Measured on a local server that streams for 3 s, with a 1 s limit: 3.3 s and
no error without it, stopped at 1.0 s with it. The transport must set `start_time_` itself, and a
localhost test must fail if a library update changes this.

## Known limits

- **Lost reasoning is silent.** corvus has no logging, so the caller isn't told when decision 7
  removed thinking.
- **A retry can be wasted** on an unrelated 400 when the request carried thinking. It costs one round
  trip.
- **Cancel waits for bytes.** On a completely silent connection it takes effect at the next byte or
  at `readTimeout`, so up to 2 minutes by default. `feat/per-tool-timeout` is the place for a fix that
  doesn't depend on the server.
- **Uploads over 1 MB may wait up to a second.** For those, the transport first asks the server for
  permission to send (`Expect: 100-continue`), and a server may ignore the question. Without asking,
  an early 413 is lost when the server closes the connection during the upload, and the client would
  report `Network` and not `ContextOverflow`.
- **A slow upload can overrun `totalTimeout`.** cpp-httplib applies that limit to reading only. Each
  wait while sending is limited by `readTimeout`, and connecting by its own 10 s.
- **Some models may accept a broken seal** without an error (Opus 5.5, Sonnet 5.5 and Haiku 5.5 are
  documented this way). The old thinking then reaches the model and is billed, and decision 7 never
  starts.
- **Very large whole numbers** in tool arguments (beyond 64 bits) lose precision when the turn is
  sent back. The tool itself receives the original text.
- **`http://` on a private network** is refused. An explicit opt-in can be added if users need it.

## Changes

| File | Change |
|---|---|
| `include/corvus/llm_client.h` | `ClientOptions`; third parameter of `anthropic()`; comments |
| `include/corvus/http_transport.h` | `HttpRequest::totalTimeout`, `HttpRequest::maxResponseBytes`; comment on `HttpResponse::headers` |
| `include/corvus/mock_http_transport.h` | enforce `maxResponseBytes`; keep headers on failure |
| `include/corvus/types.h` | comment only: `ProviderContent::json` may also hold the client's own notes beside the verbatim turn |
| `src/sse_parser.h/.cpp`, `src/anthropic_wire.h/.cpp`, `src/anthropic_client.cpp` | new |
| `src/httplib_transport.cpp` | total time limit; size limit for streamed bodies; headers kept on failure |
| `src/clients_stub.cpp` | `anthropic()` removed; `openai()` and `ollama()` still throw |
| `examples/anthropic_quickstart.cpp` | new; see Testing |
| `tests/`, `CMakeLists.txt`, `examples/CMakeLists.txt` | new files; tests may include `src/` headers |
| `docs/plans/2026-07-15-cloud-clients-plan.md` | PR 2 marked as replaced by this spec |
| `docs/CODE_TOUR.md`, `docs/ARCHITECTURE.md`, `docs/HISTORY.md`, `README.md`, `CLAUDE.md` | updated where this makes them stale |

No dependency is added. Existing calls to `anthropic(model)` and `anthropic(model, key)` compile
unchanged.

## Testing ($0, no key)

**1. Scripted network (`MockHttpTransport`), every build and CI.** Replies are written by hand from
Anthropic's documentation.
- **`SseParser`:** all line endings, comments, several `data:` lines, an unfinished last event. Every
  script also runs one byte at a time with identical results.
- **Request:** full JSON for text, tools, images, merging, both cache places and caching off; each
  rule in decision 3, including a tool with the default `{}` schema, whitespace-only text, and ids
  that need mapping or clash; `streamToolArguments` on and off; every refused option in decision 2;
  the same request built twice is byte-identical.
- **Reply:** text, two tool calls in one turn, thinking with its seal, token counts, every stop
  reason, unknown events, deltas and blocks, a cut-off reply, a throwing `onToken`. After
  `schema_enforcement_failed` no tool runs and memory is unchanged.
- **Round trip:** a reply with thinking is stored and sent back with equal content.
- **Errors:** every row of decision 6, by status and by event; the key never appears in any field.
- **Decision 7:** one retry only; the note is stored; the next request succeeds first time without
  the old thinking and with the new; both failure rules; no retry without thinking, on
  `ContextOverflow`, or on an `error` event.
- **Whole agent:** the real `Agent` finishes a task with several tools through the real client.

**2. A local server (`tests/local_server.h`, on `127.0.0.1`), every build and CI.** It tests the
real transport: nothing listening, too slow, cut off mid-reply, cancel mid-stream, total time limit,
size limit, a server that stays open after `message_stop` or `error`, the request id of a mid-reply
error, and two threads sharing one client (also under TSan). Time limits are fractions of a second.

The server came with `fix/transport` and sends exactly the bytes a test gives it, so it can also
misbehave on purpose. It serves one connection today; this branch extends it to serve several, for
the retry in decision 7 and the shared-client test. An early 413 on a large upload is tested here
through the whole client, and must arrive as `ContextOverflow`.

**3. Ollama, by hand.** Its documentation lists support for this format at `/v1/messages`.
`examples/anthropic_quickstart.cpp` takes a base URL and model, so it can run against a free local
model with `promptCaching` off and a dummy key. It can also save the raw reply to a file, so that
anyone with a key can record a real one. Only the reply is saved; the key is never written.

**What this doesn't prove:** seals and caching are tested only against our own scripts, and TLS
isn't tested at all, neither certificate errors nor a server that hangs up. The docs will say the
client was checked against Anthropic's documentation, not the live API, and will mention Ollama only
if that run was done.

## Acceptance

- All new and existing tests pass on Linux, macOS and Windows, and under ASan/UBSan and TSan.
- `examples/anthropic_quickstart.cpp` builds in CI. It isn't run there, because it needs a server.
- No public header includes a third-party header.

## Changes from the earlier spec

| Topic | [Cloud-clients spec](2026-07-15-cloud-clients-design.md) | Here |
|---|---|---|
| Streaming | only with `onToken` | always |
| `anthropic-version` | `2023-06-01` | `2026-10-21` |
| Cache markers | last tool, system, last message | top level and system |
| `maxTokens` default | 4096 | 64000 |
| `ClientOptions` | `maxRetries` | dropped for now; `streamToolArguments`, `readTimeout`, `totalTimeout`, `extraBodyJson`, `extraHeaders` added |
| Image limits | client checks the provider's size limits | left to the provider: limits vary by platform and change |
| Broken seal | drop all provider content, retry once | remove thinking only, retry once, remember it |
| Streamed size | unlimited | 64 MiB |

## Revision log

- **2026-12-31, before any code:** the fix branches are merged (#14, #15, #17). The local test server
  is now `tests/local_server.h` and not a second copy of cpp-httplib. The 1 MB limit for asking
  before an upload is listed under known limits. The transcript, request, reply and error rules are
  unchanged.
