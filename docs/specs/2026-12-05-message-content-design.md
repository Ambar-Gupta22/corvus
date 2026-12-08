# Message content — design spec

**Date:** 2026-12-05
**Status:** Approved 2026-12-08
**Scope:** `feat/message-content` — let a `Message` carry more than one plain string: (a) a list of
portable **content blocks** (text, image) for what the developer sends, and (b) an opaque
**provider content** slot so an assistant turn round-trips to its provider exactly as received.
**Out of scope:** any real client rendering (lands with `feat/anthropic-client` /
`feat/openai-client`), images in tool results (additive follow-up, below), document/audio blocks,
image URLs, the memory view/backstop code itself (`feat/memory-trim-backstop`).

## Goal

`Message.content` is one `std::string` ([types.h L81](../../include/corvus/types.h#L81)). That was
enough for Phase 0, but two needs arrive with the first real client, and both change a public type
that the clients, `SqliteMemory` and user code will be built on. Changing it after them means
rewriting both clients, migrating stored sessions and breaking users, so it lands first.

1. **Images in.** corvus targets robots, drones and games: camera frames and screenshots. "Here is
   the frame, is the path clear?" is a message made of parts (image + text). Anthropic, OpenAI and
   Ollama all accept that; corvus can't express it.
2. **Exact round-trip out.** Current Claude models think on every request (on Claude Opus 5.5
   thinking cannot be turned off). An assistant turn comes back as e.g.
   `[thinking(signature), text, tool_use, tool_use]`, and the API requires those blocks to be sent
   back **unchanged** on later requests. The signature is bound to the conversation before it:
   editing, reordering or removing an earlier turn invalidates every later thinking block, and
   where the check is enforced the request fails with a 400. Today the loop keeps only `text` +
   `toolCalls`, so the reasoning is lost on every tool round, and a loop that rebuilds the turn
   from portable fields can't guarantee the original block order. The same "send it back verbatim"
   rule applies to `redacted_thinking`, server-side compaction blocks and server-tool blocks.

   This is not Anthropic-specific. Every major provider now has a "send the reasoning back" rule,
   each in a different place, and several fail hard when it's dropped (survey, 2026-12-07):

   | Provider / API | What must come back | Where it lives | If dropped |
   |---|---|---|---|
   | Anthropic Messages | `thinking` / `redacted_thinking` blocks with `signature` | content blocks of the assistant turn | 400 where enforced; otherwise reasoning lost |
   | Google Gemini 3 (native) | `thoughtSignature` | on the `functionCall` part it arrived on (first call only, for parallel calls) | **400** on function calling |
   | Gemini via OpenAI-compatible endpoint | same signature | `tool_calls[i].extra_content.google.thought_signature` (non-standard field) | **400**; standard OpenAI SDKs drop the unknown field |
   | OpenAI Responses | `reasoning` items (`encrypted_content`) | output items, interleaved with `function_call` items, order matters | reasoning lost (worse results) |
   | xAI Grok Responses | `reasoning` items (`encrypted_content`), unchanged and in order | output items | silent: 200 OK, worse results |
   | DeepSeek (thinking + tools) | `reasoning_content` | field on the assistant message | **400** when `tools` is set |
   | OpenRouter | `reasoning_details` (or `reasoning`), exact sequence | field on the assistant message | reasoning lost / upstream errors |
   | Ollama | `thinking` | field on the assistant message | reasoning lost |
   | OpenAI Chat Completions | nothing (reasoning never returned) | — | — |

   The shapes have nothing in common except one thing: **the provider's own representation of the
   assistant turn, kept whole and sent back unchanged, always works.** Rebuilding the turn from
   portable fields loses something in every row above. Frameworks that support many providers
   converge on the same answer (per-message "provider data" kept next to the portable fields).

These are different problems with different owners, so they get two mechanisms: **blocks** are
portable and written by the developer; **provider content** is opaque and written by a client.

Target usage:

```cpp
std::string frame = camera.captureJpeg();          // raw bytes, not base64

auto result = agent.run({
    corvus::imageBlock(std::move(frame), "image/jpeg"),
    corvus::textBlock("Is the path ahead clear? Answer yes or no."),
});
```

Nothing changes for text-only code: `agent.run("…")`, `msg.content`, `MockLLM` all work as today.

## Decisions

1. **`content` stays; `blocks` is added next to it (string OR list, like the providers).** Both
   Anthropic and OpenAI accept `content` as either a string or an array of parts; corvus mirrors
   that instead of replacing the field:

   ```cpp
   struct Message {
       std::string role;
       std::string content;               // text body (the common case)
       std::string name;
       std::string toolCallId;
       std::vector<ToolCall> toolCalls;
       std::vector<ContentBlock> blocks;  // NEW: multi-part body
       ProviderContent providerContent;   // NEW: opaque round-trip (decision 5)
   };
   ```

   - `blocks` empty → the body is `content` (today's behavior, byte for byte).
   - `blocks` non-empty → the body is `blocks`, in order, and `content` **must be empty**. A
     message with both is invalid; there is no "merge" rule to guess at (where would the text go,
     before or after the image?).
   - New members go **last**, so existing aggregate initialization (`Message{"user", "hi"}`) still
     compiles.
   - `std::string textOf(const Message&)` returns the readable text either way (`content`, or the
     text blocks joined with `\n`; images skipped). For logging, token estimates and user code
     that "just wants the text".

   Replacing `content` with blocks would be cleaner on paper but breaks every caller, every test
   and the loop for no capability gain.

2. **Block kinds now: `Text` and `Image`. One flat struct, free-function constructors.**

   ```cpp
   struct ContentBlock {
       enum class Kind { Text, Image };
       Kind kind = Kind::Text;
       std::string text;       // Kind::Text
       std::string data;       // Kind::Image: raw bytes (binary-safe), never base64
       std::string mediaType;  // Kind::Image: "image/jpeg" | "image/png" | "image/gif" | "image/webp"
   };
   ContentBlock textBlock(std::string text);
   ContentBlock imageBlock(std::string bytes, std::string mediaType);
   ```

   - Flat struct, not `std::variant`: same style as `ToolResult`, trivially serializable, no
     visitor boilerplate for users. The cost (an image block carries an empty `text`) is a few
     bytes.
   - `Document` (PDF) and `Audio` are later, additive enum values. The header comment tells users
     to `switch` with a `default:` so new kinds don't break their code.
   - The four media types are the set every target provider accepts; other types are rejected
     (decision 4) rather than sent and failed remotely.

3. **Image data is raw bytes + media type. No URLs in this PR.**
   - Bytes are what a camera or a game frame buffer hands you; base64 is wire encoding, so the
     client does it at serialization (inside `src/`, using no public dependency). Raw bytes are also
     25% smaller in memory.
   - URLs are left out on purpose: Ollama/llama.cpp (the local-first targets) take bytes only; a
     private or `localhost` URL can't be fetched by a cloud provider; and on Claude a URL that later
     serves different bytes invalidates every later thinking block. A `url` field can be added later
     without breaking anything if someone needs it.

4. **Validation happens before anything is stored.** `run(blocks)` / `runAsync(blocks)` validate the
   task up front and throw `std::invalid_argument` (memory untouched, no model call; for
   `runAsync` it surfaces at `future.get()`, like every other run error): empty block list; image with empty `data`; media type outside the four; a `Text` block is
   allowed to be empty (harmless). Clients re-check every outgoing message (defense in depth for
   hand-built memories and persisted sessions) and add their **provider's** size limits (Anthropic
   currently caps an image at about 5 MB and a request at 32 MB), so the error is clear and costs no
   network round-trip. corvus adds no byte cap of its own in this PR: task images come from the
   developer's own code, not from the model. Model-triggered images (tool results) are different and
   get a cap when they arrive (decision 7).

5. **`ProviderContent`: an opaque, per-message slot a client fills and reads back verbatim.**

   ```cpp
   struct ProviderContent {
       std::string format;  // issuer + wire format, e.g. "anthropic-messages"; empty = none
       std::string json;    // the provider's own representation of this turn, verbatim
       bool empty() const { return format.empty(); }
   };
   ```

   - `LLMResponse` gains the same field. The loop copies it onto the assistant message it stores
     (tool-call turns and final answers). Portable fields are still filled as today (`content` =
     visible text, `toolCalls`), so the loop, callbacks, `RunResult`, users and other providers see
     no difference.
   - **What `json` holds is the client's choice**: whatever unit its API sends back for this turn.
     Anthropic: the assistant `content` array. OpenAI/xAI Responses: the turn's output items in
     order. Gemini: the model `Content` (parts with their signatures). Any Chat-Completions-style
     API: the **whole assistant message object, unknown fields included** (`reasoning_content`,
     `reasoning_details`, `extra_content`, …). Keeping unknown fields is the point: it is exactly
     where generic OpenAI SDKs lose Gemini signatures and DeepSeek reasoning today.
   - When building a request, a client uses `json` in place of the portable fields iff `format` is
     its own id; otherwise it ignores the slot and renders the portable fields. Switching providers
     mid-session therefore drops the reasoning, which is what the providers do anyway.
   - The id names the **issuer and the wire format**, not just the format: opaque blobs only work
     with whoever produced them (xAI's encrypted reasoning means nothing to OpenAI even though both
     speak Responses; Claude signatures mean nothing to a third-party "Anthropic-compatible"
     endpoint). So `openai-responses` ≠ `xai-responses`, and a generic OpenAI-compatible client
     derives its id from its configured endpoint. Model binding inside one issuer stays the
     provider's job (Anthropic drops blocks a different model can't read).
   - **Authoritative for its format.** Code that changes a message's portable fields must clear its
     `providerContent`, or the provider receives the old version. Clearing is always safe: the
     message then renders as text + tool calls, which is the provider's documented recovery
     ("strip the thinking blocks, keep text and tool calls").
   - Honored on assistant messages only (the only place providers need it today). Never logged or
     sent to telemetry: it can hold reasoning summaries (same rule as memory spec §11).
   - Why opaque and not a typed `Reasoning` block kind: the rules (signatures, conversation binding,
     block order relative to `tool_use`, redacted/encrypted variants, compaction and server-tool
     blocks) are provider-specific and keep changing. A typed block would need a corvus release for
     every new provider block type and still couldn't promise the exact original order, because
     `toolCalls` lives in a separate vector. The opaque slot keeps the exact order, needs no corvus
     change when a provider adds a block type, and keeps all provider knowledge inside its client.

6. **One transcript rule for every corvus component that edits history** (sanitizer drops, view
   cuts, backstop truncation): **if message *i* is removed or changed, clear `providerContent` on
   every message after *i*.** Claude's check binds each thinking block to everything before it, so
   any edit invalidates all later blocks; clearing them turns a guaranteed 400 into a request that
   works without the old reasoning. Consequences, recorded in the memory spec by this PR:
   - A `lastN` / `maxTokens` cut drops messages from the front, so every retained message that
     existed at the cut loses its provider content; messages appended after the cut keep theirs
     (their prefix starts at the cut). Batched trimming already keeps the cut point still between
     jumps, so this costs reasoning once per jump, not every turn. Strict sliding (`slack(0)`)
     strips every turn: one more reason it is documented as cache-hostile.
   - The backstop changes only the outgoing request, so the rule applies to the request copy; the
     store keeps its provider content.
   - The loop's own observation cap is not an edit: it runs before the result is ever sent.

7. **Images in tool results: not now, and nothing here blocks them.** The follow-up is additive: a
   `blocks` field on `ToolResult` (new last member, so `{Status::Ok, "x"}` still compiles), the loop
   copies it onto the `role == "tool"` message, and a new loop guard caps image bytes per
   observation, because there the model decides when a tool runs (same reasoning as
   `maxObservationBytes`). Anthropic accepts images inside `tool_result`; OpenAI Chat Completions
   takes images in user messages only, so that client will need a documented workaround. Both are
   reasons to ship it together with a client that can test it, not blind.

8. **Agent entry points: two additive overloads.**

   ```cpp
   RunResult run(std::vector<ContentBlock> task, const AgentCallbacks& callbacks = {});
   std::future<RunResult> runAsync(std::vector<ContentBlock> task, CancelToken token = {},
                                   AgentCallbacks callbacks = {});
   ```

   The task becomes one `role == "user"` message with `blocks` set. String overloads are unchanged
   and do not route through blocks (no behavior change for text). `run("text")` stays unambiguous:
   a string literal converts to `std::string`, never to a block vector. Taking blocks rather than a
   whole `Message` keeps the user from setting a role, tool calls or provider content on a task.

9. **`MockLLM` gains `respond(LLMResponse)`**: queue any response, including one with
   `providerContent`, so tests can verify the loop stores it. Missing tool-call ids are filled the
   same way as `callTool` (unique, monotonic). No other mock change.

## Handoff to the client PRs (requirements, not code in this PR)

| Client | Must do |
|---|---|
| Anthropic | Format id `anthropic-messages`. Store the full assistant `content` array (assembled from stream deltas, `signature_delta` included) in `providerContent.json`; fill `text`/`toolCalls` as before. Send it back verbatim for matching messages. Images → `{"type":"image","source":{"type":"base64",…}}`. On the "block is bound to a different conversation" 400 (e.g. a persisted session reopened with a different system prompt or tool set), drop provider content from the **request** and retry once; log it. Consecutive-turn merging (cloud spec) still applies. |
| OpenAI | Prefer the **Responses API** over Chat Completions for the first-party client: it is the only OpenAI API that round-trips reasoning (`include: ["reasoning.encrypted_content"]`, `store: false`). Revisit the cloud spec's Chat Completions choice. User images → `input_image` data URLs. |
| OpenAI-compatible (generic) | A Chat Completions client with a configurable base URL covers most of the market: DeepSeek, Grok (legacy endpoint), Gemini's compat endpoint, OpenRouter, Mistral, Groq, Together, vLLM, llama.cpp server, LM Studio, Ollama `/v1`. Store the whole raw assistant message (unknown fields included) in `providerContent`. Proposed as its own branch. |
| Gemini (native) | Optional later: the generic client covers Gemini if it keeps `extra_content`; a native client is only needed for Gemini-only features. |
| Ollama / llama.cpp | Message `images` array (base64); `thinking` round-trips via `providerContent`. Details in the Phase 2 spec. |
| `SqliteMemory` | Persist `blocks` and `providerContent` inside the per-message JSON document (memory spec §10 already plans for this). Image bytes need an encoding in JSON (base64) or a side table: decide in its spec. |

## Changes

| File | Change |
|---|---|
| `include/corvus/types.h` | `ContentBlock`, `textBlock`, `imageBlock`, `ProviderContent`; `Message::blocks` + `Message::providerContent` (last members); inline `textOf`. Comments state decisions 1, 2, 5, 6. |
| `include/corvus/llm_client.h` | `LLMResponse::providerContent`; `complete()` comment: honor matching provider content, render `blocks`. |
| `include/corvus/agent.h` + `src/agent.cpp` | `run`/`runAsync` block overloads (decision 8); validation (decision 4); copy `providerContent` onto stored assistant messages. |
| `include/corvus/mock_llm.h` + `src/mock_llm.cpp` | `respond(LLMResponse)` (decision 9). |
| `docs/specs/2026-07-04-memory-design.md` | Revised in place (pre-code, per the spec-revision rule): decision 6 transcript rule in §5, §7, §9; revision-log entry. |
| `docs/specs/2026-07-15-cloud-clients-design.md` | Revised in place (pre-code): replace "no type changes" with the handoff table above; revision-log entry. |
| `docs/CODE_TOUR.md`, `docs/HISTORY.md`, `CLAUDE.md`, `README.md` | Entries for the above; architecture row for `Message`; branch-table row; README "images" line only once a client renders them (not in this PR). |

## Testing (offline, MockLLM)

- **Compatibility:** all existing tests pass unchanged; a default `Message` has empty `blocks` and
  empty `providerContent`; `Message{"user", "hi"}` still compiles.
- **Block task:** `run({imageBlock(bytes, "image/png"), textBlock("q")})` stores one user message
  with `blocks` in order, `content` empty; `runAsync` overload does the same.
- **Binary-safe:** image bytes containing `'\0'` and `0xFF` survive into memory unchanged.
- **Validation:** empty block list, empty image data, `image/bmp` → `std::invalid_argument`, memory
  untouched, model never called; the same task through `runAsync` throws at `future.get()`.
- **Provider content:** `respond()` with `providerContent` on a tool-call turn and on a final turn →
  both stored assistant messages carry it verbatim; a response without it stores an empty slot.
- **`textOf`:** content-only message; blocks-only (texts joined by `\n`, images skipped); empty.
- **String path unchanged:** `run("text")` stores `content`, no blocks.
