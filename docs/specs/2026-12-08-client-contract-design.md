# Client contract — design spec

**Date:** 2026-12-08
**Status:** Approved 2026-12-08
**Scope:** `feat/client-contract` — the core changes every real client needs before the first one
is written: (1) cancel reaches the model call, (2) the model's stop reason reaches the loop,
(3) tool names are checked at registration, (5) a cancelled run never starts another tool. Plus
the client-side rule (4) for tool-call ids, and the revised client plan (OpenAI via the Responses
API, a new generic OpenAI-compatible client).
**Depends on:** `feat/message-content` (merges first; both touch `llm_client.h`, `agent.cpp`,
`mock_llm.h`).
**Out of scope:** any real client (`feat/anthropic-client` and later), `LLMError` and its
`Cancelled` kind (arrive with `feat/anthropic-client`), atomic exchange commits, JSON Schema
normalization for MCP tools (Phase 3), models without native tool calling (ReAct/GBNF, Phase 2).

## Goal

`feat/message-content` makes a `Message` able to hold what every provider sends. A check of that
work against the cloud-clients spec found five more gaps. Four of them change public headers, so
they land in the core now, while `MockLLM` is the only `LLMClient` and a breaking change costs
almost nothing:

| # | Gap in plain words | What goes wrong today |
|---|---|---|
| 1 | The model call never sees the `CancelToken` ([agent.cpp L272](../../src/agent.cpp#L272)) | Cancel waits for the whole model response, which can be many seconds with thinking on |
| 2 | The loop can't tell *why* the model stopped | A cut-off or refused answer is reported as `completed = true`; a cut-off tool call arrives with broken JSON and runs |
| 3 | Any string is accepted as a tool name | `"get weather"` or `"fs/read"` registers fine, then every request fails with a 400 |
| 4 | Providers disagree on tool-call id format | Moving a conversation to Mistral fails on `toolu_…` ids; some Gemini paths return no id |
| 5 | Tools still run after cancel ([agent.cpp L340-398](../../src/agent.cpp#L340-L398)) | Cancel while the model answers, and the tools it asked for (robot arm, file write) run anyway |

Gap 4 is fixed inside clients, so this spec only states the rule. The rest change code in this
PR.

## Target usage

Nothing changes for a developer who uses `AgentBuilder`, except they can now see why a run ended:

```cpp
auto result = agent.run("Summarize the log");
switch (result.end) {
    case corvus::RunEnd::Answered:  show(result.output); break;
    case corvus::RunEnd::MaxTokens: show(result.output + " [cut off]"); break;
    case corvus::RunEnd::Refusal:
    case corvus::RunEnd::Filtered:  show("The model declined."); break;
    default:                        show(result.output); break;  // Cancelled, MaxIterations
}
```

A developer who writes their own `LLMClient` gets one request object instead of three arguments:

```cpp
LLMResponse complete(const LLMRequest& req) override {
    // req.messages, req.tools, req.onToken, req.cancel
}
```

## Decisions

1. **`complete()` takes one request object (gap 1).**

   ```cpp
   // include/corvus/llm_client.h
   struct LLMRequest {
       std::vector<Message> messages;
       std::vector<ToolSpec> tools;   // may be empty
       TokenCallback onToken;         // optional streaming
       CancelToken cancel;            // fires -> the client stops the request
   };

   class LLMClient {
   public:
       virtual LLMResponse complete(const LLMRequest& request) = 0;
       // name() unchanged
   };
   ```

   - **Why a struct and not a fourth argument:** every later addition (system prompt, a per-call
     option) would break every client again. A struct grows by adding members; old clients keep
     compiling.
   - **Cost:** the loop moves `memory->context()` (already returned by value) into the request, so
     no extra copy of the messages. Tool specs are copied once per turn (a few small strings).
   - **What a client must do with `cancel`:** pass it to `transport->post(req, onChunk, cancel)`,
     which already checks it on every received chunk and closes the socket. From
     `feat/anthropic-client` on, the client then throws `LLMError{Cancelled}` and the loop turns
     that into a normal cancelled result. Until then the only client is `MockLLM`, which answers
     instantly.
   - **Breaking change:** anyone who implemented `LLMClient` must change one signature. Allowed
     pre-1.0; noted in HISTORY.

2. **Every response says why the model stopped (gap 2).**

   ```cpp
   // include/corvus/llm_client.h
   enum class StopReason {
       Complete,   // the model finished its turn: a final answer or tool calls (default)
       MaxTokens,  // cut off by the output token limit
       Refusal,    // the model declined to answer
       Filtered,   // the provider's safety filter blocked or cut the output
   };
   struct LLMResponse {
       // ...existing fields...
       StopReason stopReason = StopReason::Complete;
   };
   ```

   Each client maps its provider's field. Anything a client doesn't recognise maps to `Complete`,
   so a new provider value never breaks a run. Starting map (each client branch re-checks it
   against the provider's current docs):

   | corvus | Anthropic `stop_reason` | OpenAI Chat `finish_reason` | Responses API (OpenAI, xAI) | Gemini `finishReason` | Ollama `done_reason` |
   |---|---|---|---|---|---|
   | `MaxTokens` | `max_tokens`, `model_context_window_exceeded` | `length` | `incomplete`, reason `max_output_tokens` | `MAX_TOKENS` | `length` |
   | `Refusal` | `refusal` | `message.refusal` set | `refusal` content item | — | — |
   | `Filtered` | — | `content_filter` | `incomplete`, reason `content_filter` | `SAFETY`, `RECITATION`, `BLOCKLIST`, `PROHIBITED_CONTENT`, `SPII` | — |
   | `Complete` | everything else | everything else | everything else | everything else | everything else |

3. **The loop's rule for a stop that isn't `Complete`.** If `stopReason` is `MaxTokens`,
   `Refusal` or `Filtered`:
   - **No tool from that response runs.** A cut-off response may hold a half-written tool call,
     and a refused or filtered one shouldn't act. This is the safe default for a robot.
   - **The run stops** with `completed = false` and `end` set to the matching `RunEnd`.
   - **Memory:** if the response has no tool calls, the assistant turn is stored as usual (text
     and `providerContent`) so the user can say "continue", unless it is completely empty (no
     text, no blocks, no provider content), in which case nothing is stored. If it has tool calls,
     the turn is **not stored**: a turn with tool calls but no results would break the
     "every call has a paired result" rule.
   - **Output:** the response text if any (the best answer so far otherwise), else a marker:
     `[stopped: max_tokens]`, `[stopped: refusal]`, `[stopped: filtered]`.

4. **`RunResult` says why the run ended.**

   ```cpp
   // include/corvus/agent.h
   enum class RunEnd { Answered, Cancelled, MaxIterations, MaxTokens, Refusal, Filtered };
   struct RunResult {
       // ...existing fields...
       RunEnd end = RunEnd::Answered;
   };
   ```

   `completed` stays and means exactly `end == RunEnd::Answered`, so existing code keeps working.
   Callers branch on `end` instead of parsing marker strings like `[cancelled]`.

5. **Cancel is checked at two more points in the loop (gap 5).** Today it is checked only at the
   top of each turn.
   - **Right after `complete()` returns:** if cancelled, the response is thrown away (not stored,
     no tool runs) and the run ends with `RunEnd::Cancelled`. Cancel means "stop acting", so acting
     on a response that arrived after it would be wrong.
   - **Before each tool call** (cancel can fire while an earlier tool or the gate is running):
     this call and every later call in the response are not run. Each still gets its paired result
     `ERROR: skipped: run cancelled` (the "every call gets exactly one result" rule from loop
     guards), counts in `toolCallsSkipped`, and fires `onToolCall`/`onToolResult` as usual. The run
     then ends with `RunEnd::Cancelled` without asking the model again.
   - A tool that is already running is not interrupted; it sees `ctx.cancel` as before.

6. **Tool names are checked when a tool is registered (gap 3).** `ToolRegistry::registerTool`
   throws `std::invalid_argument` unless the name matches `^[A-Za-z_][A-Za-z0-9_-]{0,63}$`: it
   starts with a letter or `_`, then letters, digits, `_` or `-`, at most 64 characters. That is
   the set every provider we target accepts (OpenAI allows no dots, Gemini needs a letter or `_`
   first, and 64 is the lowest length limit). The error says which rule failed. Every tool reaches
   the agent through the registry, so this one check covers `makeTool`, `typedTool` and subclasses.
   Phase 3 note: MCP tools are named `<server>__<tool>`; the MCP adapter must shorten names over
   64 characters (e.g. truncate plus a short hash) before registering.

7. **Tool-call ids: a rule for clients, no core change (gap 4).** `ToolCall.id` stays whatever
   string the issuing provider sent. A client whose provider rejects an id it is sending back (for
   example Mistral needs exactly 9 letters or digits) maps it to a valid one **for that request
   only**: the same original id always becomes the same new id, in both the assistant's tool call
   and the paired tool result. The stored messages keep the original ids. A client whose provider
   returns a tool call without an id creates a unique one (as `MockLLM` already does).
   Implemented in the generic OpenAI-compatible client; any client may need it.

8. **The revised client plan.** Recorded in the cloud-clients spec (revised in place, pre-code)
   and the CLAUDE.md branch plan:

   | Branch | Change |
   |---|---|
   | `feat/anthropic-client` | Uses `LLMRequest` and `StopReason`; raises `ClientOptions.maxTokens` from 4096 (thinking counts toward the limit, so 4096 cuts answers short; the exact default is set in that branch from the model's limits) |
   | `feat/openai-client` | **Responses API** (`/v1/responses`) instead of Chat Completions: only it can send reasoning back (encrypted reasoning items with `store: false`) |
   | `feat/openai-compatible-client` (new) | One client for any Chat-Completions-style endpoint, configured by base URL and headers: DeepSeek, Grok (legacy endpoint), Gemini's OpenAI endpoint, OpenRouter, Mistral, Groq, Together, vLLM, llama.cpp server, LM Studio, Ollama `/v1`. Stores the whole raw assistant message as provider content (`feat/message-content` decision 5); implements decision 7 |

## Changes

| File | Change |
|---|---|
| `include/corvus/llm_client.h` | `LLMRequest`; `complete(const LLMRequest&)`; `StopReason` + `LLMResponse::stopReason` |
| `include/corvus/agent.h` | `RunEnd` + `RunResult::end`; `toolCallsSkipped` comment now includes "after cancel" |
| `src/agent.cpp` | Builds the request (moves `context()` in, passes `token`); stop-reason rule (decision 3); two new cancel checks (decision 5); sets `end` on every return path |
| `include/corvus/mock_llm.h`, `src/mock_llm.cpp` | New `complete` signature; queued responses can carry a `stopReason` (via `respond(LLMResponse)` from `feat/message-content`) |
| `src/tool_registry.cpp`, `include/corvus/tool_registry.h` | Name check (decision 6) and its comment |
| `tests/` | See Testing; existing tests updated to the new `complete` signature |
| `docs/specs/2026-07-15-cloud-clients-design.md` | Revised in place (pre-code): `LLMRequest` replaces "signature unchanged", `stopReason` no longer omitted, OpenAI client on the Responses API, new generic client section, id rule, `maxTokens` note; revision log entry |
| `docs/CODE_TOUR.md`, `docs/HISTORY.md`, `CLAUDE.md`, `README.md` | Updated for the new types, the breaking `LLMClient` change and the branch plan |

## Testing (offline, MockLLM)

- **Request reaches the client:** a spy client records the `LLMRequest`: messages equal memory,
  tools equal the registry's specs, `onToken` is the caller's, `cancel` is the run's token
  (cancelling the run's token shows as cancelled inside the client).
- **Stop reasons:**
  - `MaxTokens` with text only → `completed == false`, `end == MaxTokens`, output is the text,
    turn stored.
  - `MaxTokens` with a tool call → tool not executed, turn not stored, output marker
    `[stopped: max_tokens]`, model not called again.
  - `Refusal` and `Filtered` with empty content → nothing stored, matching marker and `end`.
  - Default `Complete` → every existing test passes unchanged; `end == Answered` exactly when
    `completed`.
- **Cancel after `complete()`:** cancel from `onToken` during the model call → no tool runs, the
  assistant turn isn't stored, `end == Cancelled`.
- **Cancel between tools:** the first of three tools cancels the token → tools 2 and 3 don't run,
  each gets `ERROR: skipped: run cancelled`, `toolCallsSkipped == 2`, callbacks fire for all three,
  the model isn't called again.
- **`RunEnd` on every path:** answered, cancelled at loop top, max iterations.
- **Tool names:** valid (`calc`, `_x`, `get-weather`, 64 chars) register; invalid (empty,
  `get weather`, `fs/read`, `a.b`, `1tool`, 65 chars) throw `std::invalid_argument`.
