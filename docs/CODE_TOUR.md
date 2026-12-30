# corvus code tour

*A guided walk through every file in the repository: what it does, what each type and function
does, **why** it is written that way, what must never break, and which test would catch it. Read
[ARCHITECTURE.md](ARCHITECTURE.md) first for the big picture. Line links point at `main` as of the
last update to this file; if a link is off by a few lines, the symbol name is authoritative.*

---

## Part 0 — How to read this

**Reading order: bottom of the include graph, upward.** Each part only uses things introduced in
earlier parts, so you never meet a type before it's explained.

```mermaid
flowchart BT
    types["types.h"]
    strategy["strategy.h"]
    tool["tool.h"] --> types
    schema["schema.h"]
    args["args.h"]
    typed["typed_tool.h"] --> tool
    typed --> schema
    typed --> args
    registry["tool_registry.h"] --> tool
    memory["memory.h"] --> types
    llm["llm_client.h"] --> types
    mock["mock_llm.h"] --> llm
    http["http_transport.h"] --> types
    mockhttp["mock_http_transport.h"] --> http
    agent["agent.h"] --> llm
    agent --> memory
    agent --> registry
    agent --> strategy
    builder["agent_builder.h"] --> agent
    umbrella["corvus.h"] --> builder
    umbrella --> mock
    umbrella --> schema
    umbrella --> typed
```

**Every file entry follows the same template:**

- **Role:** what the file owns, and what it deliberately does *not* own.
- **Walkthrough:** a table of each type/function, with *what* it does and *why* it's that way.
- **Invariants:** rules that must hold, and what enforces each.
- **Sharp edges:** behavior that could surprise you, tagged *intended*, *known gap → PR*, or *fixed*.
- **Tests that pin it:** the `TEST_CASE`s that fail if the invariants break.
- **If you change this file:** what else has to change with it.

**Glossary**

| Term | Meaning |
|---|---|
| Turn | One `Message` in the conversation (user, assistant, or tool). |
| Iteration | One pass of the agent loop: one model call plus the tools it asked for. |
| Observation | The text a tool's result becomes when shown to the model. |
| Tool spec | A tool's name, description, and JSON Schema, as handed to the model. |
| Seam | An interface where a real implementation can be swapped for a fake. |
| Test double | The fake used at a seam (`MockLLM`, `MockHttpTransport`). |
| Handle | A cheap object that points at shared state (`Agent` is one). |

---

## Part 1 — Vocabulary

### `include/corvus/types.h` · 149 lines · since hardening (July 2026), content blocks since `feat/message-content`

**Role.** The shared value types that nearly every other header needs. It sits at the bottom of the
include graph on purpose: before it existed, `ToolCall` lived in `llm_client.h`, which included
`memory.h`, which needed `Message`, and the headers began including each other in a cycle. Moving
all plain data into one leaf header broke that cycle. This file has **no behavior** beyond trivial
helpers.

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`ToolCall`](../include/corvus/types.h#L17) | `{id, name, arguments}`: one tool the model asked to run. | `id` is assigned by the provider and **must be echoed back** with the result. `arguments` stays a raw JSON *string* here; the loop never parses it. A tool that wants typed values parses it with `Args` (Part 2; typed tools do this for you). Loop-level validation for every tool arrives with `feat/arg-validation`. |
| [`ContentBlock`](../include/corvus/types.h#L26) | One part of a multi-part body: `kind` (`Text` / `Image`), `text`, `data` (raw image bytes), `mediaType`. Built with [`textBlock`](../include/corvus/types.h#L35) / [`imageBlock`](../include/corvus/types.h#L42). | A camera frame plus a question is one message made of parts. A flat struct, not a `std::variant`: same style as `ToolResult`, no visitor code for users. Bytes stay raw (base64 is wire encoding, done by the client); no URLs (local models take bytes only). More kinds may come, so `switch` with a `default:`. |
| [`ProviderContent`](../include/corvus/types.h#L65) | `{format, json}` + `empty()`. An opaque copy of an assistant turn exactly as one provider sent it. | Providers require their sealed reasoning back unchanged (Claude's signed thinking blocks, Gemini thought signatures, OpenAI/xAI encrypted reasoning, DeepSeek `reasoning_content`), each in a different shape. Only the client whose id is in `format` reads `json`; everything else just carries it. Rules: changing a message's portable fields means clearing it; removing or changing message *i* clears it on every later message; never logged. See the [message-content spec](specs/2026-12-05-message-content-design.md). |
| [`Message`](../include/corvus/types.h#L79) | One conversation turn: `role`, `content`, plus `name`/`toolCallId` (tool turns), `toolCalls` (assistant turns), `blocks` (multi-part body) and `providerContent` (assistant turns). | Carries enough to rebuild the exact wire format providers expect. They require (a) the assistant turn that *requested* tools to stay in history with its calls, (b) each tool result to name the request it answers, and (c) sealed reasoning sent back verbatim. The body is `content` **or** `blocks`, never both. New members go last, so `Message{"user", "hi"}` still compiles. |
| [`textOf`](../include/corvus/types.h#L91) | `content`, or the text blocks joined with `\n` (images skipped). | One way to get "just the text" for logs and token estimates, whichever body form a message uses. |
| [`CancelToken`](../include/corvus/types.h#L112) | `cancel()` / `cancelled()` over a `shared_ptr<atomic<bool>>`. | **Copies share one flag.** You keep one copy, hand another to `runAsync`, and calling `cancel()` on yours is seen by the worker thread. The atomic makes cross-thread reads/writes safe without a lock. It's *cooperative*: the token only signals, and code must check it. |
| [`ToolContext`](../include/corvus/types.h#L125) | `{cancel, deadline}` + [`expired()`](../include/corvus/types.h#L129). | Handed to every tool call. A default-constructed `time_point` (zero) means "no deadline", so `expired()` returns false. Exists because **C++ cannot force-stop a thread**: the only way to bound a tool is for the tool to poll these. |
| [`ToolResult`](../include/corvus/types.h#L138) | `Status {Ok, RetryableError, FatalError, Timeout, Cancelled}` + `content`; factories `ok`, `retryable`, `fatal`. | Two audiences: the **loop** branches on `status` (retry vs give up), and the **model** only ever sees `content` rendered as text. Before this, tools returned `"ERROR: ..."` strings, and a tool whose normal output began with "ERROR:" was misread. |

**Example: the four turns of one tool round-trip, as stored in memory**

| # | role | content | toolCalls | name | toolCallId |
|---|---|---|---|---|---|
| 1 | user | "What is 2 + 2?" | — | — | — |
| 2 | assistant | "" | `[{id:"mock-call-0", name:"calculator", arguments:"{\"expression\":\"2 + 2\"}"}]` | — | — |
| 3 | tool | "4" | — | calculator | mock-call-0 |
| 4 | assistant | "2 + 2 = 4" | — | — | — |

**Invariants**
- Header includes only the standard library (enforced by review).
- `CancelToken` copies always share state (the member initializer allocates the flag once, and copying copies the `shared_ptr`).

**Sharp edges**
- `Timeout` and `Cancelled` have no factory function yet; build them as `ToolResult{ToolResult::Status::Timeout, "..."}`. *Known gap → `feat/per-tool-timeout`.*
- A `CancelToken` can't be reset. Once cancelled, it stays cancelled; use a fresh token per run. *Intended.*

**Tests that pin it:** "memory records the assistant tool-call turn and pairs results by id",
"assistant tool-call turn is recorded even when its text is empty", "runAsync returns a future and
honors a pre-cancelled token".

**If you change this file:** it's included by almost everything, so a change recompiles the world
and breaks users. Treat any field change as a breaking API change.

---

### `include/corvus/strategy.h` · 12 lines · since Phase 0

**Role.** Names the reasoning strategy the agent uses.

| Symbol | What | Why |
|---|---|---|
| [`Strategy`](../include/corvus/strategy.h#L10) | `enum class { ToolCalling, ReAct, PlanAndExecute }` | An enum, not a string, so a typo is a compile error instead of a silent runtime bug. All three names are declared now so the public API doesn't change when the strategies arrive. |

**Sharp edges**
- Only `ToolCalling` is implemented. `AgentBuilder::build()` rejects the others with *"only
  Strategy::ToolCalling is implemented; ReAct and PlanAndExecute are not available yet"*.
  *Intended:* accepting them and silently running ToolCalling (the Phase 0 behavior) hid the problem.
  (Message *fixed* in PR #2; it used to promise ReAct "in Phase 1", which no Phase 1 branch delivers.)

---

## Part 2 — The hands (tools)

### `include/corvus/tool.h` · 104 lines · since Phase 0, contract v2 since hardening

**Role.** The single extension contract. Built-in tools, your own C++ tools, and (Phase 3) MCP
tools all implement `Tool`, live in one registry, and are treated identically by the loop.

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`Tool`](../include/corvus/tool.h#L23) | Abstract base: `name`, `description`, `inputSchema`, `execute`. | One interface = one code path in the loop for every tool source. |
| [`name()`](../include/corvus/tool.h#L28) | Unique name the model uses to call the tool. | It's the registry key and the string the model emits. |
| [`description()`](../include/corvus/tool.h#L32) | What the tool does, for the model. | **The model decides whether to call your tool based on this text.** A vague description means the tool never gets used. |
| [`inputSchema()`](../include/corvus/tool.h#L35) | JSON Schema of the args object; default `"{}"`. | Sent to the model in the tool spec so it produces correctly shaped arguments. |
| [`execute(args, ctx)`](../include/corvus/tool.h#L38) | Runs the tool. **Must never throw.** | See invariants. |
| [`FunctionTool`](../include/corvus/tool.h#L49) | A `Tool` wrapping a `std::function`. | So a simple tool needs no subclass. |
| [`FunctionTool::execute`](../include/corvus/tool.h#L64) | Calls the function inside `try/catch`; `std::exception` → `fatal(e.what())`, anything else → `fatal("unknown exception in tool")`. | **Enforces never-throw for lambda authors**, who can't be trusted to remember. |
| [`makeTool` (full form)](../include/corvus/tool.h#L86) | `(name, desc, schema, ToolResult(args, ctx))` | For tools that report retryable errors or honor cancel/deadline. |
| [`makeTool` (simple form)](../include/corvus/tool.h#L94) | `(name, desc, schema, string(args))`; the return value is wrapped in `ToolResult::ok`. | The 90% case: string in, string out, no ceremony. |

**How C++ picks between the two `makeTool` overloads.** A lambda isn't a `std::function`, so the
compiler checks which `std::function` it can convert to. A lambda taking `(const std::string&)`
converts only to `SimpleFn`, and one taking `(const std::string&, const ToolContext&)` converts only
to `Fn`, so exactly one overload is viable. Always spell the lambda's return type
(`-> std::string` or `-> ToolResult`) so the intent is obvious to readers.

**Invariants**
- `execute` never throws. *Enforced* for `FunctionTool`; *convention only* for hand-written subclasses.
- Blocking tools poll `ctx.cancel.cancelled()` / `ctx.expired()`. *Convention only.* A tool that
  doesn't can only be abandoned on timeout, never stopped.

**Sharp edges**
- In the simple form, a thrown exception still becomes a *fatal* result, because `FunctionTool`
  catches it. There's no way to signal "retryable" from the simple form; use the full form. *Intended.*
- The simple form discards `ctx`, so a simple-form tool can't observe cancellation. *Intended*; use the full form for anything that blocks.

**Tests that pin it:** `test_schema.cpp`: "makeTool exposes name, description and schema",
"simple-form makeTool wraps the return value in an Ok result", "FunctionTool enforces the never-throw
contract", "full-form makeTool passes the context through".

**If you change this file:** update CONTRIBUTING.md's "Add a tool" section and this entry.

---

### `include/corvus/schema.h` + `src/schema.cpp` · 56 + 81 lines · since Phase 0

**Role.** A small fluent builder that writes the JSON Schema for a tool's arguments, so authors
never hand-write JSON. It deliberately covers only flat parameter lists.

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`Schema::str/num/integer/boolean`](../include/corvus/schema.h#L16) | Add a field `(name, description, required = true)`; each returns `*this`. | Returning `*this` is what makes chaining (`.str(...).num(...)`) work. Most tool args are required, hence the default. |
| [`Schema::json()`](../include/corvus/schema.h#L32) → [impl](../src/schema.cpp#L48) | Emits `{"type":"object","properties":{…},"required":[…]}`. | That's the exact shape both Anthropic and OpenAI accept for tool parameters. |
| `operator std::string()` | Implicit conversion to the JSON text. | Lets `schema().str(...)` be passed straight to `makeTool`'s `std::string schema` parameter. |
| [`schema()`](../include/corvus/schema.h#L54) | Free function returning an empty `Schema`. | Reads nicer than `Schema()` at the start of a chain. |
| [`escape()`](../src/schema.cpp#L10) (anonymous namespace) | JSON-escapes `"` `\` `\n` `\t` `\r`, and every other byte below 0x20 as `\u00XX`. | An unescaped control character makes the JSON invalid, and the provider rejects the whole request. (Hardening B7 fixed this; earlier versions only escaped quotes.) |

**Example**

```cpp
corvus::schema().str("city", "city name").num("days", "forecast length", false)
// → {"type":"object","properties":{"city":{"type":"string","description":"city name"},
//    "days":{"type":"number","description":"forecast length"}},"required":["city"]}
```

**Sharp edges**
- Flat only: no nested objects, arrays, or enums. *Known gap*; open decision 4 is whether to move
  to nlohmann/json now that it's a dependency.
- Adding the same field name twice emits it twice. *Intended for now* (garbage in, garbage out).
- Non-ASCII UTF-8 passes through unchanged, which is valid JSON. *Intended.*

**Tests that pin it:** "schema builds a JSON Schema object with a required array", "schema escapes
quotes in descriptions", "schema escapes control characters so the JSON stays valid".

---

### `include/corvus/args.h` + `src/args.cpp` · 54 + 110 lines · since `feat/typed-tools`

**Role.** A read-only view over a tool call's arguments, parsed from the JSON object text the model
sent. It lets tool authors read typed values without bringing their own JSON library. It does
**not** validate against a schema; that is `feat/arg-validation`'s job (which should reuse this).

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`Args::parse(text, error)`](../include/corvus/args.h#L26) → [impl](../src/args.cpp#L20) | `std::optional<Args>`; nullopt for invalid JSON or a non-object top level, with a short reason in `*error`. Blank text parses as `{}`. | A no-arg tool call often arrives as an empty string. The reasons are written for the model, which receives them as `ERROR: invalid arguments: …`. |
| [`has(key)`](../include/corvus/args.h#L35) | Present **and not null**. | Models often send `null` for an optional field they don't want to set. |
| [`getString/getNumber/getInteger/getBool`](../include/corvus/args.h#L37) | Each returns `std::optional`; nullopt on absent, null, or the wrong JSON type. | Strict: `"5"` is not a number, `1` is not a boolean. Silent coercion hides model mistakes. |
| [`getInteger`](../src/args.cpp#L75) | JSON integers in `int64` range, plus floats that are exactly integral (`3.0`). | Some providers serialise every number as a float. `3.5`, `1e300` and `2^63` are rejected. |
| `Args::Impl` (in the .cpp) | Holds the `nlohmann::json` object. | Pimpl keeps the third-party header out of `include/corvus/` (the dependency is linked PRIVATE). That is also why `Args` is move-only. |

**Sharp edges**
- Unsigned values above `INT64_MAX` are rejected by `getInteger`. *Intended* (rare for tool args).
- Nested objects and arrays have no getter. *Known gap*, matching the flat `Schema`.

**Tests that pin it:** `test_args.cpp` (all 6 cases).

---

### `include/corvus/typed_tool.h` · 243 lines · since `feat/typed-tools`

**Role.** Build a tool whose arguments arrive as a C++ struct. Each `field()` call records one
member's schema entry **and** how to read it, so the schema the model sees and the parsing cannot
drift apart. Header-only template; it touches JSON only through `Args`.

```cpp
struct MoveArgs { double x = 0; double y = 0; std::string frame = "map"; };

auto move = corvus::typedTool<MoveArgs>("move_to", "Move the robot to (x, y)")
    .field("x", &MoveArgs::x, "target x in metres")
    .field("y", &MoveArgs::y, "target y in metres")
    .field("frame", &MoveArgs::frame, "TF frame", corvus::Optional)
    .run([&](const MoveArgs& a) { return robot.moveTo(a.x, a.y, a.frame); });
```

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`Requiredness`](../include/corvus/typed_tool.h#L23) + `corvus::Required` / `corvus::Optional` | Whether the model must supply a field. | Reads better at the call site than the bare `bool` that `Schema` takes. |
| [`typedTool<T>(name, desc)`](../include/corvus/typed_tool.h#L239) | Returns a `TypedToolBuilder<T>`. `T` must be default-constructible (`static_assert`). | Each call starts from `T{}`, so absent optional fields keep the struct's default initializers. |
| [`field(key, &T::m, desc, req = Required)`](../include/corvus/typed_tool.h#L134) | Deduces the JSON type from the member type: `std::string`→string, `bool`→boolean, integers→integer, floating point→number, `std::optional<U>`→`U`'s type and always optional. Any other type is a compile error. Empty or duplicate keys throw `invalid_argument`. | Pointer-to-member keeps the struct as the single source of truth without macros. A macro couldn't carry per-field descriptions, and descriptions are what the model reads. |
| [`detail::readField`](../include/corvus/typed_tool.h#L57) | Reads one present value into the member; integers are range-checked into the member type (`int8_t` takes only `[-128, 127]`). | Silent narrowing of model input would be a bug the tool can't see. |
| [`inputSchema()`](../include/corvus/typed_tool.h#L185) | The JSON Schema built so far. | Handy for tests and debugging; the built tool reports the same text. |
| [`run(fn)`](../include/corvus/typed_tool.h#L192) | Returns a `ToolPtr` built on the full-form `makeTool`. `fn` is `std::string(const T&)` (→ `Ok`) or `ToolResult(const T&, const ToolContext&)` (returned as-is). | The two forms mirror `makeTool`'s. Bad args become `RetryableError("invalid arguments: <why>")`, naming the field, so the model can fix them next turn. |

**Invariants**
- Schema entries and binders come from the same `field()` call, in declaration order.
- `execute` never throws: arg errors are retryable results, and exceptions from `fn` are turned
  into `FatalError` by `FunctionTool::execute`.
- No third-party header is included (nlohmann is linked PRIVATE, so including it would not build
  for consumers).

**Sharp edges**
- Unknown keys are ignored. *Intended* (lenient); strict rejection, if wanted, belongs to
  `feat/arg-validation`.
- Flat fields only (no nested structs, vectors, or enums). *Known gap*, same as `Schema`.
- A pointer to a *base-class* member (`&Base::x` for `typedTool<Derived>`) doesn't deduce. *Intended
  for now*; register on the base struct instead.

**Tests that pin it:** `test_typed_tool.cpp` (all 10 cases), including "typedTool schema equals the
equivalent hand-written schema" and the end-to-end agent-loop case.

**If you change this file:** keep the type-mapping table in the
[typed tools spec](specs/2026-10-06-typed-tools-design.md) and this entry in sync.

---

### `include/corvus/tool_registry.h` + `src/tool_registry.cpp` · 49 + 110 lines · since Phase 0

**Role.** The thread-safe toolbox: name → tool. It is deliberately "dumb": no permissions, no
per-agent views. Access control goes in a layer *above* it in Phase 4 (decision 8).

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`OverwritePolicy`](../include/corvus/tool_registry.h#L15) | `{Error, Replace}`. | Makes replacing a tool an **explicit** choice. |
| [`registerTool(tool, policy = Error)`](../include/corvus/tool_registry.h#L28) → [impl](../src/tool_registry.cpp#L51) | Throws `invalid_argument` on null, on a duplicate name under `Error`, or on a name outside `^[A-Za-z_][A-Za-z0-9_-]{0,63}$` ([`checkToolName`](../src/tool_registry.cpp#L18), since `feat/client-contract`). | **Anti-shadowing:** if a second tool could silently take the name `"read_file"`, a malicious MCP server could hijack every call meant for the trusted one. **Name check:** that pattern is what every target provider accepts (OpenAI allows no dots, Gemini needs a letter or `_` first, 64 is the lowest length limit), so a bad name fails at startup instead of as a 400 on every request. Every tool reaches the agent through the registry, so this covers `makeTool`, `typedTool` and subclasses. |
| [`registerTools(tools)`](../include/corvus/tool_registry.h#L33) → [impl](../src/tool_registry.cpp#L62) | Adds every tool or none. Same checks as above; a tool object that is already registered is skipped. Builds the new map aside and swaps it in under the lock. | `build()` uses it, so a failed build can't leave tools in a registry other agents share (added in `fix/loop-safety`). |
| [`get(name)`](../include/corvus/tool_registry.h#L36) | The tool, or `nullptr`. | Returning null instead of throwing lets the loop turn "model asked for a tool that doesn't exist" into a normal error observation. |
| [`has(name)`](../include/corvus/tool_registry.h#L37) | Membership test. | Convenience. |
| [`all()`](../include/corvus/tool_registry.h#L39) | A snapshot `vector` of all tools, sorted by name. | A copy so callers iterate without holding the lock. Sorted because the backing store is `std::map`, which makes the tool-spec order sent to the model **deterministic** (reproducible tests, stable prompts). |
| [`size()`](../include/corvus/tool_registry.h#L40) | Count. | Convenience. |

**Invariants**
- Every member locks the one `mutex_`, so all calls are thread-safe.
- A name maps to at most one tool, and changes only via `Replace`.

**Sharp edges**
- MCP tools (Phase 3) are named `<server>__<tool>`; names over 64 characters must be shortened by
  the MCP adapter before registering. *Known gap → Phase 3.*

**Tests that pin it:** `test_registry.cpp` (all 7 cases), plus "repeated build() with a shared
registry keeps anti-shadowing" and "a failed build() leaves a shared registry unchanged".

---

## Part 3 — Recall (memory)

### `include/corvus/memory.h` + `src/memory.cpp` · 53 + 51 lines · since Phase 0, `appendAll` since `feat/exchange-commits`

**Role.** The conversation history. LLMs are **stateless**: each call must resend the whole
conversation, and `Memory` is what holds it between calls.

**Walkthrough**

| Symbol | What | Why |
|---|---|---|
| [`Memory`](../include/corvus/memory.h#L15) | Interface: `append`, `context`, `clear`, `appendAll`. | A seam: persistent (`SqliteMemory`), bounded (`lastN`, `maxTokens`), and summarizing memories all slot in here without touching the loop. |
| [`context()`](../include/corvus/memory.h#L21) | Returns the messages **by value** (a copy). | The caller gets a consistent snapshot, even if another thread appends meanwhile. Future policies (trimming) apply *here*: `context()` returns what should be sent, which may be less than what's stored. |
| [`appendAll(messages)`](../include/corvus/memory.h#L29) → [default](../src/memory.cpp#L10) | Records several turns, in order, as one unit. The default calls `append` once per message, so it is **not** atomic. An empty batch does nothing. | The loop commits each finished exchange (reply + every tool result) with one call, so memory never holds a tool call without its result. The default keeps older subclasses compiling; `SqliteMemory` will override it as one transaction. |
| [`InMemoryMemory`](../include/corvus/memory.h#L36) → [impl](../src/memory.cpp) | A `vector<Message>` behind a mutex. Its [`appendAll`](../src/memory.cpp#L21) copies the batch and reserves space (at least doubling capacity) *before* touching the stored list, then moves the batch in under one lock. | Simplest correct default. Readers never see half a batch, and running out of memory while copying leaves the list unchanged. A `static_assert` checks that moving a `Message` can't throw, so the final moves can't fail half-way. |
| [`inMemory()`](../include/corvus/memory.h#L51) | Factory returning a fresh `InMemoryMemory`. | Keeps call sites short and hides the concrete type. |

**Sharp edges**
- Unbounded: a long conversation eventually exceeds the model's context window. *Known gap →
  `feat/memory-trim-backstop`* (the batched `lastN` view policy, the transcript sanitizer, and the
  always-on overflow backstop; see the [memory spec](specs/2026-07-04-memory-design.md)).
- Memory used to receive each turn as it happened, so a failed model call left an unanswered task
  and a throwing tool left a tool call without its result. *Fixed in `feat/exchange-commits`*: the
  loop buffers the exchange and commits it with `appendAll`
  ([spec](specs/2026-12-14-exchange-commits-design.md)).
- A custom `Memory` that doesn't override `appendAll` gets the non-atomic default. *Intended*: the
  loop still only offers it complete exchanges, so the risk is limited to its own failure part-way
  through a batch.
- The system prompt is **not** stored here. It is agent configuration (`withSystemPrompt`), put in
  front of every request by the loop, so `clear()` can't remove it. *Since `feat/exchange-commits`.*
- `context()` copies the whole history on every loop iteration (O(history) per turn). *Intended*,
  and cheap next to a network round-trip; revisit only if profiling says so.
- Memory is **per agent, and persists across runs**: a second `run()` on the same agent sees the
  first conversation. That's what makes follow-up questions work. For a clean slate, call `clear()`
  or build a new agent.

**Tests that pin it** (`test_memory.cpp`, 4 cases): order kept after existing messages, empty
batch, the default for a subclass that only implements `append`, and a reader thread that never sees
half a batch (also run under ThreadSanitizer in CI).

---

## Part 4 — The brain seam (model backends)

### `include/corvus/llm_client.h` + `src/llm_client.cpp` · 128 + 23 lines · since Phase 0, `LLMError`/`Usage` since `feat/exchange-commits`

**Role.** The abstraction over every model backend: Anthropic, OpenAI, Ollama, llama.cpp, and the mock.

| Symbol | What | Why |
|---|---|---|
| [`StopReason`](../include/corvus/llm_client.h#L16) | `Complete` (default) / `MaxTokens` / `Refusal` / `Filtered`. | Why the model stopped. Without it, a cut-off or refused answer looked complete, and a half-written tool call would run. Each client maps its provider's field; anything unknown maps to `Complete`, so a new provider value never breaks a run. The mapping table is in the [client-contract spec](specs/2026-12-08-client-contract-design.md). |
| [`Usage`](../include/corvus/llm_client.h#L25) | `{promptTokens, completionTokens, cacheReadTokens, cacheWriteTokens}`, all `int`, default 0. | The provider's own token counts for one call; corvus never counts tokens itself. Each client converts to these meanings (e.g. Anthropic's input + cache read + cache write = `promptTokens`). Nothing reads it yet; `feat/usage-cost` totals it in `RunResult`. |
| [`LLMResponse`](../include/corvus/llm_client.h#L35) | `{text, toolCalls, providerContent, stopReason, usage}`. Empty `toolCalls` means `text` is the final answer. | This is the "native tool calling" shape: the model returns structured calls, and we never parse intent out of prose. Both fields can be set at once (models often narrate, then act). `providerContent` is the client's exact copy of the turn; the loop stores it on the assistant message. |
| [`LLMError`](../include/corvus/llm_client.h#L50) → [impl](../src/llm_client.cpp#L7) | A `std::runtime_error` with `kind()` (`Auth`, `RateLimit`, `Quota`, `Network`, `Server`, `ContextOverflow`, `InvalidRequest`, `Cancelled`), `httpStatus()` (0 = no HTTP response), `providerCode()` and `requestId()` (either may be empty). | Callers branch on a value instead of parsing message text. `Quota` is separate from `RateLimit` because waiting doesn't help it, so the later retry policy must not retry it. **No field may hold the API key or the request body.** The loop handles only `Cancelled`; every other kind reaches the caller. |
| [`ToolSpec`](../include/corvus/llm_client.h#L79) | `{name, description, parametersJson}`. | What the model is shown about each tool; built by the loop from the registry. |
| [`TokenCallback`](../include/corvus/llm_client.h#L86) | `void(const std::string& chunk)`. | The streaming hook; `AgentCallbacks::onToken` is passed straight through to it. |
| [`LLMRequest`](../include/corvus/llm_client.h#L90) | `{messages, tools, onToken, cancel}`. | Everything one model call needs. `cancel` is the run's token, so a client can pass it to `HttpTransport::post` and stop mid-stream. A struct (since `feat/client-contract`), so later additions don't break every client again. |
| [`LLMClient::complete`](../include/corvus/llm_client.h#L117) | One model turn: `(const LLMRequest&) -> LLMResponse`. | Stateless by design; history comes in via `messages` every time. Must honor `cancel`, fill `stopReason` and `usage`, and report every failure by throwing `LLMError` (`Cancelled` when the token fired). Per message, a client sends `providerContent.json` when `format` is its own id, else renders `content` or `blocks`. |
| [`anthropic()` / `openai()` / `ollama()`](../include/corvus/llm_client.h#L124) | Factory functions. | Declared in Phase 0 so the quickstart's shape is stable from day one. |

### `src/clients_stub.cpp` · 22 lines

The three factories [throw `std::runtime_error`](../src/clients_stub.cpp#L10) with *"… lands in
Phase 1 — use MockLLM for now"*. **Why stub instead of omit:** the library links, the README's
quickstart compiles, and the failure is a clear message rather than a linker error. Replaced by
`feat/anthropic-client` and `feat/openai-client`.

### `include/corvus/mock_llm.h` + `src/mock_llm.cpp` · 69 + 79 lines · since Phase 0

**Role.** A scripted fake model: the backbone of the offline test suite and the quickstart example.

| Symbol | What | Why |
|---|---|---|
| [`reply(text)`](../include/corvus/mock_llm.h#L25) | Queue a final answer. | |
| [`callTool(name, argsJson)`](../include/corvus/mock_llm.h#L28) | Queue a turn requesting one tool. | |
| [`replyAndCallTool(text, name, argsJson)`](../include/corvus/mock_llm.h#L32) | Queue text *and* a tool call. | Lets tests cover "model narrates before acting" (e.g. the early-stop text path). |
| [`callTools({{name, argsJson}, …})`](../include/corvus/mock_llm.h#L36) → [impl](../src/mock_llm.cpp#L29) | Queue **one** turn requesting several tools, in order. | Real models emit parallel calls; the loop-guard per-turn cap can't be tested without it (added in `feat/loop-guards`). |
| [`respond(LLMResponse)`](../include/corvus/mock_llm.h#L40) → [impl](../src/mock_llm.cpp#L42) | Queue any response as-is; empty tool-call ids get unique ones. | Tests need responses the shorthands can't build, e.g. one carrying `providerContent` (added in `feat/message-content`). |
| [`fail(LLMError)`](../include/corvus/mock_llm.h#L44) → [impl](../src/mock_llm.cpp#L52) | Queue a turn that throws the error instead of answering. | Queued in order with the other turns, so a test can fail any chosen call (e.g. the third). Added in `feat/exchange-commits`. |
| [`requests()`](../include/corvus/mock_llm.h#L48) | Every `LLMRequest` received, oldest first, including calls that threw or found the queue empty. | Tests check exactly what the model was sent (system prompt first, the uncommitted task) without a hand-written spy client. Added in `feat/exchange-commits`. |
| [`complete(...)`](../include/corvus/mock_llm.h#L55) → [impl](../src/mock_llm.cpp#L57) | Records the request, then pops the next queued turn and throws it if it is a failure; ignores the request's `messages`/`tools`/`cancel` (it answers instantly); sends the whole text to `onToken` as **one** chunk. Queue a non-`Complete` `stopReason` with `respond()`. | Determinism: the same script always gives the same run. |
| `Step` / `queue_` | Each queued item is a response or an `LLMError`. | One queue, so failures keep their place among replies. |
| `nextId_` | Counter behind the ids `"mock-call-0"`, `"mock-call-1"`, … | Unique ids let tests check that results are paired with requests. |

All six queueing methods return `MockLLM&`, so scripts chain:
`mock->callTool("calc", "{}").reply("done")`.

**Sharp edges**
- Empty queue → returns the text `"[MockLLM] no queued response"` instead of throwing. *Intended*
  (a real backend always answers something), but an under-scripted test "passes" with that text as
  output, so assert on `output`.
- Didn't record what it was sent. *Fixed in `feat/exchange-commits`* (`requests()`). Older tests
  still use a small spy `LLMClient`; both work.
- Not thread-safe. Drive it from one run at a time.
- Ids used to be derived from the queue size and could repeat after consume/re-enqueue. *Fixed in
  PR #2* (test: "MockLLM tool-call ids stay unique across consume and re-enqueue").

---

## Part 5 — The wire (HTTP transport, PR #1)

**Why this layer exists.** Phase 1's cloud clients must do real HTTPS in production, but tests must
never touch the network. The fix is a seam, and PR #1 cut it at **raw HTTP bytes**:

- Clients above the seam own everything provider-specific: request JSON, the SSE streaming format,
  and error mapping.
- The transport below it just moves bytes.

Why cut there: HTTP semantics never change, while provider formats change often, and a contract
should sit on stable ground. The alternatives were rejected: a shared "provider event" layer
(Anthropic and OpenAI stream differently, so it would leak) and testing the clients
against a localhost server (slow, and hard to script exactly). A few localhost tests do exist, only
for what a mock can't show: see `test_transport_localhost.cpp` below.

### `include/corvus/http_transport.h` · 66 lines

| Symbol | What | Why |
|---|---|---|
| [`HttpRequest`](../include/corvus/http_transport.h#L19) | `url`, `headers`, pre-serialized `body`, `connectTimeout` (10 s), `readTimeout` (120 s). | The read timeout is *per read*, and generous because a streaming model can pause between tokens. |
| [`HttpResponse`](../include/corvus/http_transport.h#L27) | `status`, `headers`, `body`, `error`. **`status == 0` means the network itself failed**, and then `error` says why. | Any real HTTP exchange, even a 500, returns its real status. Callers branch on values, never on exceptions. |
| [`ChunkCallback`](../include/corvus/http_transport.h#L41) | `bool(const char*, size_t)`. Returning `false` aborts the socket. | That one boolean is how "stop generating" reaches the network. |
| [`HttpTransport::post`](../include/corvus/http_transport.h#L53) | Blocking POST that never throws; checks `cancel` before sending and on every received buffer. | Never-throw because retry logic (PR 4) wants to inspect a value. Cancel on every buffer so a cancel lands within one network read. |
| [`defaultHttpTransport()`](../include/corvus/http_transport.h#L64) | Returns the cpp-httplib implementation. | Hides the concrete class, so httplib stays out of public headers. |

**What ends up in `body`:**

| Call | 2xx | non-2xx |
|---|---|---|
| No `onChunk` (non-streamed) | Full body (capped at 64 MB) | Full body (capped) |
| With `onChunk` (streamed) | **Empty**; bytes went to `onChunk` | Error payload, capped at 256 KB; `onChunk` is **never** called |

Why the non-2xx case skips `onChunk`: the client's streaming parser expects SSE events, and a JSON
error body would confuse it. The client parses `body` instead.

### `src/httplib_transport.cpp` · 339 lines

All cpp-httplib code lives in this one file, in an anonymous namespace.

| Symbol | What | Why |
|---|---|---|
| [`CPPHTTPLIB_EXPECT_100_THRESHOLD`](../src/httplib_transport.cpp#L11) | 1 MB instead of httplib's 1 KB. | Above it, httplib asks the server's permission before sending the body (`Expect: 100-continue`) and waits up to a second if the server ignores the question. At 1 KB, nearly every LLM request could wait. Never asking would lose an early "413 too large" on huge uploads. |
| [`#define httplib corvus_httplib`](../src/httplib_transport.cpp#L15) | Our copy of the library gets its own namespace. | httplib is header-only. If the application also uses it, with another version or other settings, the linker would silently merge the two copies. CI checks that no `httplib::` symbol is left in the library. |
| [`SigpipeBlock`](../src/httplib_transport.cpp#L146) | Keeps the `SIGPIPE` signal away from this thread during a request (Linux), then restores the caller's signal mask. macOS uses the socket option `SO_NOSIGPIPE` instead; Windows has no such signal. | Writing to a connection the server has closed raises `SIGPIPE`, which by default **kills the whole process**. Blocking also covers HTTPS, where OpenSSL does the writing. `Pause` gives `onChunk` the caller's own mask back. |
| [`kErrorBodyCap` / `kMaxBodyBytes`](../src/httplib_transport.cpp#L42) | 256 KB / 64 MB. | Bound memory. A hostile server declaring a huge body could otherwise cause `bad_alloc`, i.e. an exception escaping a never-throw function (found in PR #1 review). |
| [`isCtl`](../src/httplib_transport.cpp#L52) | True for bytes below 0x20 and for 0x7F. | One definition of "control byte" for every guard below. |
| [`isHeaderName`](../src/httplib_transport.cpp#L56) | Header name must be a non-empty RFC 9110 token. | Rules out CR/LF, NUL, spaces and `:`. A `:` in a name would split it into a forged name/value pair. |
| [`isHeaderValue`](../src/httplib_transport.cpp#L69) | Header value may contain HTAB but no other control byte. | **Header injection:** a `\r\n` in a value would write extra headers, or a second request, onto the wire. httplib only checks this on a code path we don't use. Not exploitable today, but the Phase 1 HttpRequest *tool* will let model-influenced values reach here. Was CR/LF-only until `fix/transport-hardening`. |
| [`redactUrl`](../src/httplib_transport.cpp#L79) | The URL as it appears in an `invalid url:` error: control bytes escaped as `\xHH`, userinfo replaced by `<redacted>`, query and fragment replaced by `?<redacted>`. | Error text ends up in logs. Raw bytes would allow log injection, and userinfo or `?key=…` can carry credentials. |
| [`splitUrl`](../src/httplib_transport.cpp#L104) | Splits into base + path. Accepts only `http://`/`https://`; rejects control bytes and spaces **anywhere** in the URL, and `@` in the authority. | **Userinfo attack:** `https://api.anthropic.com@evil.example/` actually connects to `evil.example`, and would send the API key there under a valid TLS certificate for the attacker's host. **Whole-URL check:** httplib's path encoder stops at the first NUL, silently truncating the path, so rejecting is safer than relying on its encoding. |
| [`iequals`](../src/httplib_transport.cpp#L132) | Case-insensitive compare. | Header names are case-insensitive; used to detect a caller's `Content-Type`. |
| [`HttplibTransport::post`](../src/httplib_transport.cpp#L206) | The real request. | Steps below. |
| [`defaultHttpTransport()`](../src/httplib_transport.cpp#L337) | `make_shared<HttplibTransport>()`. | |

**`post` step by step**

1. Validate the URL (`splitUrl`). If it's bad: `error = "invalid url: <redacted URL>"`, status 0.
2. If the URL is `https` but corvus was built without OpenSSL, fail with a clear message instead of
   an opaque socket error.
3. Validate and copy headers. A bad name fails with `"invalid header name"`; a bad value with
   `"invalid header value (control character): <name>"`. The error never echoes the offending
   bytes, since a header value is often a secret. `Content-Type` defaults to `application/json`
   and can be overridden.
4. **Pre-flight cancel:** if the token has already fired, return `"cancelled"` without connecting.
   This comes *after* validation, so malformed input is always reported as such.
5. Block `SIGPIPE` (see `SigpipeBlock`), then configure the client: timeouts, and
   `set_follow_location(false)` (**no redirects**, so a
   key-bearing request can't be bounced to another host).
6. The `response_handler` records the status **before** any body byte arrives, which is what lets
   the next step route bytes by status.
7. The `content_receiver` gets each buffer:
   - check cancel first; if fired, return false, which closes the socket;
   - 2xx with `onChunk`: forward the buffer, and abort if `onChunk` returns false;
   - otherwise append to `bodyBuf` up to the cap; a non-streamed body that hits the cap stops with
     `"response body exceeded cap"`.
8. On failure, pick the error in order of precedence: `cancelled` > `aborted by receiver` >
   overflow > httplib's own error text. Status stays 0.
9. On success, copy the status and headers, and move `bodyBuf` into `body`.

Certificate and hostname verification are on by default in the pinned cpp-httplib (v0.65.0), and
redirects are off by default too; both were re-checked against the library source when it was
bumped from v0.18.3. httplib ≥ 0.51 requires OpenSSL ≥ 3.0 for TLS.

### `include/corvus/mock_http_transport.h` · 123 lines

**Role.** The scripted fake for `HttpTransport`. Header-only, since only tests use it.

| Symbol | What | Why |
|---|---|---|
| [`Script`](../include/corvus/mock_http_transport.h#L20) | `{response, chunks}`. Non-empty `chunks` means a streamed reply. | |
| [`enqueue(response)`](../include/corvus/mock_http_transport.h#L26) | Next call returns this response. | |
| [`enqueueStream(status, chunks, headers)`](../include/corvus/mock_http_transport.h#L29) | Next call streams these chunks, then reports `status`. | |
| [`onBeforeChunk`](../include/corvus/mock_http_transport.h#L39) | Hook called before chunk *i*. | Lets a test fire a cancel mid-stream at an exact point. |
| `requests()` | Every request seen, in order. | Lets client tests assert byte-for-byte what *would* have gone over the wire. |
| [`post`](../include/corvus/mock_http_transport.h#L44) | Mirrors every rule of the real transport. | See below. |

**The golden rule: the mock must behave exactly like the real transport.** If it drifts, the
offline tests start certifying behavior production doesn't have, and every Phase 1 client test
quietly becomes worthless. PR #1's review found exactly this kind of drift and fixed it.
Concretely, the mock mirrors:
- the pre-flight cancel check;
- normalization (an `enqueue`'d body with an `onChunk` present streams through `onChunk`);
- non-2xx replies never reaching `onChunk`;
- mid-stream `"cancelled"` and `"aborted by receiver"`;
- an empty `body` on streamed 2xx.

**Sharp edge:** not thread-safe. Drive it from the test thread. *Intended.*

### `tests/test_transport_contract.cpp` · 335 lines, 20 cases

Pins both transports to one contract. Mock tests cover FIFO order, request recording, an empty queue
(an error, not a throw), streaming order, collapse-to-body, non-2xx handling, receiver abort, and
pre-flight and mid-stream cancel. Real-transport tests exercise only the guards that fail **before
connecting**:
- malformed URL, userinfo, and control bytes or spaces anywhere in the URL;
- error redaction (escaped control bytes, redacted userinfo and query);
- header names that aren't tokens, and control bytes in header values (never echoed);
- a tab in a value being accepted;
- validation winning over a pre-cancelled token, and the pre-cancelled token itself.

The "tab is accepted" test uses a pre-cancelled token: reaching `"cancelled"` proves the header
passed validation without opening a socket.

### `tests/test_transport_localhost.cpp` · 178 lines, 4 cases (5 on Linux and macOS)

Runs the real transport against [`LocalServer`](../tests/local_server.h#L131), a small server on
`127.0.0.1` that serves one connection on a port picked by the OS. Nothing leaves the machine. It
covers only what a mock can't show:
- a request and its reply cross the socket whole, with no `Expect` header on a normal request;
- a chunked reply reaches `onChunk`;
- an 8 MB upload refused early still returns the server's 413;
- a server hanging up mid-upload is an error, not a crash;
- the caller's signal mask is intact, inside `onChunk` too, and no `SIGPIPE` is left pending
  (Linux and macOS).

**Sharp edge:** these tests use plain HTTP. HTTPS runs through the same `SIGPIPE` guard but has no
test of its own, because that needs a TLS test server. *Known gap.*

**Sharp edge:** neither transport header is included by `corvus.h`. *Intended*: the transport is
plumbing for backend implementers, and `mock_http_transport.h` is a test utility. Include them
directly when you need them.

---

## Part 6 — The loop

### `include/corvus/agent.h` + `src/agent.cpp` · 169 + 477 lines

**Role.** The reasoning loop that ties model, tools, and memory together. This is the one unit that
knows about all the others. Since `feat/loop-guards` it also keeps the run bounded and controllable
whatever the model sends back ([spec](specs/2026-11-21-loop-guards-design.md)).

**Public types**

| Symbol | What | Why |
|---|---|---|
| [`AgentCallbacks`](../include/corvus/agent.h#L22) | Optional `onToken`, `onToolCall`, `onToolResult(tool, observation)`, `onStep(iteration)`. `onToolCall` fires for **every** requested call before any check; `onToolResult` fires for every call with the final (possibly skipped/denied/truncated) observation. | Observer pattern: stream to a UI, log, or trace without the loop knowing about any of them. One result event per call, always. `onStep` doubles as the tracing seam. |
| [`RunEnd`](../include/corvus/agent.h#L33) | `Answered` / `Cancelled` / `MaxIterations` / `MaxTokens` / `Refusal` / `Filtered`. | Why a run ended, so callers branch on a value instead of parsing marker strings. |
| [`RunResult`](../include/corvus/agent.h#L42) | `output`, `iterations`, `completed`, plus `toolCallsExecuted`, `toolCallsDenied`, `toolCallsSkipped`, `observationsTruncated`, and `end`. | See the exit cases below. The counters make limit hits and denials observable without parsing observation text. `completed` is exactly `end == Answered`. |
| [`ToolDecision`](../include/corvus/agent.h#L54) | `allow()` / `deny(reason)`. | A gate's verdict. The reason goes to the model verbatim, so it must not hold secrets. |
| [`SimpleToolGate` / `ToolGate`](../include/corvus/agent.h#L69) | `ToolDecision(const ToolCall&)` and the cancel-aware `ToolDecision(const ToolCall&, const CancelToken&)`. | Developer code that can veto a call before it runs (geofence, confirmation, human approval). The cancel-aware form lets a blocking gate stop waiting when the run is cancelled. Optional: no gate = allow all. |
| [`AgentLimits`](../include/corvus/agent.h#L76) | `maxIterations` (10), `maxToolCallsPerTurn` (16), `maxToolCallsPerRun` (64), `maxObservationBytes` (64 KiB). | Bounds on one run, on by default. Grouped so the constructor doesn't grow a parameter per limit. |
| [`Agent`](../include/corvus/agent.h#L100) | A **handle** to shared `State`. | Copying an `Agent` gives a second handle to the *same* agent and conversation, not a clone. |
| [`Agent(...)` constructors](../include/corvus/agent.h#L107) | The original 5-argument form (default limits apart from `maxIterations`) and `(…, AgentLimits, ToolGate = nullptr, std::string systemPrompt = "")`. | Trust their inputs; `AgentBuilder` does the validation. The old form stays so direct constructor users keep compiling. |
| [`run(task, callbacks)`](../include/corvus/agent.h#L123) → [impl](../src/agent.cpp#L213) | Blocking; runs on the caller's thread with a never-fired token. A failed model call throws `LLMError` (any kind but `Cancelled`); other exceptions from the client or a callback pass through unchanged. The failed exchange is not stored. If it was the run's first, the same task can be run again; if not, the task and finished exchanges are stored, so ask the model to continue instead. | Simplest usage. The caller decides what a failure means (e.g. `Auth` → check the key). |
| [`runAsync(task, token, callbacks)`](../include/corvus/agent.h#L132) → [impl](../src/agent.cpp#L218) | Starts `runImpl` via `std::async(launch::async)`, returns the `future`; the same exceptions arrive at `future.get()`. `[[nodiscard]]`: the future's destructor blocks until the run has finished. | Non-blocking for ROS2/game threads, as long as the future is kept. |
| [`run(blocks, …)` / `runAsync(blocks, …)`](../include/corvus/agent.h#L143) → [impl](../src/agent.cpp#L229) | Same, for a multi-part task (`{imageBlock(…), textBlock(…)}`): one user message with `blocks`. [`blockTask`](../src/agent.cpp#L162) validates first and throws `std::invalid_argument` (empty list, image without data, media type outside jpeg/png/gif/webp) before anything is stored; for `runAsync` validation runs on the worker, so it surfaces at `future.get()`. | Bad input fails fast with a clear message instead of a provider 400 after a network round-trip. String overloads don't route through blocks, so text behavior is unchanged. |
| [`State`](../include/corvus/agent.h#L151) | llm, registry, memory, strategy, `limits`, `gate`, `systemPrompt`, `atomic<bool> running`. | Kept in a `shared_ptr` so an in-flight run can own it. |

**Why `runAsync` copies everything into the lambda.** The lambda
[captures `state`, `task`, `token`, `callbacks` by value](../src/agent.cpp#L224). The run therefore
owns everything it touches: you can destroy or move the `Agent` object while the future is pending,
and nothing dangles. Capturing `this` would crash in exactly that case.

**Internal helpers (anonymous namespace)**

| Symbol | What | Why |
|---|---|---|
| [`RunningGuard`](../src/agent.cpp#L16) | Constructor does `running.exchange(true)` and throws `logic_error` if it was already true; destructor stores false. | Enforces **one run at a time**; RAII releases the slot on every exit path, including exceptions. `exchange` makes "check and claim" a single atomic step, with no race window. |
| [`renderObservation`](../src/agent.cpp#L36) | `Ok` → content as-is; `Timeout` → `"ERROR: tool timed out[: …]"`; `Cancelled` → `"ERROR: tool cancelled[: …]"`; retryable/fatal → `"ERROR: " + content`. | The status is for the loop; the model gets consistent text. |
| [`capObservation`](../src/agent.cpp#L62) | Over-cap text → head + `\n[...truncated N bytes...]\n` + tail, within the cap; cut points moved to UTF-8 code-point boundaries. A cap too small for the marker yields the marker alone. | Errors and conclusions usually sit at the end of tool output. Invalid UTF-8 would make the clients' JSON serializer throw. The marker is budgeted at its longest possible length, so the real one always fits. |
| [`endFor`](../src/agent.cpp#L119) / [`stopMarker`](../src/agent.cpp#L134) | Map a non-`Complete` `StopReason` to its `RunEnd` and to the output used when there's no text (`[stopped: max_tokens]` / `refusal` / `filtered`). | Keeps the stop rule in one place. |
| [`decide`](../src/agent.cpp#L88) | Runs the gate; no gate → allow; a throwing gate → `deny("tool gate failed")`. | **Fails closed**, and the exception text (possibly internal detail) never reaches the model. |
| [`runTool`](../src/agent.cpp#L102) | Calls `execute`; a thrown `std::exception` → `ToolResult::fatal(e.what())`, anything else → `fatal("unknown exception in tool")`. | Tools must not throw, but a hand-written `Tool` subclass can. Same results as `makeTool`, so the exchange still completes, every call keeps its result, and the run continues (added in `feat/exchange-commits`). Unlike a gate, the exception text **does** reach the model, as with `makeTool`. |

**`runImpl`, step by step** ([source](../src/agent.cpp#L245))

1. **Claim the run slot** with `RunningGuard` ([L247](../src/agent.cpp#L247)). A concurrent run
   throws here; for `runAsync`, the exception surfaces at `future.get()`.
2. **Snapshot tool specs once** from `registry->all()`. The toolset is fixed for the run, so the
   model sees a consistent list and the work isn't redone each iteration.
3. **Start the exchange:** put the user's task (built by `textTask` or the validating `blockTask`)
   in a local list, [`pending`](../src/agent.cpp#L265). Nothing reaches
   memory until an exchange is complete; [`commit`](../src/agent.cpp#L267) copies
   `pending` with one `memory->appendAll` and empties it. Every other way out of the function
   drops `pending`, so memory never holds half an exchange.
4. **Loop** up to `maxIterations` ([L286](../src/agent.cpp#L286)):
   1. **Cancelled?** → return `output = "[cancelled]"`, `completed = false`, `end = Cancelled`.
   2. Record `iterations = i + 1`; call `onStep`.
   3. **Ask the model:** build an `LLMRequest` ([L298](../src/agent.cpp#L298)): the system prompt
      as a `role == "system"` message if it isn't empty, then memory's `context()`, then `pending`;
      the specs, `onToken`, the run's `token`. Call `llm->complete(request)` inside a `try`
      ([L315](../src/agent.cpp#L315)): `LLMError{Cancelled}` → `end = Cancelled`;
      any other exception → rethrown to the caller. Both drop `pending`.
   4. **Cancelled during the call?** ([L327](../src/agent.cpp#L327)) → the response is dropped (not
      stored, no tool runs), `end = Cancelled`. Cancel means "stop acting".
   5. **Stopped for another reason** (`stopReason` not `Complete`, [L337](../src/agent.cpp#L337)) →
      run **none** of its tools (a cut-off call may be half-written). Commit the turn (with the
      task, on the first call) only for `MaxTokens`, and only if it has no tool calls and isn't
      empty, so "continue" works. A refused or filtered exchange is dropped: sent again with every
      later request, it could get those refused too. Set `end` from the reason, return
      `completed = false`. `output` = the response text, else the best answer so far, else the
      `stopMarker`.
   6. **No tool calls → done** ([L359](../src/agent.cpp#L359)): add the assistant answer (with the
      response's `providerContent`) to `pending` and commit; return `completed = true`,
      `end = Answered`.
   7. **Otherwise add the assistant turn *with* its `toolCalls`** to `pending`, even if its text is empty
      ([L375](../src/agent.cpp#L375)) and its `providerContent`. Providers reject a tool result
      whose request is missing from history. Non-empty text is kept as "best answer so far".
   8. **For each tool call** ([L391](../src/agent.cpp#L391)), in request order: `onToolCall`, then
      the checks in this fixed order:
      - the run was cancelled (during an earlier tool or the gate) → `skipped: run cancelled`
        ([L398](../src/agent.cpp#L398)); a tool already running is never interrupted;
      - beyond `maxToolCallsPerTurn` in this response → `skipped: per-turn tool call limit (N) reached`;
      - the run already processed `maxToolCallsPerRun` calls → `skipped: per-run tool call limit (N) reached`;
      - otherwise the call counts against the run budget, and: tool missing →
        `unknown tool '…'` ([L415](../src/agent.cpp#L415)); gate denies → `denied[: reason]`
        ([L419](../src/agent.cpp#L419)); cancelled while the gate was
        deciding → `skipped: run cancelled` ([L424](../src/agent.cpp#L424)); else build a
        `ToolContext` (with the run's cancel token) and `execute` it through `runTool`, which turns a thrown exception into an error result.

      All of these are `FatalError` results. Then `renderObservation` → `capObservation`
      ([L441](../src/agent.cpp#L441)) → `onToolResult` → add to `pending` a `tool` turn carrying
      `toolCallId = call.id` ([L452](../src/agent.cpp#L452)). **Every requested call gets exactly
      one paired result**, skipped and denied ones included: providers reject an unanswered call.
   9. **Commit** the exchange ([L459](../src/agent.cpp#L459)),
      even if the run was cancelled during the tools: those tools may have acted on the world, and
      a model that forgot that could repeat them. If a callback threw before this point, nothing
      from the exchange is stored.
   10. **Cancelled during the tools?** ([L463](../src/agent.cpp#L463)) → `end = Cancelled` now,
      without asking the model again.
5. **Cap reached** (the loop guard against runaway models): `completed = false`, and `output` is the
   last assistant text, or `"[stopped: reached maxIterations]"` if there was none, and
   `end = MaxIterations`. Every finished exchange is already in memory
   ([L472](../src/agent.cpp#L472)). An exhausted per-run budget does **not** end the run: later
   calls are skipped with a message telling the model why, so it can still answer.

```mermaid
flowchart TD
    A[claim run slot] --> B[snapshot tool specs]
    B --> C["pending = [task]"]
    C --> D{i < maxIterations?}
    D -- no --> Z["completed=false<br/>output = last text or sentinel"]
    D -- yes --> E{cancelled?}
    E -- yes --> Y["completed=false<br/>output = [cancelled]"]
    E -- no --> F["onStep; llm.complete([system] + memory + pending)"]
    F -- "throws LLMError (not Cancelled)<br/>or anything else" --> T["rethrow; pending dropped"]
    F --> F2{"cancelled, or stopReason<br/>not Complete?"}
    F2 -- yes --> W["run no tools; commit only a cut-off text turn<br/>completed=false, end says why"]
    F2 -- no --> G{tool calls?}
    G -- no --> X["pending += answer; commit<br/>completed=true"]
    G -- yes --> H["pending += assistant turn + toolCalls"]
    H --> I["for each call: cancelled?, caps, lookup, gate,<br/>runTool, render, cap size, pending += tool turn"]
    I --> J["commit (appendAll)"]
    J --> D
```

**What `RunResult.output` holds**

| Exit | `end` | `completed` | `output` |
|---|---|---|---|
| Model gave a final answer | `Answered` | true | that answer |
| Hit `maxIterations` | `MaxIterations` | false | last non-empty assistant text, else `"[stopped: reached maxIterations]"` |
| Cancelled (loop top, during the model call, `LLMError{Cancelled}`, or during tools) | `Cancelled` | false | `"[cancelled]"` |
| Model cut off / refused / filtered | `MaxTokens` / `Refusal` / `Filtered` | false | response text, else last assistant text, else `"[stopped: max_tokens]"` / `"[stopped: refusal]"` / `"[stopped: filtered]"` |
| Model call failed (`LLMError` of another kind, or any other exception), or a callback threw | — | — | no `RunResult`: the exception reaches the caller, and that exchange is not stored |

**Invariants:** one run at a time; the future owns the state; the transcript round-trips (see
[ARCHITECTURE §5](ARCHITECTURE.md#5-core-invariants-rules-that-must-never-break)).

**Sharp edges**

| Edge | Status |
|---|---|
| The token now reaches the client (`LLMRequest::cancel`), but `MockLLM` ignores it, so a cancel mid-call takes effect when the call returns. Real clients abort the socket. | Known gap → `feat/anthropic-client` (first real client; throws `LLMError{Cancelled}`) |
| `RetryableError` is treated exactly like `FatalError`; nothing retries. | Known gap → `feat/retries-backoff` |
| `ctx.deadline` is never set, so one hung tool freezes the run. | Known gap → `feat/per-tool-timeout` (the single most important gap for ROS2/game use) |
| Tool calls within one turn run sequentially. | Known gap → Phase 4 parallel execution |
| A cancel returns `"[cancelled]"` even if earlier assistant text existed. | Intended for now; could return best-so-far like the cap case |
| An exception thrown by `llm->complete()` propagates out of `run()` / `future.get()`. The guard still releases the slot. | Intended. **Typed (`LLMError`) and the failed exchange is no longer stored since `feat/exchange-commits`** |
| An exception carries no `RunResult`, so a failed run's iteration and tool counts are lost. | Intended for now |
| A failed commit (e.g. a full disk in a future `SqliteMemory`) or a throwing callback can't undo tools that already ran. | Known limit ([spec](specs/2026-12-14-exchange-commits-design.md#known-limits)) |
| A hand-written `Tool` that throws ended the whole run. | **Fixed in `feat/exchange-commits`** (`runTool`: the model sees `ERROR: …`, the run continues) |
| A task with no reply is not stored, so an app that shows chat history from `Memory` won't show an unanswered question. | Intended (a retry would otherwise store it twice); keep unanswered questions in the app |
| Callbacks from `runAsync` run on the worker thread. | Intended; make them thread-safe. The same applies to a tool gate shared between agents. |
| A deny reason is shown to the model verbatim. | Intended; don't put secrets in it (a throwing gate's exception text, by contrast, is never shown) |
| After a cancel, the remaining calls of the current turn are still processed; the cancel takes effect at the next iteration. | **Fixed in `feat/client-contract`** (checked before each call and right after the model returns) |
| A tool ran if the gate said "allow" after the run was cancelled. | **Fixed in `fix/loop-safety`** (cancel is checked again after the gate) |
| Destroying the future from `runAsync` waits for the run to finish. | Known limit of `std::async`; `[[nodiscard]]` catches the ignored result, and cancelling first shortens the wait. Own threads are a parked decision ([CLAUDE.md](../CLAUDE.md), item 6) |
| If the model refuses after some tools have run, the task and those exchanges stay in memory. | Intended: the tools acted. Later requests may still be refused; the caller can `clear()` |
| `withToolGate(nullptr)` is ambiguous between the two overloads. | Intended; to clear a gate, don't set one (or pass `ToolGate{}`) |

**Tests that pin it** (`test_exchange_commits.cpp`, 26 cases): `LLMError` fields and `Usage`
defaults; `MockLLM::fail` order and `requests()`; one case per row of the commit table in the
[spec](specs/2026-12-14-exchange-commits-design.md) (failed first call then retry, failure on the
third call, `LLMError{Cancelled}` early and late, cancel during tools, cut off with text or with a
tool call, throwing callback, non-`LLMError` exception, `maxIterations`), each checking that every
tool call in memory has its result; `LLMError` through `run()` and `future.get()`; throwing tools;
the system prompt (first in every request, never in memory, still sent after `clear()`, absent when
empty, replaced by a second call, before a user's own system message).

**Tests that pin it** (`test_client_contract.cpp`, 11 cases): the request a client receives
(memory, specs, the caller's `onToken`, a copy of the run's token), each stop reason (cut-off text
kept, refused or filtered text dropped, tool calls never run, empty turns not stored, best-answer fallback), cancel during the model
call and between tools (later calls skipped but paired), and `end` on every exit path.

**Tests that pin it** (`test_loop_guards.cpp`, 19 cases): per-turn and per-run caps (paired
results, request order, budget spanning turns, unknown/denied calls counted), default limits,
gate allow/deny/empty reason/fail-closed/replacement, gate invoked only for runnable calls,
cancel-aware gate, cancel while a gate allows, one callback pair per requested call, observation cap (exact marker count,
UTF-8 boundaries, marker-only, unchanged under cap, what memory stores), limit validation, and the
original 5-argument constructor.

**Tests that pin it** (`test_agent.cpp`): "agent runs a tool call then returns the final answer",
"unknown tool yields an error observation but the loop continues", "max-iterations guard stops a
runaway loop", "early stop returns the last assistant text, not a sentinel", "memory records the
assistant tool-call turn and pairs results by id", "assistant tool-call turn is recorded even when
its text is empty", "full-form tool receives a context and typed errors reach the model as ERROR
text", "runAsync returns a future and honors a pre-cancelled token", "overlapping runs on one agent
throw logic_error", "destroying the Agent mid-run is safe; the future completes", "sequential
runAsync calls on one agent both complete".

---

### `include/corvus/agent_builder.h` + `src/agent_builder.cpp` · 104 + 44 lines

**Role.** The public face of the API: fluent construction with fail-fast validation.

| Symbol | What | Why |
|---|---|---|
| `withModel` / `withTool` / `withRegistry` / `withMemory` / `withStrategy` / `withMaxIterations` ([L21](../include/corvus/agent_builder.h#L21)) | Store the setting; return `*this`. | Chaining. `withTool` can be called many times. |
| [`withSystemPrompt(prompt)`](../include/corvus/agent_builder.h#L45) | Store the prompt; a second call replaces the first; `""` means none. | Agent configuration, not conversation: the loop sends it first in every request and never stores it in memory, so `clear()` or trimming can't remove it, and an old saved conversation uses the current prompt (added in `feat/exchange-commits`). |
| `withMaxToolCallsPerTurn` / `withMaxToolCallsPerRun` / `withMaxObservationBytes` ([L56](../include/corvus/agent_builder.h#L56)) | Override one `AgentLimits` field. | Limits are on by default; these tighten or raise them. |
| [`withToolGate(ToolGate)`](../include/corvus/agent_builder.h#L70) / [`withToolGate(SimpleToolGate)`](../include/corvus/agent_builder.h#L74) | Set the optional gate; the simple form is wrapped into the cancel-aware one. A second call replaces the first. | The gate is agent config, not a per-run callback: a safety check passed per run is one forgotten argument away from not running. Overloads resolve by lambda arity, like `makeTool`. |
| [`build()`](../include/corvus/agent_builder.h#L91) → [impl](../src/agent_builder.cpp#L7) | Validate, fill defaults, register tools, construct. | One place where bad configuration is caught, with a clear message, *before* anything runs. |

**`build()` in order**
1. No model → `runtime_error("withModel() is required…")`.
2. Strategy isn't `ToolCalling` → `runtime_error("only Strategy::ToolCalling is implemented…")`.
3. Any limit `< 1` (`maxIterations`, `maxToolCallsPerTurn`, `maxToolCallsPerRun`,
   `maxObservationBytes`) → `runtime_error` naming the limit.
4. Memory and registry default to **fresh local objects** when unset; they are never written back
   to the builder.
5. Register the `withTool` tools with `registerTools`, all or none. If the registry already holds
   *that exact tool object*, it is skipped; a *different* tool under the same name still throws
   `invalid_argument` (anti-shadowing) and leaves the registry unchanged.
6. Construct the `Agent` with the limits, gate and system prompt. Defaults: `ToolCalling`, the
   `AgentLimits` defaults, no gate, no system prompt.

**Why step 4 matters (fixed in PR #2).** Before, the first `build()` stored its default registry in
the builder, and a second `build()` re-registered the same tools into it, which threw. Now each
`build()` without explicit memory/registry gives an **independent** agent.

**Sharp edges**
- `withTool` combined with *your own* registry adds the tools to your registry object, which is
  visible to anyone else sharing it. *Intended*: you passed it in.
- Passing the same memory to two builders makes two agents share one conversation, and they are
  *not* protected from running concurrently (each agent has its own run slot). *Intended*, but be
  careful.

**Tests that pin it:** "build() validates its inputs", "build() twice on one builder yields
independent agents", "default memory is not shared between agents from one builder", "repeated
build() with a shared registry keeps anti-shadowing", "a failed build() leaves a shared registry
unchanged", and in `test_loop_guards.cpp` "build()
rejects limits below 1", "default limits are on: 20 calls in one turn run only 16", "a second
withToolGate replaces the first".

---

### `include/corvus/corvus.h` · 21 lines

The umbrella header: include it once and you have the whole user-facing API. It also defines
`CORVUS_VERSION_MAJOR/MINOR/PATCH` (0.0.1).

- The version macros must equal `project(corvus VERSION …)` in `CMakeLists.txt`. The test
  "CORVUS_VERSION_* macros match the CMake project version" enforces this (added in PR #2).
- The transport headers are deliberately not included (see Part 5).

---

## Part 7 — End-to-end: one `run()`, call by call

[`examples/mock_quickstart.cpp`](../examples/mock_quickstart.cpp) is the whole API in about 30 lines.
Here is everything that happens when it runs.

**Setup**
1. `typedTool<CalcArgs>("calculator", …).field("expression", &CalcArgs::expression, …).run(lambda)`:
   `field()` adds a string entry to the builder's `Schema` and a binder for `CalcArgs::expression`;
   `run()` wraps the lambda (parse → bind → call) in a full-form `makeTool` and returns a
   `FunctionTool`.
2. `mock->callTool("calculator", "{\"expression\":\"2 + 2\"}").reply("2 + 2 = 4")`: two scripted turns.
   The tool call gets id `mock-call-0`.
3. `AgentBuilder().withModel(mock).withTool(calculator).withStrategy(ToolCalling).build()`:
   validation passes; fresh `InMemoryMemory` and `ToolRegistry` are created; `calculator` is
   registered; the `Agent` is constructed.

**`agent.run("What is 2 + 2?", cb)`**

```mermaid
sequenceDiagram
    participant App as mock_quickstart
    participant Agent
    participant Mem as InMemoryMemory
    participant LLM as MockLLM
    participant Reg as ToolRegistry
    participant Tool as FunctionTool(calculator)

    App->>Agent: run("What is 2 + 2?", cb)
    Agent->>Reg: all() → [calculator]  (build specs)
    Note over Agent: pending = [user]
    Note over Agent: iteration 1
    Agent->>Mem: context() → 0 msgs
    Agent->>LLM: complete(request{msgs + pending, specs, token})
    LLM-->>Agent: toolCalls=[calculator {"expression":"2 + 2"}]
    Note over Agent: pending += assistant + toolCalls
    Agent->>App: cb.onToolCall(call)  → prints "-> calling calculator …"
    Agent->>Reg: get("calculator")
    Agent->>Tool: execute(args, ctx)
    Tool-->>Agent: ToolResult::ok("4")
    Note over Agent: pending += tool "4" (toolCallId=mock-call-0)
    Agent->>Mem: appendAll(pending) (user, assistant, tool)
    Note over Agent: iteration 2
    Agent->>Mem: context() → 3 msgs
    Agent->>LLM: complete(request{msgs, specs, token})
    LLM-->>Agent: text="2 + 2 = 4", no toolCalls
    Agent->>Mem: appendAll([assistant "2 + 2 = 4"])
    Agent-->>App: RunResult{output="2 + 2 = 4", iterations=2, completed=true}
```

Memory afterwards holds exactly the four turns in the example table in [Part 1](#part-1--vocabulary).

**What changes in Phase 1.** Replace `withModel(mock)` with
`withModel(anthropic("claude-haiku-4-5-20251001"))`. The builder, tool, and `run` code stay
identical. Two new units join the trace below `LLMClient`: `AnthropicClient` (turns messages and
specs into Anthropic JSON, parses the SSE stream) and `HttplibTransport` (moves the bytes).

---

## Part 8 — Scaffolding and workflows

### `CMakeLists.txt` (root) · 176 lines

| Section | What | Why |
|---|---|---|
| `cmake_minimum_required(VERSION 3.18)` | Minimum CMake. | `FetchContent_Declare(SOURCE_SUBDIR)` is only honored from 3.18. Below that, fetched dependencies would be `add_subdirectory`'d and leak into our install/export set, silently. (Was 3.16 until PR #1's review.) |
| `CORVUS_IS_TOP_LEVEL` | Detects whether corvus is the main project. | Tests default **on** only when top-level, so projects consuming corvus don't build our tests. |
| Options | `CORVUS_BUILD_TESTS`, `CORVUS_BUILD_EXAMPLES` (off), `CORVUS_WITH_LLAMACPP` (reserved, Phase 2), `CORVUS_ENABLE_TLS` (on). | |
| Default `Release` build type | Only when corvus is top-level. | Inside another project, the build type is that project's choice. |
| C++17, extensions off | `-std=c++17`, not `gnu++17`. | Portable code across GCC/Clang/MSVC. |
| FetchContent: cpp-httplib v0.65.0, nlohmann/json v3.11.3 | Release archives pinned by `URL_HASH SHA256=…`; `SOURCE_SUBDIR do-not-configure`; policy CMP0135 set to NEW. | **Hash, not tag:** a git tag can be moved to different code, a hash can't, so a compromised upstream can't silently change what we build. Archives are also faster than git clones. **Sources only:** we never run their CMake, so nothing of theirs enters our install. **Prefixed names** (`corvus_cpp_httplib`, `corvus_nlohmann_json`): FetchContent names are global and the first declaration wins, so a plain `nlohmann_json` would hand us the application's copy. To bump, change the URL's version and replace the hash with the new archive's `sha256sum`. |
| `add_library(corvus …)` + `corvus::corvus` alias | The library target. | The alias gives the same name whether you use `add_subdirectory` or `find_package`. |
| `POSITION_INDEPENDENT_CODE`, `WINDOWS_EXPORT_ALL_SYMBOLS` | Both on. | The first lets a static corvus go into a shared library (ROS2 component, engine plugin). The second makes `BUILD_SHARED_LIBS=ON` usable on Windows; before, the DLL had nothing to link against. |
| `PRIVATE` include dirs for third-party | httplib/json headers visible only to corvus's own `.cpp` files. | **This is where "public headers stay dependency-light" is enforced.** |
| TLS block | If OpenSSL 3.0 or newer is found: define `CORVUS_HAS_TLS`, link SSL/Crypto; otherwise a warning, and https fails at runtime with a clear message. | HTTPS is optional so offline/local builds don't need OpenSSL. cpp-httplib refuses to compile with an older one, so 1.1 now means "no HTTPS" and not a broken build. |
| `WIN32` | Link `ws2_32` (sockets) and `crypt32` (system certs, with TLS). | Required by cpp-httplib on Windows. |
| `APPLE` + TLS | Link `CFNetwork`, `CoreFoundation`, `Security` frameworks. | cpp-httplib v0.65 loads root CAs from the macOS Keychain by default; without these the link fails (broke macOS CI after the v0.65 bump). Kept on because Homebrew OpenSSL may not see the system trust store. |
| Warnings | `/W4` or `-Wall -Wextra -Wpedantic`, on corvus only. | Strict for our code, without imposing it on consumers. |
| Install/export | Install the target + headers, export `corvusTargets` in namespace `corvus::`, generate `corvusConfig.cmake` + a version file (`SameMajorVersion`). | Makes `find_package(corvus)` work after `cmake --install`. |

### `cmake/corvusConfig.cmake.in` · 14 lines

Template for the installed package config. It re-finds `Threads`, and **re-finds OpenSSL if corvus
was built with TLS**. A static library's private dependencies are still needed at the consumer's
final link; without this, `find_package(corvus)` succeeds and the link then fails with cryptic
OpenSSL symbol errors.

### `tests/CMakeLists.txt` · 40 lines and `tests/test_main.cpp` · 2 lines

- doctest v2.4.11 is fetched sources-only (archive pinned by SHA-256, like the root dependencies)
  and wrapped in an `INTERFACE` target, because doctest's own CMake declares a minimum version
  below 3.5, which CMake 4 refuses to process.
- `corvus_tests` is one executable with every test file; `test_main.cpp` only defines
  `DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN`.
- `CORVUS_PROJECT_VERSION` is passed in from CMake for the version-sync test.

### `tests/consumer/` · a project that depends on corvus

A small application and a plugin, built only in CI. It uses corvus both ways: from source (static)
and installed (shared). From source it declares its own `cpp_httplib` and `nlohmann_json` first, and
checks that corvus ignores them and leaves `CMAKE_BUILD_TYPE` alone.

### `examples/CMakeLists.txt` · 4 lines

Builds `mock_quickstart` when `-DCORVUS_BUILD_EXAMPLES=ON`. It runs offline.

### `.github/workflows/ci.yml` · 101 lines

Runs with `permissions: contents: read` (least privilege), and every action is pinned by commit SHA
with the version in a comment. A tag can be moved to different code; a SHA can't.
[`.github/dependabot.yml`](../.github/dependabot.yml) proposes weekly bumps for those pins.

| Job | What | Catches |
|---|---|---|
| `build-test` matrix | Ubuntu/gcc, Ubuntu/clang, macOS/clang, Windows/MSVC; Release; examples on. Also builds `tests/consumer` from source and against an installed shared corvus. | Compiler and platform differences (MSVC is strict about transitive includes). |
| `sanitizers` | Ubuntu, Debug, `-fsanitize=address,undefined`. | Memory errors and undefined behavior. |
| `tsan` | Ubuntu, clang, `-fsanitize=thread`. | Data races. It has real work to do: the `runAsync`, overlap, and destroy-mid-run tests. |

### Repo hygiene files

| File | Purpose | Do contributors need it? |
|---|---|---|
| `.clang-format` | Google base, 4-space indent, 100 columns, left pointer alignment. | Yes: run `clang-format -i` on changed files. |
| `.clang-tidy` | bugprone, cppcoreguidelines, modernize, performance, readability (minus a few noisy checks). | Recommended. |
| `SECURITY.md` | How to report a vulnerability privately (GitHub advisories), response targets, scope, dependency pinning policy. | Read it before reporting a security bug. |
| `.github/dependabot.yml` | Weekly bumps for the SHA-pinned GitHub Actions. Can't see the CMake archive pins, which are bumped by hand. | No. |
| `.gitattributes` | Marks `*.html` as documentation for GitHub's language stats. | No. |
| `.gitignore` | Build output, models, secrets, local AI-tool folders. | No. |
| `ai-agent orchestration architecture.html` | The original long-form vision document. | Background reading only; the specs supersede it. |

### Test suite map (142 cases; 143 on Linux and macOS)

| File | Cases | What it pins |
|---|---|---|
| `test_agent.cpp` | 17 | Loop behavior, transcript shape, builder validation and independence, MockLLM ids, async/cancel/overlap/lifetime |
| `test_loop_guards.cpp` | 19 | Per-turn/per-run caps, tool gate (deny, fail closed, cancel-aware), callbacks per call, observation cap (UTF-8 safe), limit validation, constructor compatibility (see Part 6) |
| `test_client_contract.cpp` | 11 | `LLMRequest` contents, stop reasons (no tools run, what's stored, output), cancel after the model call and between tools, `RunEnd` on every path |
| `test_exchange_commits.cpp` | 26 | `LLMError`, `Usage`, `MockLLM::fail`/`requests`, whole-exchange commits on every exit path (every call paired), errors through `run()`/`future.get()`, throwing tools, system prompt (see Part 6) |
| `test_memory.cpp` | 4 | `appendAll`: order, empty batch, default for append-only subclasses, no half batch seen by a reader thread |
| `test_message_content.cpp` | 10 | Block constructors, `textOf`, block tasks stored in order (binary-safe), validation before anything is stored (`run` and `runAsync`), `providerContent` stored on tool-call and final turns, `MockLLM::respond` ids |
| `test_registry.cpp` | 7 | Register/find/list, all-or-none `registerTools`, duplicate rejection, `Replace`, null rejection, tool-name rule |
| `test_schema.cpp` | 7 | Schema JSON shape and escaping, both `makeTool` forms, never-throw |
| `test_args.cpp` | 6 | `Args` parsing, null-as-absent, strict getters, integer rules |
| `test_typed_tool.cpp` | 10 | Schema derivation, binding, optional/defaults, range checks, both `run` forms, build-time errors, agent loop |
| `test_transport_contract.cpp` | 20 | Mock/real transport contract and input guards (see Part 5) |
| `test_transport_localhost.cpp` | 4 (5) | The real transport on a real socket: no `Expect` wait, early refusal, hang-up mid-upload, signal mask (see Part 5) |
| `test_version.cpp` | 1 | Header version macros equal the CMake version |

### Recipes

**Build and test**
```bash
cmake -S . -B build -DCORVUS_BUILD_EXAMPLES=ON
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

**Add a tool (typed form, the usual choice)**
```cpp
struct WeatherArgs { std::string city; std::optional<int> days; };

auto weather = corvus::typedTool<WeatherArgs>("weather", "Weather forecast for a city.")
    .field("city", &WeatherArgs::city, "city name")
    .field("days", &WeatherArgs::days, "forecast length in days")
    .run([](const WeatherArgs& a) -> std::string { return a.city + ": 31°C, sunny"; });
```
Use the `(const T&, const corvus::ToolContext&) -> corvus::ToolResult` form of `run` to report
retryable errors or honor cancel/deadline.

**Add a tool (raw-string lambda form)**, when you want the JSON text yourself
```cpp
auto weather = corvus::makeTool(
    "weather", "Current weather for a city.",
    corvus::schema().str("city", "city name"),
    [](const std::string& args, const corvus::ToolContext& ctx) -> corvus::ToolResult {
        if (ctx.cancel.cancelled()) return {corvus::ToolResult::Status::Cancelled, ""};
        // ... call your service; on a transient failure:
        // return corvus::ToolResult::retryable("service busy");
        return corvus::ToolResult::ok("31°C, sunny");
    });
```

**Add a tool (subclass form)**, for tools with state. Implement `name`, `description`,
`inputSchema`, `execute`, and **catch everything inside `execute`**, so you choose the message the
model sees. Since `feat/exchange-commits` the loop turns an escaped exception into
`ERROR: <what()>` instead of ending the run, so keep secrets out of exception text.

**Add a test with MockLLM**
```cpp
TEST_CASE("my tool is called and its result reaches the model") {
    auto mock = std::make_shared<corvus::MockLLM>();
    mock->callTool("weather", R"({"city":"Pune"})").reply("It's sunny.");
    auto agent = corvus::AgentBuilder().withModel(mock).withTool(weather).build();
    std::string seen;
    corvus::AgentCallbacks cb;
    cb.onToolResult = [&](const std::string&, const std::string& obs) { seen = obs; };
    auto res = agent.run("weather in Pune?", cb);
    CHECK(res.completed);
    CHECK(seen == "31°C, sunny");
}
```
Add the file to `tests/CMakeLists.txt` if it's new.

**Add an `LLMClient` backend.** Implement `name()` and `complete(const LLMRequest&)`: pass
`request.cancel` to the transport, map the provider's stop field to `stopReason`, and store the
turn in `providerContent` if the provider needs it back; take an `HttpTransportPtr`
(default `defaultHttpTransport()`), build the provider JSON, POST it, and parse the response or
stream. Fill `usage` from the provider's counts, and report every failure by throwing `LLMError`
with the right `kind` (never with the key or request body in it). Test it entirely with
`MockHttpTransport`, asserting on `requests()`. The full contract is
in the [cloud clients spec](specs/2026-07-15-cloud-clients-design.md).

**Add a `Memory` store or policy.** A *store* implements `append` / `context` / `clear`, and
overrides `appendAll` to write a whole exchange atomically (e.g. one transaction). A *view policy* is a pure
function over the stored history, applying the rules in the
[memory spec](specs/2026-07-04-memory-design.md) §7: keep pinned messages and the in-flight
exchange, never split an assistant tool-call turn from its tool results, and cut in batches (not
one message at a time) so the request prefix stays cacheable.

**PR checklist**
- Branch `feat/…`, `fix/…`, `docs/…`, or `ci/…` from `main`; one coherent change per PR.
- A test with every behavior change; the suite stays offline.
- Changed a public header? Update its comments **and** its entry in this file.
- A merged feature? Add an entry to [HISTORY.md](HISTORY.md).
- CI green on all jobs before squash-merge.

---

## Appendix A — Sharp-edges index

| Edge | Where | Status |
|---|---|---|
| Cancel not passed into `llm->complete()` | [agent.cpp L298](../src/agent.cpp#L298) | **Fixed in `feat/client-contract`** (`LLMRequest::cancel`; socket abort arrives with the first real client) |
| Retryable treated as fatal | [agent.cpp L36](../src/agent.cpp#L36) | Known gap → `feat/retries-backoff` |
| `ToolContext::deadline` never set | [agent.cpp L430](../src/agent.cpp#L430) | Known gap → `feat/per-tool-timeout` |
| Memory unbounded | [memory.h L36](../include/corvus/memory.h#L36) | Known gap → `feat/memory-trim-backstop` |
| Memory writes not atomic per exchange | [agent.cpp L265](../src/agent.cpp#L265) | **Fixed in `feat/exchange-commits`** (`pending` + `Memory::appendAll`) |
| No system prompt | [agent_builder.h L45](../include/corvus/agent_builder.h#L45) | **Fixed in `feat/exchange-commits`** (`withSystemPrompt`, never stored in memory) |
| Model-call failures were untyped exceptions | [llm_client.h L50](../include/corvus/llm_client.h#L50) | **Fixed in `feat/exchange-commits`** (`LLMError` with `kind`) |
| A throwing hand-written `Tool` ended the run | [agent.cpp L102](../src/agent.cpp#L102) | **Fixed in `feat/exchange-commits`** (`runTool`) |
| A failed commit or throwing callback can't undo tools that already ran | [agent.cpp L267](../src/agent.cpp#L267) | Known limit |
| No factories for `Timeout`/`Cancelled` results | [types.h L138](../include/corvus/types.h#L138) | Known gap → `feat/per-tool-timeout` |
| Schema is flat only (so are typed tools) | [schema.h L14](../include/corvus/schema.h#L14) | Known gap (open decision 4) |
| Tool calls in one turn run sequentially | [agent.cpp L391](../src/agent.cpp#L391) | Known gap → Phase 4 |
| MockLLM doesn't record requests | [mock_llm.h L48](../include/corvus/mock_llm.h#L48) | **Fixed in `feat/exchange-commits`** (`requests()`) |
| MockLLM empty queue returns sentinel text | [mock_llm.cpp L59](../src/mock_llm.cpp#L59) | Intended |
| Cancel returns `"[cancelled]"`, not best-so-far | [agent.cpp L287](../src/agent.cpp#L287) | Intended for now |
| No client renders image blocks or `providerContent` yet (only `MockLLM` exists) | [llm_client.h L117](../include/corvus/llm_client.h#L117) | Known gap → `feat/anthropic-client` and later clients |
| Changing a message's portable fields without clearing its `providerContent` sends the old version | [types.h L65](../include/corvus/types.h#L65) | Intended (documented rule; memory policies apply it) |
| Transport headers not in `corvus.h` | [corvus.h](../include/corvus/corvus.h) | Intended |
| No cap on tool calls per turn/run or on observation size | [agent.cpp L391](../src/agent.cpp#L391) | **Fixed in PR #10** (`AgentLimits`, on by default) |
| No way to deny a tool call before it runs (`onToolCall` only observes) | [agent.cpp L419](../src/agent.cpp#L419) | **Fixed in PR #10** (`withToolGate`, fails closed) |
| Cancel takes effect only at the next iteration; remaining calls of the turn still run | [agent.cpp L398](../src/agent.cpp#L398) | **Fixed in `feat/client-contract`** (checked after the model call and before each tool) |
| Cut-off / refused / filtered answers reported as complete; a half-written tool call would run | [agent.cpp L337](../src/agent.cpp#L337) | **Fixed in `feat/client-contract`** (`StopReason`, `RunResult::end`) |
| Any string accepted as a tool name (provider 400 on every request) | [tool_registry.cpp L18](../src/tool_registry.cpp#L18) | **Fixed in `feat/client-contract`** |
| Plain `http://` accepted for any host, so auth headers could go out in cleartext | [httplib_transport.cpp](../src/httplib_transport.cpp#L104) | Known gap → first client PR (keys arrive there) |
| `readTimeout` is per read, with no total deadline; streamed 2xx bodies aren't size-capped here | [http_transport.h L24](../include/corvus/http_transport.h#L24) | Known gap → first client PR (httplib's `set_max_timeout` + an SSE accumulation cap) |
| Header guard was CR/LF-only; URL path unchecked; errors echoed raw URL | [httplib_transport.cpp](../src/httplib_transport.cpp#L52) | **Fixed in PR #7** |
| Dependencies pinned by movable git tag; cpp-httplib v0.18.3 in range of published advisories | [CMakeLists.txt](../CMakeLists.txt#L31) | **Fixed in PR #7** (v0.65.0, SHA-256 pins) |
| A tool could run after a cancel, if the gate then allowed it | [agent.cpp L424](../src/agent.cpp#L424) | **Fixed in `fix/loop-safety`** |
| A refused answer stayed in memory and could get later requests refused | [agent.cpp L337](../src/agent.cpp#L337) | **Fixed in `fix/loop-safety`** |
| A failed `build()` left some tools in a shared registry | [agent_builder.cpp L39](../src/agent_builder.cpp#L39) | **Fixed in `fix/loop-safety`** |
| On Linux and macOS, a server hanging up mid-upload killed the process (`SIGPIPE`) | [httplib_transport.cpp L146](../src/httplib_transport.cpp#L146) | **Fixed in `fix/transport`** (HTTPS path not tested separately) |
| Requests over 1 KB could wait a second for a server that ignores `Expect` | [httplib_transport.cpp L11](../src/httplib_transport.cpp#L11) | **Fixed in `fix/transport`** (still possible above 1 MB) |
| An application's own cpp-httplib could be mixed with ours by the linker | [httplib_transport.cpp L15](../src/httplib_transport.cpp#L15) | **Fixed in `fix/transport`** |
| `build()` twice threw on duplicate tools | [agent_builder.cpp](../src/agent_builder.cpp#L7) | **Fixed in PR #2** |
| MockLLM ids could repeat | [mock_llm.cpp](../src/mock_llm.cpp) | **Fixed in PR #2** |
| Strategy error promised ReAct "in Phase 1" | [agent_builder.cpp](../src/agent_builder.cpp#L7) | **Fixed in PR #2** |
| Version macros could drift from CMake | [corvus.h](../include/corvus/corvus.h) | **Fixed in PR #2** (test) |

## Appendix B — Design patterns → code locations

| Pattern | Location |
|---|---|
| Strategy | [`LLMClient`](../include/corvus/llm_client.h#L102), [`Memory`](../include/corvus/memory.h#L15), [`HttpTransport`](../include/corvus/http_transport.h#L43), [`Strategy`](../include/corvus/strategy.h#L10) |
| Builder | [`AgentBuilder`](../include/corvus/agent_builder.h#L19) |
| Command | [`Tool::execute`](../include/corvus/tool.h#L38) |
| Registry | [`ToolRegistry`](../include/corvus/tool_registry.h#L21) |
| Observer | [`AgentCallbacks`](../include/corvus/agent.h#L22) |
| Template Method | [`Agent::runImpl`](../src/agent.cpp#L245) |
| Adapter | [`FunctionTool`](../include/corvus/tool.h#L49) (a `std::function` adapted to `Tool`) |
| Seam + Test Double | [`MockLLM`](../include/corvus/mock_llm.h#L20), [`MockHttpTransport`](../include/corvus/mock_http_transport.h#L18) |
| RAII guard | [`RunningGuard`](../src/agent.cpp#L16) |
| Handle / shared state | [`Agent::State`](../include/corvus/agent.h#L151) |
| Factory function | [`inMemory()`](../include/corvus/memory.h#L51), [`defaultHttpTransport()`](../include/corvus/http_transport.h#L64), [`makeTool`](../include/corvus/tool.h#L86) |
