# Exchange commits, typed errors and system prompt — design spec

**Date:** 2026-12-14
**Status:** Draft, awaiting review
**Scope:** `feat/exchange-commits` — the core changes the agent needs before a model call can fail:
(1) memory is saved one whole exchange at a time, (2) model-call failures are a typed `LLMError`,
(3) replies carry token `Usage`, (4) the system prompt is agent configuration.
**Split from:** `feat/anthropic-client`, which now holds only the client itself and depends on this
branch. Two branches keep each diff reviewable: this one changes loop behaviour and has no network
code; the next one is wire format.
**Depends on:** `feat/client-contract` (merged, #12).
**Out of scope:** any real client, SSE parsing, `ClientOptions` and the parked transport hardening
(`feat/anthropic-client`); usage totals and cost in `RunResult` (`feat/usage-cost`); retries and the
`Retry-After` value (`feat/retries-backoff`); the sanitizer, trimming and overflow backstop
(`feat/memory-trim-backstop`).

## The problem

A model remembers nothing between calls, so the agent resends the conversation every time. That
conversation lives in `Memory`, a list of messages. One question that needs a tool looks like this:

| # | Role | Message |
|---|---|---|
| 1 | user | What's the weather in Delhi? |
| 2 | assistant | *(tool call)* `get_weather("Delhi")` |
| 3 | tool | 31°C |
| 4 | assistant | It's 31°C in Delhi. |

Providers enforce one rule: every tool call (2) must be followed by its result (3).

Today the loop saves each message as soon as it exists
([agent.cpp L246](../../src/agent.cpp#L246), [L331](../../src/agent.cpp#L331),
[L397](../../src/agent.cpp#L397)). `MockLLM` never fails, so this has been safe. A real client will
fail: the network drops, a key is wrong, a limit is hit. Then:

| What fails | What memory is left holding | Result |
|---|---|---|
| The first model call | A question with no answer | A retry stores the question again, and the model sees it twice |
| A hand-written `Tool` throws between 2 and 3 | A tool call with no result | The provider rejects every later request. The conversation is stuck, permanently once it is saved to disk |

## Terms

- **Exchange:** one model reply plus the result of every tool it called. The first exchange of a run
  also includes the user's task.
- **Atomic:** all of it happens, or none of it does.
- **Commit:** copy a finished exchange into `Memory`.

## Usage

```cpp
auto agent = corvus::AgentBuilder()
                 .withModel(llm)
                 .withSystemPrompt("You are a polite weather assistant.")
                 .build();
try {
    auto result = agent.run("What's the weather in Delhi?");
} catch (const corvus::LLMError& e) {
    if (e.kind() == corvus::LLMError::Kind::Auth) {
        std::cerr << "Check your API key\n";
    } else {
        std::cerr << e.what() << " (request " << e.requestId() << ")\n";
    }
}
```

After a failed first call, memory is exactly as it was, so the same task can be run again.

## Decisions

### 1. The loop buffers one exchange and commits it with `Memory::appendAll`

The loop collects the exchange in a local `pending` list and makes one call when it is complete.

```cpp
// include/corvus/memory.h
class Memory {
public:
    // ...append, context, clear unchanged...

    // Record several turns, in order, as one unit. The default calls append()
    // for each, which is NOT atomic: override it if a failure or another
    // thread could otherwise expose half a batch. An empty batch does nothing.
    virtual void appendAll(const std::vector<Message>& messages);
};
```

- The default implementation keeps existing `Memory` subclasses compiling and working.
- `InMemoryMemory` overrides it under one lock, so another thread never reads half a batch. It
  copies the batch and reserves space before changing the stored list, so running out of memory
  also leaves the list unchanged.
- `SqliteMemory` will override it as one transaction.

**Alternatives rejected:**
- *`begin`/`commit`/`rollback` on `Memory`:* every implementation would have to get rollback right,
  for no gain over a local list.
- *Snapshot, then `clear()` and re-append on failure:* costs time proportional to the history, races
  with other users of the same memory, and would rewrite a database.

### 2. What is committed, and when

| Situation | Committed | How the run ends |
|---|---|---|
| Final answer | task (first exchange only) + answer | `Answered` |
| Reply with tool calls, all results in | task (first only) + reply + results | continues |
| Model call throws `LLMError` (not `Cancelled`) or any other exception | nothing from this exchange | the exception reaches the caller |
| Model call throws `LLMError{Cancelled}` | nothing from this exchange | `Cancelled` |
| Cancel seen right after the model call returns | nothing from this exchange | `Cancelled` |
| Cancel while tools are running | the whole exchange; calls not yet started get `ERROR: skipped: run cancelled` | `Cancelled` |
| Cut off, refused or filtered, with content and no tool calls | task (first only) + the partial reply | `MaxTokens` / `Refusal` / `Filtered` |
| Cut off, refused or filtered, with tool calls or with no content at all | nothing from this exchange | `MaxTokens` / `Refusal` / `Filtered` |
| A caller's callback throws | nothing from this exchange | the exception reaches the caller |
| Iteration limit reached | already committed, one exchange at a time | `MaxIterations` |

Exchanges committed earlier in the run always stay; each one is valid on its own.

Cancel during tools commits because those tools may have acted on the world. If memory forgot a sent
email, the model could send it again.

**Behaviour change: the task is stored only with a reply.** Until now the task stayed in memory even
when the run produced nothing. It no longer does, so a retry never stores it twice. An application
that shows its chat history from `Memory` must keep an unanswered question itself.

### 3. The loop turns a throwing tool into an error result

`Tool::execute` must not throw. `makeTool` enforces that for lambdas, but a hand-written `Tool`
subclass can still break it. The loop now catches the exception and uses the same result `makeTool`
would: `ToolResult::fatal(e.what())`, or `"unknown exception in tool"` for anything that isn't a
`std::exception`. The model sees `ERROR: ...`, the call counts in `toolCallsExecuted`, and the run
continues.

This replaces the rule in memory spec §6, which discarded the exchange. Discarding would also forget
the tools that ran before the broken one, with the same "send the email again" risk.

As with `makeTool`, the exception text reaches the model, so tools must not put secrets in it.

### 4. `LLMError` says what kind of failure it was

```cpp
// include/corvus/llm_client.h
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
};
```

Additions to the cloud-clients spec:
- **`Quota`:** some providers report an exhausted balance with the same 429 status as a short-term
  rate limit. As `RateLimit`, the later retry policy would keep retrying a call that cannot succeed.
- **`providerCode` and `requestId`:** enough to diagnose a failure without parsing message text.
  Either may be empty.

Rules for every client:
- `what()` and the other fields never contain the API key or the request body.
- `complete()` reports failures by throwing `LLMError`. The loop lets any other exception through
  unchanged.

The loop handles only `Cancelled`, turning it into a normal result with `end == RunEnd::Cancelled`.
Every other kind reaches the caller: from `run()` directly, or from `future.get()` after
`runAsync()`. Text already sent to `onToken` before a failure can't be taken back, so a caller that
displays it should mark it as incomplete.

### 5. `Usage` carries the provider's own token counts

```cpp
// include/corvus/llm_client.h
struct Usage {
    int promptTokens = 0;      // everything sent, cached or not
    int completionTokens = 0;  // everything the model wrote
    int cacheReadTokens = 0;   // part of promptTokens, read from the provider's cache
    int cacheWriteTokens = 0;  // part of promptTokens, written to the cache
};
struct LLMResponse {
    // ...existing fields...
    Usage usage;  // all zero if the provider sent none
};
```

corvus never counts tokens here. Each client copies the provider's numbers and converts them to the
meanings above. This branch adds the type only; the loop does not read it yet.

### 6. The system prompt is agent configuration

`AgentBuilder::withSystemPrompt(std::string)` stores the prompt in `Agent::State`. Every request is
then built in this order:

1. one `role == "system"` message with the prompt, if it isn't empty;
2. `memory->context()`;
3. `pending`, which holds the task during the first call and is empty afterwards.

The prompt is never written to `Memory`, so `clear()` and trimming can't remove it, and an old saved
conversation uses the current prompt. A later call replaces an earlier one; an empty string means no
system prompt. A system message the user appended to memory by hand is still sent, after this one.

The limits constructor of `Agent` gains a trailing `std::string systemPrompt = ""`, which is how the
builder passes it. Existing calls compile unchanged.

### 7. `MockLLM` can fail, and records what it was asked

```cpp
// include/corvus/mock_llm.h
MockLLM& fail(LLMError error);                          // queue a turn that throws
const std::vector<LLMRequest>& requests() const;        // every request received, oldest first
```

`fail` queues in order with `reply` and `callTool`, so a test can fail any chosen call. `requests()`
also records calls that threw.

## The loop after this change

```
pending = [task]
repeat up to maxIterations:
    cancelled?                          -> end Cancelled (pending dropped)
    request = [system] + memory->context() + pending
    response = llm->complete(request)
        LLMError{Cancelled}             -> end Cancelled (pending dropped)
        any other exception             -> reaches the caller (pending dropped)
    cancelled?                          -> end Cancelled (pending dropped)
    stop reason isn't Complete:
        content and no tool calls       -> pending += reply; appendAll(pending)
        end MaxTokens / Refusal / Filtered
    pending += reply
    no tool calls                       -> appendAll(pending); end Answered
    for each tool call                  -> pending += its paired result
    appendAll(pending); pending = []
    cancelled?                          -> end Cancelled
end MaxIterations
```

`pending` is a local variable, so leaving the function on any path discards it with no cleanup code.

## Known limits

- **A failed commit can't undo tools.** If `appendAll` throws (a full disk, for example), the error
  reaches the caller, but the tools have already run. The same applies when a callback throws.
- **An exception carries no `RunResult`.** Iteration and tool counts of a failed run are lost.
- **A custom `Memory` without an `appendAll` override is not atomic.** The loop still only offers it
  complete exchanges, so the risk is limited to its own failure part-way through a batch.

## Changes

| File | Change |
|---|---|
| `include/corvus/llm_client.h`, `src/llm_client.cpp` (new) | `LLMError`, `Usage`, `LLMResponse::usage` |
| `include/corvus/memory.h`, `src/memory.cpp` | `Memory::appendAll` with its default; `InMemoryMemory` override |
| `include/corvus/agent.h`, `src/agent.cpp` | `State::systemPrompt` and the constructor parameter; buffered commits; request assembly; `Cancelled` handling; tool exceptions caught |
| `include/corvus/agent_builder.h`, `src/agent_builder.cpp` | `withSystemPrompt` |
| `include/corvus/mock_llm.h`, `src/mock_llm.cpp` | `fail`, `requests` |
| `tests/` | See Testing |
| `docs/CODE_TOUR.md`, `docs/ARCHITECTURE.md`, `docs/HISTORY.md`, `CLAUDE.md`, `README.md` | Updated where this makes them stale; Appendix A entries "Memory writes not atomic per exchange" and "No system prompt" marked fixed |

No dependency is added. Code that uses the current public API compiles unchanged.

## Testing (offline, MockLLM, no key)

- **Commits:** failure on the first call leaves memory empty, and a retry stores the task once;
  failure on the third call leaves exactly two exchanges; each row of the decision 2 table has a test.
- **Cancel:** `LLMError{Cancelled}` gives `end == Cancelled` and commits nothing from that exchange;
  cancel during tools commits the exchange with every call paired.
- **Throwing tool:** a `Tool` subclass that throws a `std::exception`, and one that throws something
  else. The model sees the error, the run continues, and every call has a result.
- **`appendAll`:** order kept; empty batch does nothing; a subclass with only `append` gets the
  default; a reader thread never sees half a batch from `InMemoryMemory` (also run under
  ThreadSanitizer in CI).
- **System prompt:** first in every request, never in `context()`, still sent after `clear()`, absent
  when empty; the first request also contains the uncommitted task.
- **`LLMError`:** fields round-trip; non-`Cancelled` kinds reach the caller through both `run()` and
  `runAsync()`; the agent can run again afterwards.
- **`MockLLM`:** `fail` keeps its place in the queue; `requests()` includes the call that threw.

**Existing checks that change.** Three in `tests/test_client_contract.cpp` expect the task to stay in
memory ([L126](../../tests/test_client_contract.cpp#L126),
[L150](../../tests/test_client_contract.cpp#L150),
[L206](../../tests/test_client_contract.cpp#L206)). They become `0` instead of `1`, following
decision 2. Every other existing test must pass unchanged.

## Acceptance

- Every test above passes on Linux, macOS and Windows, and under ASan/UBSan and TSan.
- In every situation in the decision 2 table, memory contains no tool call without its result.
