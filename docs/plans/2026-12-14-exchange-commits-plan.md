# Exchange commits — implementation plan

**Spec:** [2026-12-14-exchange-commits-design.md](../specs/2026-12-14-exchange-commits-design.md)
**Delivery:** one branch, `feat/exchange-commits`, one squash-merged PR.

## How to read this plan

Each task is small and follows the same cycle: write a test that fails, write the code that makes it
pass, run every test, commit. The failing test comes first because it proves the test can detect the
problem. Tasks run in order; later ones use what earlier ones add.

| Task | Adds | Needs |
|---|---|---|
| 1 | `LLMError`, `Usage` | — |
| 2 | `Memory::appendAll` | — |
| 3 | `MockLLM::fail`, `MockLLM::requests` | 1 |
| 4 | Buffered commits and `Cancelled` handling in the loop | 1, 2, 3 |
| 5 | A throwing tool becomes an error result | 4 |
| 6 | `withSystemPrompt` | 3, 4 |
| 7 | Docs | 1–6 |
| 8 | Full check and PR | 1–7 |

**Build and run the tests** (from the repo root, Git Bash; `cmake` is not on PATH on this machine):

```bash
CMAKE="C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/Common7/IDE/CommonExtensions/Microsoft/CMake/CMake/bin/cmake.exe"
"$CMAKE" -S . -B build -DCORVUS_BUILD_EXAMPLES=ON
"$CMAKE" --build build --config Release
./build/tests/Release/corvus_tests.exe
```

Run this once before task 1. Expected baseline: 102 test cases, 500 assertions, all passing.

---

## Task 1 — `LLMError` and `Usage`

**Files:** `include/corvus/llm_client.h`, `src/llm_client.cpp` (new), `CMakeLists.txt`,
`tests/test_exchange_commits.cpp` (new), `tests/CMakeLists.txt`

1. Add both new `.cpp` files to their CMake source lists.
2. Write the tests:
   - every field given to `LLMError` comes back unchanged, and `what()` is the message;
   - `providerCode` and `requestId` default to empty;
   - it can be caught as `std::runtime_error`;
   - a default `LLMResponse` has all four `usage` counts at zero.
3. Declare `LLMError` and `Usage` in the header exactly as in spec decisions 4 and 5. Add
   `Usage usage;` as the last field of `LLMResponse`.
4. Define the constructor and the four getters in `src/llm_client.cpp`.
5. Extend the comment on `LLMClient::complete`: failures are reported by throwing `LLMError`, and no
   field may contain the API key or the request body.

**Commit:** `feat: typed LLMError and Usage`

## Task 2 — `Memory::appendAll`

**Files:** `include/corvus/memory.h`, `src/memory.cpp`, `tests/test_memory.cpp` (new),
`tests/CMakeLists.txt`

1. Write the tests:
   - `InMemoryMemory` keeps the order and adds after existing messages;
   - an empty batch changes nothing;
   - a `Memory` subclass that implements only `append`, `context` and `clear` gets the default, which
     calls its `append` once per message, in order;
   - one thread commits 500 pairs while another keeps reading: the size it sees is always even.
2. Declare `appendAll` as in spec decision 1, and override it in `InMemoryMemory`.
3. Implement it:

```cpp
void Memory::appendAll(const std::vector<Message>& messages) {
    for (const Message& message : messages) {
        append(message);
    }
}

void InMemoryMemory::appendAll(const std::vector<Message>& messages) {
    // Everything that can fail (copying, reserving) happens before the stored
    // list changes, so a batch is added whole or not at all.
    static_assert(std::is_nothrow_move_constructible<Message>::value,
                  "moving the batch in must not be able to fail half-way");
    std::vector<Message> batch = messages;
    std::lock_guard<std::mutex> lock(mutex_);
    const std::size_t needed = messages_.size() + batch.size();
    if (needed > messages_.capacity()) {
        // At least double: reserving the exact size on every commit would copy
        // the whole history each time.
        messages_.reserve((std::max)(needed, messages_.capacity() * 2));
    }
    for (Message& message : batch) {
        messages_.push_back(std::move(message));
    }
}
```

If a compiler in CI rejects the `static_assert`, stop and revisit the approach rather than removing
the check.

**Commit:** `feat: Memory::appendAll commits several turns as one unit`

## Task 3 — `MockLLM` can fail and records requests

**Files:** `include/corvus/mock_llm.h`, `src/mock_llm.cpp`, `tests/test_exchange_commits.cpp`

1. Write the tests:
   - `reply("a").fail(error).reply("b")` answers, throws that error, then answers;
   - `requests()` lists all three calls, including the one that threw;
   - a call on an empty queue is recorded too.
2. Change the queue to hold steps, so errors keep their place among replies:

```cpp
struct Step {
    LLMResponse response;
    std::optional<LLMError> error;  // set: complete() throws this instead
};
std::deque<Step> queue_;
std::vector<LLMRequest> requests_;
```

3. `complete()` records the request first, then takes the next step, then throws or answers as today.
   The existing queueing methods keep their signatures.

**Commit:** `feat: MockLLM can fail and records requests`

## Task 4 — Commit whole exchanges

**Files:** `src/agent.cpp`, `include/corvus/agent.h` (comments), `tests/test_exchange_commits.cpp`,
`tests/test_client_contract.cpp`

1. Write one test per row of the table in spec decision 2. The main ones:

| Test | Expected memory |
|---|---|
| First call fails, then the same task is retried | empty, then 2 messages (task stored once) |
| Third call fails after two tool turns | 5 messages: task, then two pairs of call and result |
| First call throws `LLMError{Cancelled}` | empty; `end == Cancelled`, output `[cancelled]` |
| Later call throws `LLMError{Cancelled}` | earlier exchanges only |
| Cancelled while the first of three tools runs | 5 messages: task, reply, three results |
| Cut off with text | task and the partial reply |
| Cut off with a tool call, on the first call and on a later one | nothing new |
| `onToolResult` callback throws | nothing from that exchange |
| A client throws something other than `LLMError` | nothing new; the same exception arrives |

2. Also test that a non-`Cancelled` `LLMError` arrives through `run()` and through `future.get()`, and
   that the agent can run again afterwards.
3. Add a test helper that checks every tool call in memory is followed by its result, and call it in
   all of these tests.
4. Change the three checks in `tests/test_client_contract.cpp` (L126, L150, L206) from `1` to `0`, and
   fix their comments. No other existing test may change.
5. Change `runImpl`:
   - remove the early `memory->append(task)` and start `pending` with the task;
   - build the request from `memory->context()` followed by `pending`;
   - wrap only `llm->complete(request)` in a `try`, returning `endCancelled(i + 1)` for `Cancelled`
     and rethrowing every other `LLMError`;
   - replace each remaining `memory->append(x)` with `pending.push_back(x)`;
   - call `appendAll(pending)` at the three commit points in the spec's loop outline.

```cpp
// Copies the finished exchange into memory. Every other way out of this
// function drops `pending`, so memory never holds half an exchange.
auto commit = [&state, &pending] {
    state->memory->appendAll(pending);
    pending.clear();
};
```

6. Update the `Agent::run` comment: `LLMError` and other exceptions reach the caller, and the failed
   exchange is not stored.

**Commit:** `feat: commit whole exchanges to memory`

## Task 5 — A throwing tool becomes an error result

**Files:** `src/agent.cpp`, `tests/test_exchange_commits.cpp`

1. Write the tests with two hand-written `Tool` subclasses, one throwing `std::runtime_error("boom")`
   and one throwing an `int`. The model sees `ERROR: boom` and `ERROR: unknown exception in tool`, the
   run goes on to its answer, the call counts in `toolCallsExecuted`, and the exchange is stored. Add
   a case where a working tool runs before the broken one: both results are stored.
2. Add a helper beside `decide` and call it where the loop calls `execute` now:

```cpp
// Tools must not throw; makeTool guarantees it, a hand-written Tool may not.
// Same results as makeTool, so the exchange still completes.
ToolResult runTool(Tool& tool, const std::string& args, const ToolContext& ctx) {
    try {
        return tool.execute(args, ctx);
    } catch (const std::exception& e) {
        return ToolResult::fatal(e.what());
    } catch (...) {
        return ToolResult::fatal("unknown exception in tool");
    }
}
```

**Commit:** `fix: a throwing tool no longer ends the run`

## Task 6 — `withSystemPrompt`

**Files:** `include/corvus/agent_builder.h`, `src/agent_builder.cpp`, `include/corvus/agent.h`,
`src/agent.cpp`, `tests/test_exchange_commits.cpp`

1. Write the tests, using `MockLLM::requests()`:
   - the prompt is the first message of every request in a run with a tool call;
   - the first request is the prompt followed by the task;
   - the prompt never appears in `memory->context()`, and is still sent after `clear()`;
   - with no prompt, or an empty one, no system message is sent;
   - calling `withSystemPrompt` twice keeps the second;
   - a system message the user put in memory is sent after the agent's.
2. Add `std::string systemPrompt` to `Agent::State`, and a last parameter
   `std::string systemPrompt = ""` to the limits constructor.
3. Add `withSystemPrompt` to the builder and pass the value through in `build()`.
4. In `runImpl`, put the system message first when the prompt isn't empty.

**Commit:** `feat: system prompt as agent configuration`

## Task 7 — Docs

1. `docs/CODE_TOUR.md`: entries for `LLMError`, `Usage`, `appendAll`, `withSystemPrompt`, `fail` and
   `requests`; the `runImpl` walkthrough; the test table; every `#L` link into a changed file.
   Appendix A: mark "Memory writes not atomic per exchange", "No system prompt" and "MockLLM doesn't
   record requests" as fixed here.
2. `docs/ARCHITECTURE.md`: mark the atomic commits and system prompt row as delivered.
3. `docs/HISTORY.md`: a new entry, including the two behaviour changes: an unanswered task is no
   longer stored, and a throwing tool no longer ends the run.
4. `README.md`: `withSystemPrompt` and catching `LLMError`, stating that the real clients are not
   available yet.
5. `CLAUDE.md`: architecture table, loop summary, test counts.

**Commit:** `docs: exchange commits, LLMError, system prompt`

## Task 8 — Full check and PR

1. Clean Release build and the full test run; run the `mock_quickstart` example. No new compiler
   warnings.
2. Compare the diff with every decision in the spec, and the tests with the decision 2 table.
3. Push, and open the PR with the two behaviour changes near the top of its description.
4. Watch CI: Linux, macOS, Windows, ASan/UBSan and TSan must all pass. The user merges.

## Done when

- All new tests pass, and only the three named checks changed in existing tests.
- No path through the loop leaves a tool call in memory without its result.
- CI is green on every job.
