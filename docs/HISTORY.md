# corvus history

*How the codebase got to where it is, era by era: the goal, what changed, the key decisions and
their reasons, and the commits. Run `git show <hash>` on any hash to see the actual change. For
what the code looks like **now**, read [CODE_TOUR.md](CODE_TOUR.md).*

**Test-suite growth at a glance**

| Point in time | Test cases | Assertions |
|---|---|---|
| Phase 0 scaffold (`d8905d9`) | 12 | 35 |
| After hardening (`25a4559`) | 23 | 76 |
| After PR #1, HTTP transport (`1882816`) | 36 | 124 |
| After PR #2, builder/mock fixes (`7b771d5`) | 41 | 135 |

---

## Era 1 — Origins: from "Jarvis assistant" to "framework first" (June 29 – July 3, 2026)

**Goal.** Decide what to build. The starting idea (the long-form `ai-agent orchestration
architecture.html` in the repo root) was a personal "Jarvis" assistant. The key reframe: C++ has no
LangChain equivalent, so build the **library** first and keep Jarvis as a later demo built on it.

**Key decisions and why**
- **Framework first, assistant later.** A reusable library is a bigger contribution than one app,
  and the app becomes the best demo of the library.
- **Lead with capability, not imitation.** The pitch is "runs where Python can't, speaks MCP", not
  "LangChain in C++".
- **Three differentiators** (MCP-native, native tool-calling + GBNF, async + cancellation) chosen
  because each answers a concrete need of the target domains (ROS2, games, edge, HFT).
- **Working name `corvus`**; "Jarvis" reserved for the demo.
- **Tool access control is a Phase 4 concern**, kept out of the registry (decision 8).

**Commits**
- `9ae6c9e` docs: framework-first strategy, design & roadmap
  ([design spec](specs/2026-06-29-jarvis-cpp-design.md))
- `50717ce`, `8f513cf`, `a14cf3a`, `6aaea50`: CLAUDE.md project guide, consolidated open decisions,
  the RBAC decision, architecture refinements

---

## Era 2 — Phase 0: foundations (June 29 – July 1, 2026)

**Goal.** A working, dependency-free core: the agent loop, tools, memory, a fake model for tests,
and CI. Real backends are deliberately out of scope.

**What landed** (`0c32cac`, 32 files)
- Public headers for every core unit: `Tool` + `makeTool`, `Schema`, `ToolRegistry`, `Memory` +
  `InMemoryMemory`, `LLMClient`, `Strategy`, `Agent` (`run` + `runAsync` + `CancelToken`),
  `AgentBuilder`, `MockLLM`, and the `corvus.h` umbrella.
- A working ToolCalling loop with the `maxIterations` guard and cooperative cancellation.
- Backend factories (`anthropic`/`openai`/`ollama`) as stubs that throw.
- CMake target `corvus::corvus`, the doctest suite, the offline `mock_quickstart` example.
- CI: Linux/macOS/Windows build + test, plus an ASan/UBSan job.
- `.clang-format`, `.clang-tidy`, MIT license, README, CONTRIBUTING.

**Follow-up fix** (`d8905d9`): builds under CMake 4 + MSVC. doctest is fetched sources-only because
its own CMake declares a minimum version CMake 4 rejects, and MSVC's stricter transitive includes
needed explicit `<stdexcept>`. Added the Phase 0 explainer (now archived at
[history/phase-0-explained.md](history/phase-0-explained.md)).

**Key decisions and why**
- **Native tool calling as the default shape** (`LLMResponse` = text OR tool calls). Parsing
  "Action:" out of prose is fragile; ReAct becomes a fallback.
- **MockLLM from day one**, so every behavior is testable offline and reproducibly.
- **No dependencies in Phase 0.** YAGNI: nothing needed JSON or HTTP yet.

**Housekeeping in this window:** `3700fd0`, `3b64ffa`, `93c5e31` (graphify knowledge-graph tooling
set up, then its generated output and vendored skills untracked), `fedf96a` (README badges),
`5078339` (HTML design docs marked as documentation for GitHub's language stats).

---

## Era 3 — Phase 0 hardening (July 6–7, 2026)

**Goal.** Before anyone adopted the library, fix the public API promises Phase 1 couldn't keep.
Changing a public header after adoption breaks users; changing it before is free.
([hardening spec](specs/2026-07-06-phase0-hardening-design.md), `4da5cba`)

**What changed, step by step**

1. **`types.h` created** (`25a4559`): the shared value types moved into one leaf header, which also
   removed a circular include.
2. **A1: the transcript round-trips provider formats.** `Message` gained `toolCalls` (assistant
   turns) and `toolCallId` (tool turns); `ToolCall` gained `id`. The loop now always records the
   assistant turn *with* its tool calls, even when its text is empty. *Why:* Anthropic/OpenAI
   reject tool results whose request isn't in the history, so Phase 0 memory could not have been
   replayed to a real API.
3. **A2: tool contract v2.** `execute(args)` → `std::string` became `execute(args, ToolContext)` →
   `ToolResult`. *Why:* there was no way to pass a deadline or cancel signal into a tool (C++ can't
   kill threads), and `"ERROR: …"` strings couldn't express retryable vs fatal. Both needed the
   same signature change, so it was done once. `makeTool` kept a simple string form.
4. **A3: `Agent` became a safe handle.** State moved behind a `shared_ptr` that the `runAsync`
   future owns, so destroying the `Agent` mid-run no longer crashes; overlapping runs throw
   `logic_error` via `RunningGuard`.
5. **B4–B7: behavior fixes.** An early stop returns the last assistant text instead of only a
   sentinel; unimplemented strategies are rejected loudly instead of silently running ToolCalling;
   `maxIterations < 1` is rejected; the schema escaper handles every control character.
6. **C1: no silent tool shadowing** (`2ca1970`). `registerTool` throws on duplicate names unless
   `OverwritePolicy::Replace`. *Why:* groundwork for Phase 3, where MCP servers register tools
   whose names we don't control.
7. **D1: good citizen as a dependency** (`3bcd4ce`). Tests default on only for top-level builds;
   install rules + `corvusConfig.cmake` make `find_package(corvus)` work.
8. **D2: ThreadSanitizer CI job** (`39e9c10`), given real work by the new async/lifetime tests.

**Breaking changes:** the `Tool::execute` signature, the `Message` fields, `registerTool` throwing on
duplicates. All happened before the first public push, so no user was broken.

**Docs sync:** `f05e4d4`, `33ac0de`.

---

## Era 4 — Memory design (July 14, 2026)

**Goal.** Decide how conversation memory stays bounded, before Phase 1 hits real context limits.
([memory spec](specs/2026-07-04-memory-design.md), `96a37ca`, `8216f0a`)

**Key decisions and why**
- **Composable, opt-in policies behind the unchanged `Memory` seam.** Unbounded stays the default,
  because silently dropping history surprises users.
- **Phasing:** `lastN` (P1, a growth cap, *not* a fit guarantee) → `maxTokens` / `autoWindow` (P2,
  real fit, pluggable token counter) → `SummarizingMemory` (P3+, the only memory allowed to call an
  LLM) → `FactStore` (post-1.0, a separate retrieval interface).
- **Always-on overflow backstop** from Phase 1: on a provider "context too long" error, truncate the
  oversized message → trim harder → retry → fail with a clean error. Proactive policies reduce
  overflow; only a reactive backstop can eliminate it.
- **Trim rules:** keep the system message, keep the in-flight exchange, and never split a tool
  exchange.

---

## Era 5 — Phase 1 planning and the PR workflow (July 14–15, 2026)

**Goal.** Move from direct commits to reviewed PRs, and plan the cloud-client subsystem.

- `f35475d`: repo published at <https://github.com/Ambar-Gupta22/corvus>. Rules adopted: `main`
  always green; one branch per deliverable; squash merge; the Phase 1 branch table (11 branches,
  in dependency order) recorded in CLAUDE.md.
- `a926ae9`: [cloud clients design spec](specs/2026-07-15-cloud-clients-design.md) covering
  transport contract, error/usage contract, both clients, and retry policy.
- `8bb15ef`: [implementation plan](plans/2026-07-15-cloud-clients-plan.md), split into 5 PRs.

---

## Era 6 — PR #1: the HTTP transport seam (July 15, 2026)

**Commit:** `1882816` ([PR #1](https://github.com/Ambar-Gupta22/corvus/pull/1)).
**Plain-language explainer:** [history/pr1-http-transport-explained.md](history/pr1-http-transport-explained.md).

**The problem.** Cloud clients must do real HTTPS in production, but tests must never touch the
network.

**The decision: cut at raw HTTP bytes.** HTTP semantics are stable while provider formats churn, so
the contract sits on stable ground and everything provider-specific stays above it. Rejected: a
shared "provider event" layer (Anthropic and OpenAI stream differently, so it would leak) and a
localhost test server (flaky CI).

**Step by step, file by file** (10 files, +659 lines)

1. `include/corvus/http_transport.h` (new): `HttpRequest`, `HttpResponse` (`status == 0` = network
   failure), `ChunkCallback` (return false = abort), and `HttpTransport::post`, which is blocking,
   never throws, and cancellable. Standard types only.
2. `src/httplib_transport.cpp` (new): the cpp-httplib implementation, the only file that sees
   httplib.
3. `include/corvus/mock_http_transport.h` (new): the scripted double, with request recording and a
   per-chunk hook.
4. `tests/test_transport_contract.cpp` (new): 13 cases pinning mock/real parity; real-transport
   cases fail before connecting.
5. `CMakeLists.txt`: first dependencies (cpp-httplib v0.18.3, nlohmann/json v3.11.3), fetched
   sources-only and linked `PRIVATE`; optional TLS via OpenSSL; Windows socket libraries; the CMake
   minimum raised from 3.16 to 3.18.
6. `cmake/corvusConfig.cmake.in`: re-finds OpenSSL for static consumers.
7. `tests/CMakeLists.txt`, `README.md`, `CONTRIBUTING.md`, `CLAUDE.md`: wiring and doc updates.

**What the security-focused review caught, and the fixes**
1. **Mock drifted from the real transport** (the worst finding): streamed error bodies and
   plain-body + `onChunk` behaved differently. The mock was made status-aware and parity tests were
   added. This mattered because four future PRs test against this mock.
2. **`post()` could throw** `bad_alloc` on a huge body. Fixed with the 64 MB cap.
3. **Cancel didn't work mid-request** on the non-streamed path. Fixed: all bytes now go through the
   receiver, which checks the token on every buffer.
4. **CMake minimum was wrong** (3.16 declared, 3.18 required).
5. **Header injection:** CR/LF in header values is now rejected.
6. **URL userinfo attack:** `host@evil` authorities are now rejected.

**What it unlocks:** PR 2 (`AnthropicClient`), PR 3 (`OpenAIClient`), PR 4 (retries), and PR 5
(usage/cost), all tested through `MockHttpTransport`.

`7c74c75`: the PR 1 explainer, plus a README overhaul.

---

## Era 7 — PR #2: builder and mock fixes (September 29, 2026)

**Commit:** `7b771d5` ([PR #2](https://github.com/Ambar-Gupta22/corvus/pull/2)). Found while mapping
the codebase for these onboarding docs.

1. **`AgentBuilder::build()` twice** used to throw, because the first build stored its default
   registry in the builder and the second re-registered the same tools. Defaults are now locals,
   so each build gives an independent agent. Re-registering the *identical* tool object into a
   shared registry is a no-op, and a different tool with the same name still throws.
2. **`MockLLM` ids** now come from a monotonic counter, so they no longer repeat after
   consume/re-enqueue.
3. **The strategy error message** no longer promises ReAct "in Phase 1".
4. **New test** keeps the `CORVUS_VERSION_*` macros equal to the CMake project version.

Behavior change: only item 1, and only where the old behavior threw. No signatures changed.
5 new tests; 4 of them were confirmed to fail on the old code.

---

## Era 8 — Onboarding docs (September 29, 2026)

This guide: [docs index](README.md), [ARCHITECTURE.md](ARCHITECTURE.md),
[CODE_TOUR.md](CODE_TOUR.md), this file, and comment-only additions to the public headers. The two
earlier explainers moved to [history/](history/) as dated snapshots.
([spec](specs/2026-09-29-onboarding-docs-design.md))

---

## Era 9 — Typed tools (October 6, 2026)

**Commit:** `b02aaf9` ([PR #5](https://github.com/Ambar-Gupta22/corvus/pull/5)). ([spec](specs/2026-10-06-typed-tools-design.md))

Writing a C++ tool used to mean hand-parsing a raw JSON string while keeping a separate `schema()`
chain in sync with that parsing. Now a tool's args are a struct:
`typedTool<T>(name, desc).field("x", &T::x, "desc")...run(fn)`. Each `field()` call produces both
the schema entry and the parsing, so the two cannot drift. Bad args reach the model as a retryable
`ERROR: invalid arguments: <why>`.

Underneath sits `corvus::Args`, a move-only view over the parsed args. It is the first public use
of nlohmann/json, kept behind a pimpl so no third-party header enters `include/corvus/`.
`feat/arg-validation` is expected to reuse it.

Additive only: no existing signature changed. The quickstart, README and CONTRIBUTING now lead with
the typed form. 16 new tests (57 cases total).

---

## Era 10 — Memory design v2 (October 8, 2026)

**Commit:** `200f2e3` ([PR #6](https://github.com/Ambar-Gupta22/corvus/pull/6)). Docs only.

**Goal.** Before any memory code is written, check the v1 memory design against what production
agents actually hit. ([memory spec, revised in place](specs/2026-07-04-memory-design.md#revision-log))

**Key decisions and why**
- **System prompt is agent config** (`withSystemPrompt`), not a memory message. `clear()` can't
  wipe it, policies don't special-case it, and saved sessions never carry a stale one.
- **Atomic exchange commits.** Once real clients can throw, appending the user task before the
  call (as the loop does today) would leave half-written exchanges, which `SqliteMemory` would
  then save forever. The loop now buffers each exchange and commits it with one `appendAll`.
  Lands in `feat/anthropic-client`, the PR where `complete()` starts throwing.
- **Store vs view.** The store keeps; a pure view policy decides what's sent. The backstop shapes
  the outgoing request and never edits the store.
- **Batched, cache-friendly trimming.** A one-message sliding window changes the request prefix
  every call and defeats provider prompt caching. Policies cut in jumps (high/low watermarks),
  and the Anthropic client places `cache_control` breakpoints. `Usage` gains cache token fields.
- **Production persistence.** `SqliteMemory` gets sessions, a versioned schema, JSON rows, and
  load-time repair: each of these is a breaking schema change if added later.
- **Observable trims** (`onContextTrim`, `RunResult` counters), a transcript sanitizer, and a
  backstop that learns a size cap and ends in the typed `ContextOverflow` error (matching the
  cloud error contract).

---

## Era 11 — Transport and supply-chain hardening (November 19, 2026)

**Commits:** `f9eab3b` ([PR #7](https://github.com/Ambar-Gupta22/corvus/pull/7)), macOS follow-up
`b700d3e` ([PR #9](https://github.com/Ambar-Gupta22/corvus/pull/9)), and the first Dependabot bump
`74653fd` ([PR #8](https://github.com/Ambar-Gupta22/corvus/pull/8): `actions/checkout` v4.4.0 →
v7.0.1).

**Goal.** A security review before the first real client found gaps that would turn into real
vulnerabilities once model-influenced values and API keys reach the transport. Close the cheap,
independent ones now, before any client code builds on them.

**What changed and why**
1. **cpp-httplib v0.18.3 → v0.65.0.** v0.18.3 was inside the affected range of several published
   GitHub advisories, including client-side ones: a crash on a malformed `Content-Length` from a
   hostile server (CVE-2026-31870) and CRLF header injection (CVE-2026-21428). Every advisory
   published so far is fixed by v0.51.0. TLS verification and no-redirect defaults were re-checked
   in the new source.
2. **Pinned by SHA-256, not git tag** (cpp-httplib, nlohmann/json, doctest). A tag can be moved to
   different code; an archive hash can't.
3. **Stricter input guards.** Control bytes and spaces are rejected anywhere in the URL, not just
   the authority: httplib's path encoder stops at the first NUL. Header names must be RFC 9110
   tokens, and header values may contain no control byte but HTAB (was CR/LF only).
4. **Errors no longer leak or inject.** `invalid url:` errors redact userinfo and query, and escape
   control bytes. Header errors never echo the value, which is often a secret.
5. **Validation before pre-flight cancel**, so malformed input is always reported as malformed.
6. **CI least privilege:** `permissions: contents: read`, actions pinned by commit SHA, and
   Dependabot to keep the pins current.
7. **`SECURITY.md`**, moved up from Phase 5: private reporting via GitHub advisories, response
   targets, scope.

**Follow-up (`fix/macos-tls-frameworks`).** On macOS with TLS, v0.65 loads root CAs from the
Keychain by default, which needs the `CFNetwork`/`CoreFoundation`/`Security` frameworks. The PR's
macOS CI job had been cancelled rather than run, so the missing link flags surfaced only on
`main`. Lesson: don't merge with a matrix job cancelled; re-run it.

6 new tests (63 cases total). Deferred on purpose: loop caps and a tool-call veto (public API, own
PR `feat/loop-guards`), and cleartext-auth refusal, total deadline and streaming caps (they land
with the first client, where keys and streaming arrive).

---

## Era 12 — Loop guards (November 21–23, 2026)

**Commit:** `337db79` ([PR #10](https://github.com/Ambar-Gupta22/corvus/pull/10)).
([spec](specs/2026-11-21-loop-guards-design.md))

**Goal.** Before the first real client, keep the loop bounded and controllable whatever the model
sends back. `maxIterations` bounded turns but not calls: one response could request thousands of
tool calls, one tool result could be 50 MB, and nothing could stop a call before it ran.

**Key decisions and why**
- **Limits on by default** (`AgentLimits`): 16 calls per model response, 64 per run, 64 KiB per
  observation. Users raise them; nobody has to remember to set them.
- **Every requested call gets exactly one paired result.** Skipped, denied and unknown calls get an
  `ERROR: …` observation instead of being dropped, because providers reject an unanswered call.
- **Tool gate on the builder, not in per-run callbacks**, so it can't be forgotten on one run. It
  fails closed (a throwing gate denies, and its exception text never reaches the model), and a
  cancel-aware form lets a gate that waits on a human stop when the run is cancelled.
- **Head + tail truncation, UTF-8 safe**, because errors and conclusions sit at the end of tool
  output, and invalid UTF-8 would break the clients' JSON serialization.
- **No new `ToolResult` status;** `RunResult` gains four counters instead. The original 5-argument
  `Agent` constructor is kept, so nothing breaks.
- The Phase 4 `ToolPolicy` is to be built **on** the gate, keeping one denial path in the loop.

18 new tests (81 cases total). `MockLLM` gained `callTools(...)` to script one turn with several
calls.

---

## Era 13 — Message content (December 5–8, 2026)

**Commit:** `3688201` ([PR #11](https://github.com/Ambar-Gupta22/corvus/pull/11)).
([spec](specs/2026-12-05-message-content-design.md))

**Goal.** `Message.content` was one string. Two needs arrive with the first real client: sending
an image with a question (a camera frame, a game screenshot), and sending each assistant turn back
**exactly** as the provider produced it. Current Claude models think on every request and sign
their thinking; the signature is bound to the conversation before it and must come back
unchanged. A survey showed every major provider has its own version of this (Gemini thought
signatures, OpenAI and xAI encrypted reasoning, DeepSeek `reasoning_content`, OpenRouter
`reasoning_details`, Ollama `thinking`), several of which fail with a 400 when it's dropped.

**Key decisions and why**
- **Two mechanisms for two owners.** `Message::blocks` (text + image parts) is portable and written
  by the developer. `Message::providerContent` (`{format, json}`) is opaque and written by a
  client: the provider's own representation of the turn, unknown fields included, sent back
  verbatim only by the client whose id is in `format`. The portable `content`/`toolCalls` are
  still filled, so the loop, users and other providers see no difference.
- **`content` stays;** `blocks` sits next to it (string *or* list, like the providers). New members
  go last, so existing code and `Message{"user", "hi"}` keep compiling.
- **Raw image bytes, no URLs:** local models take bytes only, and a URL whose bytes change breaks
  Claude's signatures. Base64 is done by each client at serialization.
- **Validate before storing:** `run(blocks)` throws `std::invalid_argument` on an empty list, an
  image without data or an unsupported media type, with memory untouched.
- **Format ids name the issuer** (`openai-responses` ≠ `xai-responses`): sealed reasoning only
  works with whoever produced it.
- **One transcript rule** for every component that edits history: removing or changing message *i*
  clears `providerContent` on every later message (memory spec revised to v2.1).
- Images in tool results are deferred to a client that can test them.

10 new tests (91 cases total). `MockLLM` gained `respond(LLMResponse)` to queue any response.

---

## Era 14 — Client contract (December 8–9, 2026)

**Commit:** `0557466` ([PR #12](https://github.com/Ambar-Gupta22/corvus/pull/12)).
([spec](specs/2026-12-08-client-contract-design.md))

**Goal.** Checking the message-content work against the cloud-clients spec found gaps that every
real client would hit: the model call never saw the `CancelToken`, the loop couldn't tell *why*
the model stopped (a cut-off answer looked complete and a half-written tool call would run), any
string was accepted as a tool name (then every request failed with a 400), and tools still ran
after a cancel. They change public headers, so they land while `MockLLM` is the only client.

**Key decisions and why**
- **`complete(const LLMRequest&)`** instead of three arguments, carrying the run's token. A struct
  grows without breaking every client again. **Breaking change** for anyone who implemented
  `LLMClient` (pre-1.0; one signature).
- **`StopReason` on `LLMResponse`** (`Complete`/`MaxTokens`/`Refusal`/`Filtered`; unknown →
  `Complete`). A non-`Complete` stop runs **none** of that response's tools (the safe default for
  a robot) and ends the run; a text-only partial answer is kept so "continue" works.
- **`RunResult::end`** (`RunEnd`) says why a run ended; `completed` stays and equals
  `end == Answered`.
- **Cancel checked at two more points:** right after the model returns (the late response is
  dropped) and before each tool (later calls skipped with `ERROR: skipped: run cancelled`, still
  paired). A running tool is never interrupted.
- **Tool names checked at registration** against `^[A-Za-z_][A-Za-z0-9_-]{0,63}$`, the set every
  target provider accepts.
- **Client plan revised:** OpenAI moves to the Responses API (the only OpenAI API that sends
  reasoning back); a new `OpenAICompatibleClient` covers every Chat-Completions clone and maps
  tool-call ids a provider would reject.

11 new tests (102 cases total).

---

## Era 15 — Exchange commits (December 14–16, 2026)

**Commit:** `3bb5b7c` ([PR #13](https://github.com/Ambar-Gupta22/corvus/pull/13)).
([spec](specs/2026-12-14-exchange-commits-design.md))

**Goal.** The first real client can fail: the network drops, a key is wrong, a limit is hit. The
loop saved each message as soon as it existed, which was safe only because `MockLLM` never fails.
A failed first call left an unanswered question (a retry stored it twice), and a hand-written tool
that threw left a tool call with no result, which providers reject on every later request. This
branch was split out of `feat/anthropic-client` so loop behaviour and wire format are reviewed
separately.

**Key decisions and why**
- **Whole exchanges, one commit.** The loop collects the task (first exchange only), the model's
  reply and every tool result in a local `pending` list and commits it with one new
  `Memory::appendAll`. Leaving the function any other way drops the list, so no cleanup code is
  needed. `InMemoryMemory` overrides `appendAll` under one lock, copying first, so neither another
  thread nor an out-of-memory error can expose half a batch. The default implementation loops
  `append`, so existing `Memory` subclasses keep compiling.
- **Cancel during tools still commits.** Those tools may have acted on the world (sent an email);
  a model that forgot that could do it again.
- **Typed `LLMError`** (`Auth`, `RateLimit`, `Quota`, `Network`, `Server`, `ContextOverflow`,
  `InvalidRequest`, `Cancelled`, plus HTTP status, provider code and request id). `Quota` is
  separate from `RateLimit` because some providers send both as 429 and only one is worth
  retrying. The loop turns `Cancelled` into `RunEnd::Cancelled`; every other kind reaches the
  caller.
- **`Usage` on `LLMResponse`:** the provider's own token counts, including cache reads and writes.
  corvus never counts tokens; nothing reads it until `feat/usage-cost`.
- **`withSystemPrompt`:** agent configuration, sent first in every request and never stored in
  memory, so `clear()` and trimming can't remove it.
- **`MockLLM::fail` and `requests()`**, so tests can fail any chosen call and see what was sent.

**Behaviour changes**
- A task with no reply is no longer stored (three checks in `test_client_contract.cpp` changed
  from 1 to 0). An app that shows chat history from `Memory` must keep an unanswered question
  itself.
- A `Tool` subclass that throws no longer ends the run: the loop gives the model
  `ERROR: <what()>`, as `makeTool` already did for lambdas.

30 new tests (132 cases total).

---

## Era 16 — Loop safety fixes (December 30, 2026)

**Commit:** `402a93f` ([PR #14](https://github.com/Ambar-Gupta22/corvus/pull/14)).

**Goal.** A code review before the first real client found problems in code that is already merged.
This is the first of three fix branches; the transport and the build follow.

**What was wrong, and the fix**
- **A tool could run after a cancel.** The loop checked for cancel before asking the tool gate, but
  not after. An operator could press stop while an "allow this move?" dialog was open, and the robot
  moved if the dialog then said yes. The loop now checks again after the gate.
- **A refusal could block the whole conversation.** The refused question and partial answer were
  stored and sent again with every later request. Now only a cut-off (`MaxTokens`) answer is stored,
  so "continue" still works; a refused or filtered exchange is dropped. This reverses part of
  decision 3 in the [client contract](specs/2026-12-08-client-contract-design.md), following
  Anthropic's advice to discard partial output after a refusal.
- **A failed `build()` left tools in a shared registry**, so another agent could offer them. The new
  `ToolRegistry::registerTools` adds all tools or none.
- **`runAsync` with its result ignored blocked the caller**, because a `std::async` future waits in
  its destructor. It is now `[[nodiscard]]`, and the wait is documented. Running on our own threads
  would remove it, but a thread still running at program exit is a worse problem.
- **The README said a failed run can always be repeated.** That holds only if the first model call
  failed. Later, finished tools have already acted, so the advice is now to ask the model to
  continue.
- **`MockHttpTransport` lost the error text** of a scripted network failure.

6 new tests (138 cases total).

---

## Era 17 — Transport fixes (December 30, 2026)

**Commit:** `7fb5d50` ([PR #15](https://github.com/Ambar-Gupta22/corvus/pull/15)).

**Goal.** The second of the three fix branches: problems in the network layer that a mock can't show.

**What was wrong, and the fix**
- **A server hanging up mid-upload killed the process** on Linux and macOS. Writing to a closed
  connection raises the `SIGPIPE` signal, whose default action is to end the program. The transport
  now blocks it during a request (Linux) or turns it off on the socket (macOS), and leaves the
  caller's signal setup as it was.
- **Most requests could wait a full second.** For bodies over 1 KB, cpp-httplib asks the server for
  permission to send, and waits a second if the server ignores the question. The limit is now 1 MB.
  Turning it off was the first plan, but a test showed that an early "413 too large" was then lost.
- **Our copy of cpp-httplib could be mixed up with the application's.** It now has its own namespace,
  and CI checks the built library for leftovers.

These tests need a real connection, so the suite now has a small server on `127.0.0.1`. The clients
themselves are still tested with mocks. HTTPS uses the same `SIGPIPE` guard but has no test yet.

4 new tests (142 cases total), and one more on Linux and macOS.

---

## Era 18 — Build and packaging fixes (December 30, 2026)

**Commit:** `90f4ed5` ([PR #17](https://github.com/Ambar-Gupta22/corvus/pull/17)).

**Goal.** The last of the three fix branches: problems that appear only when another project uses
corvus.

**What was wrong, and the fix**
- **corvus could compile against the application's libraries.** FetchContent names are global and the
  first declaration wins, so an application that fetched its own `nlohmann_json` handed corvus that
  copy. Our names now carry a `corvus_` prefix.
- **corvus set the application's build type** to Release if it had none. Now only for its own builds.
- **A static corvus wasn't built to go into a shared library**, which ROS2 components and engine
  plugins are. It is now compiled as position-independent code.
- **`BUILD_SHARED_LIBS=ON` on Windows** made a DLL that nothing could link to. Its symbols are now
  exported.
- **OpenSSL 1.1 broke the build**, because cpp-httplib needs 3.0. An older version now counts as not
  found: corvus builds without HTTPS and says so.
- Two files of the maintainer's own tooling (`install.ps1`, `skills-lock.json`) left the repository.

CI now builds [`tests/consumer`](../tests/consumer/CMakeLists.txt), a separate project that uses
corvus from source and installed.

---

## What's next

The remaining Phase 1 branches (Anthropic and OpenAI clients, retries, per-tool timeout, SQLite
memory, trimming + backstop, arg validation, Calculator, `ToolGuard` + HttpRequest, usage/cost) are
tracked in the branch table in [CLAUDE.md](../CLAUDE.md#phase-1-branch-plan-dependency-order). When
one merges, add an era here.
