#include "corvus/agent.h"

#include <cstddef>
#include <iterator>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace corvus {

namespace {

// RAII guard: claims the agent's single-run slot, releases it on every exit
// path (normal return, cancellation, exception).
class RunningGuard {
public:
    explicit RunningGuard(std::atomic<bool>& flag) : flag_(flag) {
        if (flag_.exchange(true)) {
            throw std::logic_error(
                "corvus: this Agent is already running; agents are single-run — "
                "build a second Agent for concurrent tasks");
        }
    }
    ~RunningGuard() { flag_.store(false); }

    RunningGuard(const RunningGuard&) = delete;
    RunningGuard& operator=(const RunningGuard&) = delete;

private:
    std::atomic<bool>& flag_;
};

// Render a tool's typed result into the observation text the model sees.
// The status enum is loop-facing; "ERROR: ..." stays the model-facing shape.
std::string renderObservation(const ToolResult& result) {
    switch (result.status) {
        case ToolResult::Status::Ok:
            return result.content;
        case ToolResult::Status::Timeout:
            return "ERROR: tool timed out" + (result.content.empty() ? "" : ": " + result.content);
        case ToolResult::Status::Cancelled:
            return "ERROR: tool cancelled" + (result.content.empty() ? "" : ": " + result.content);
        case ToolResult::Status::RetryableError:
        case ToolResult::Status::FatalError:
        default:
            return "ERROR: " + result.content;
    }
}

std::string truncationMarker(std::size_t removed) {
    return "\n[...truncated " + std::to_string(removed) + " bytes...]\n";
}

bool isUtf8Continuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

// Cuts an over-cap observation to its head and tail with a marker between,
// because errors and conclusions usually sit at the end of tool output. Cut
// points land on UTF-8 code-point boundaries so the result stays valid UTF-8.
// The result fits in `cap`, except when `cap` can't even hold the marker:
// then it is the marker alone. Returns true if it truncated.
bool capObservation(std::string& s, std::size_t cap) {
    if (s.size() <= cap) {
        return false;
    }
    // The real marker counts fewer removed bytes than s.size(), so its length
    // is at most this one's: budgeting with it keeps the result within cap.
    const std::size_t markerMax = truncationMarker(s.size()).size();
    if (cap <= markerMax) {
        s = truncationMarker(s.size());
        return true;
    }
    const std::size_t budget = cap - markerMax;
    std::size_t headEnd = budget - budget / 2;
    std::size_t tailStart = s.size() - budget / 2;
    while (headEnd > 0 && isUtf8Continuation(s[headEnd])) {
        --headEnd;
    }
    while (tailStart < s.size() && isUtf8Continuation(s[tailStart])) {
        ++tailStart;
    }
    s = s.substr(0, headEnd) + truncationMarker(tailStart - headEnd) + s.substr(tailStart);
    return true;
}

// Runs the gate, failing closed: a throwing gate denies the call, and its
// exception text never reaches the model.
ToolDecision decide(const ToolGate& gate, const ToolCall& call, const CancelToken& token) {
    if (!gate) {
        return ToolDecision::allow();
    }
    try {
        return gate(call, token);
    } catch (...) {
        return ToolDecision::deny("tool gate failed");
    }
}

// Tools must not throw; makeTool guarantees it, a hand-written Tool may not.
// Same results as makeTool, so the exchange still completes and every call
// keeps its paired result.
ToolResult runTool(Tool& tool, const std::string& args, const ToolContext& ctx) {
    try {
        return tool.execute(args, ctx);
    } catch (const std::exception& e) {
        return ToolResult::fatal(e.what());
    } catch (...) {
        return ToolResult::fatal("unknown exception in tool");
    }
}

AgentLimits limitsWithIterations(int maxIterations) {
    AgentLimits limits;
    limits.maxIterations = maxIterations;
    return limits;
}

// How the run ends when the model stops for a reason other than Complete.
RunEnd endFor(StopReason reason) {
    switch (reason) {
        case StopReason::MaxTokens:
            return RunEnd::MaxTokens;
        case StopReason::Refusal:
            return RunEnd::Refusal;
        case StopReason::Filtered:
            return RunEnd::Filtered;
        case StopReason::Complete:
        default:
            return RunEnd::Answered;
    }
}

// RunResult::output when such a stop leaves no text at all.
std::string stopMarker(StopReason reason) {
    switch (reason) {
        case StopReason::MaxTokens:
            return "[stopped: max_tokens]";
        case StopReason::Refusal:
            return "[stopped: refusal]";
        case StopReason::Filtered:
            return "[stopped: filtered]";
        case StopReason::Complete:
        default:
            return "[stopped]";
    }
}

Message textTask(const std::string& task) {
    Message msg;
    msg.role = "user";
    msg.content = task;
    return msg;
}

bool isSupportedImageType(const std::string& mediaType) {
    return mediaType == "image/jpeg" || mediaType == "image/png" || mediaType == "image/gif" ||
           mediaType == "image/webp";
}

// Validates a multi-part task and wraps it in the run's user message. Throws
// std::invalid_argument before anything is stored or sent.
Message blockTask(std::vector<ContentBlock> blocks) {
    if (blocks.empty()) {
        throw std::invalid_argument("corvus: run() received an empty content block list");
    }
    for (std::size_t i = 0; i < blocks.size(); ++i) {
        const ContentBlock& b = blocks[i];
        switch (b.kind) {
            case ContentBlock::Kind::Text:
                break;  // empty text is harmless
            case ContentBlock::Kind::Image:
                if (b.data.empty()) {
                    throw std::invalid_argument("corvus: image block " + std::to_string(i) +
                                                " has no data");
                }
                if (!isSupportedImageType(b.mediaType)) {
                    throw std::invalid_argument(
                        "corvus: image block " + std::to_string(i) + " has media type '" +
                        b.mediaType +
                        "'; supported: image/jpeg, image/png, image/gif, image/webp");
                }
                break;
            default:
                throw std::invalid_argument("corvus: content block " + std::to_string(i) +
                                            " has an unknown kind");
        }
    }
    Message msg;
    msg.role = "user";
    msg.blocks = std::move(blocks);
    return msg;
}

}  // namespace

Agent::Agent(LLMClientPtr llm, ToolRegistryPtr registry, MemoryPtr memory, Strategy strategy,
             int maxIterations)
    : Agent(std::move(llm), std::move(registry), std::move(memory), strategy,
            limitsWithIterations(maxIterations)) {}

Agent::Agent(LLMClientPtr llm, ToolRegistryPtr registry, MemoryPtr memory, Strategy strategy,
             AgentLimits limits, ToolGate gate, std::string systemPrompt)
    : state_(std::make_shared<State>()) {
    state_->llm = std::move(llm);
    state_->registry = std::move(registry);
    state_->memory = std::move(memory);
    state_->strategy = strategy;
    state_->limits = limits;
    state_->gate = std::move(gate);
    state_->systemPrompt = std::move(systemPrompt);
}

RunResult Agent::run(const std::string& task, const AgentCallbacks& callbacks) {
    CancelToken none;
    return runImpl(state_, textTask(task), callbacks, none);
}

std::future<RunResult> Agent::runAsync(const std::string& task, CancelToken token,
                                       AgentCallbacks callbacks) {
    // The lambda captures the shared state by value, so the run owns what it
    // needs: the Agent object may be moved or destroyed while this is in
    // flight. A concurrent-run logic_error surfaces at future.get().
    auto state = state_;
    return std::async(std::launch::async, [state, task, token, callbacks]() {
        return runImpl(state, textTask(task), callbacks, token);
    });
}

RunResult Agent::run(std::vector<ContentBlock> task, const AgentCallbacks& callbacks) {
    CancelToken none;
    return runImpl(state_, blockTask(std::move(task)), callbacks, none);
}

std::future<RunResult> Agent::runAsync(std::vector<ContentBlock> task, CancelToken token,
                                       AgentCallbacks callbacks) {
    // Validation runs on the worker, so a bad task surfaces at future.get()
    // like every other run error.
    auto state = state_;
    return std::async(std::launch::async,
                      [state, task = std::move(task), token, callbacks]() mutable {
                          return runImpl(state, blockTask(std::move(task)), callbacks, token);
                      });
}

RunResult Agent::runImpl(const std::shared_ptr<State>& state, Message task,
                         const AgentCallbacks& callbacks, const CancelToken& token) {
    RunningGuard guard(state->running);

    RunResult result;

    // Snapshot the tool specs once — they don't change mid-run.
    std::vector<ToolSpec> specs;
    for (const auto& tool : state->registry->all()) {
        ToolSpec spec;
        spec.name = tool->name();
        spec.description = tool->description();
        spec.parametersJson = tool->inputSchema();
        specs.push_back(std::move(spec));
    }

    // The exchange in progress: the task (first exchange only), the model's
    // reply and every tool result. It reaches memory in one appendAll once
    // complete; every other way out of this function drops it, so memory
    // never holds half an exchange (e.g. a tool call without its result).
    std::vector<Message> pending;
    pending.push_back(std::move(task));
    auto commit = [&state, &pending] {
        state->memory->appendAll(pending);
        pending.clear();
    };

    // Strategy currently routes through the native tool-calling loop. ReAct /
    // PlanAndExecute specialize this in later phases (builder rejects them
    // until then).
    const AgentLimits& limits = state->limits;
    int callsThisRun = 0;  // processed calls, counted against maxToolCallsPerRun

    auto endCancelled = [&result](int iterations) {
        result.output = "[cancelled]";
        result.iterations = iterations;
        result.completed = false;
        result.end = RunEnd::Cancelled;
        return result;
    };

    for (int i = 0; i < limits.maxIterations; ++i) {
        if (token.cancelled()) {
            return endCancelled(i);
        }

        result.iterations = i + 1;
        if (callbacks.onStep) {
            callbacks.onStep(i + 1);
        }

        // Request = system prompt (agent config, never in memory), then the
        // stored conversation, then the exchange in progress.
        LLMRequest request;
        if (!state->systemPrompt.empty()) {
            Message system;
            system.role = "system";
            system.content = state->systemPrompt;
            request.messages.push_back(std::move(system));
        }
        std::vector<Message> stored = state->memory->context();
        request.messages.insert(request.messages.end(), std::make_move_iterator(stored.begin()),
                                std::make_move_iterator(stored.end()));
        request.messages.insert(request.messages.end(), pending.begin(), pending.end());
        request.tools = specs;
        request.onToken = callbacks.onToken;
        request.cancel = token;  // lets the client abort the request mid-stream
        LLMResponse response;
        try {
            response = state->llm->complete(request);
        } catch (const LLMError& e) {
            // A cancelled call is a normal way to end; every other failure
            // (and any non-LLMError exception) reaches the caller, with this
            // exchange dropped so memory never holds half of it.
            if (e.kind() == LLMError::Kind::Cancelled) {
                return endCancelled(i + 1);
            }
            throw;
        }

        // Cancel means "stop acting": a response that arrives after it is
        // dropped (not stored, none of its tools run).
        if (token.cancelled()) {
            return endCancelled(i + 1);
        }

        // Cut off, refused or filtered: run none of its tools (a cut-off tool
        // call may be half-written) and end the run. A cut-off text-only turn
        // is kept so the user can say "continue"; a turn with tool calls is
        // not, since its calls would have no paired results. A refused or
        // filtered exchange is never kept: sent again with every later
        // request, it could get those declined too.
        if (response.stopReason != StopReason::Complete) {
            const bool hasContent =
                !response.text.empty() || !response.providerContent.empty();
            if (response.stopReason == StopReason::MaxTokens && response.toolCalls.empty() &&
                hasContent) {
                Message partialMsg;
                partialMsg.role = "assistant";
                partialMsg.content = response.text;
                partialMsg.providerContent = response.providerContent;
                pending.push_back(std::move(partialMsg));
                commit();
            }
            if (!response.text.empty()) {
                result.output = response.text;
            } else if (result.output.empty()) {
                result.output = stopMarker(response.stopReason);
            }
            result.completed = false;
            result.end = endFor(response.stopReason);
            return result;
        }

        if (response.toolCalls.empty()) {
            Message finalMsg;
            finalMsg.role = "assistant";
            finalMsg.content = response.text;
            finalMsg.providerContent = response.providerContent;
            pending.push_back(std::move(finalMsg));
            commit();
            result.output = response.text;
            result.completed = true;
            result.end = RunEnd::Answered;
            return result;
        }

        // Always record the assistant turn WITH the tool calls it requested
        // (even if its text is empty) — providers require this turn in the
        // transcript to pair each tool result by id.
        Message assistantMsg;
        assistantMsg.role = "assistant";
        assistantMsg.content = response.text;
        assistantMsg.toolCalls = response.toolCalls;
        // Kept verbatim so the client can send the turn back exactly as
        // received (e.g. Claude's signed thinking blocks).
        assistantMsg.providerContent = response.providerContent;
        pending.push_back(std::move(assistantMsg));
        if (!response.text.empty()) {
            result.output = response.text;  // best answer so far, if we stop early
        }

        // Every requested call gets exactly one paired result, even when it is
        // skipped or denied: providers reject an unanswered tool call. Check
        // order: cancelled -> per-turn cap -> per-run cap -> lookup -> gate ->
        // cancelled again (the gate may have waited) -> execute.
        for (std::size_t k = 0; k < response.toolCalls.size(); ++k) {
            const ToolCall& call = response.toolCalls[k];
            if (callbacks.onToolCall) {
                callbacks.onToolCall(call);
            }

            ToolResult toolResult;
            if (token.cancelled()) {
                // Cancel fired during an earlier tool or the gate: start no
                // more tools (a running one is never interrupted).
                toolResult = ToolResult::fatal("skipped: run cancelled");
                ++result.toolCallsSkipped;
            } else if (k >= static_cast<std::size_t>(limits.maxToolCallsPerTurn)) {
                toolResult = ToolResult::fatal("skipped: per-turn tool call limit (" +
                                               std::to_string(limits.maxToolCallsPerTurn) +
                                               ") reached");
                ++result.toolCallsSkipped;
            } else if (callsThisRun >= limits.maxToolCallsPerRun) {
                toolResult = ToolResult::fatal("skipped: per-run tool call limit (" +
                                               std::to_string(limits.maxToolCallsPerRun) +
                                               ") reached");
                ++result.toolCallsSkipped;
            } else {
                ++callsThisRun;
                ToolPtr tool = state->registry->get(call.name);
                if (!tool) {
                    toolResult = ToolResult::fatal("unknown tool '" + call.name + "'");
                } else {
                    const ToolDecision decision = decide(state->gate, call, token);
                    if (!decision.allowed) {
                        toolResult = ToolResult::fatal(
                            decision.reason.empty() ? "denied" : "denied: " + decision.reason);
                        ++result.toolCallsDenied;
                    } else if (token.cancelled()) {
                        // Cancel fired while the gate was deciding. A gate
                        // that can't see the token may still say "allow".
                        toolResult = ToolResult::fatal("skipped: run cancelled");
                        ++result.toolCallsSkipped;
                    } else {
                        ToolContext ctx;
                        ctx.cancel = token;
                        // ctx.deadline stays unset for now; the per-tool
                        // timeout watchdog stamps it in Phase 1.
                        toolResult = runTool(*tool, call.arguments, ctx);
                        ++result.toolCallsExecuted;
                    }
                }
            }

            std::string observation = renderObservation(toolResult);
            if (capObservation(observation, limits.maxObservationBytes)) {
                ++result.observationsTruncated;
            }
            if (callbacks.onToolResult) {
                callbacks.onToolResult(call.name, observation);
            }

            Message toolMsg;
            toolMsg.role = "tool";
            toolMsg.content = observation;
            toolMsg.name = call.name;
            toolMsg.toolCallId = call.id;  // pairs this result with the request
            pending.push_back(std::move(toolMsg));
        }

        // Every call now has its result. Committed even when cancelled: these
        // tools may have acted on the world, and a model that forgot that
        // could repeat them.
        commit();

        // Cancelled during this turn's tools: end now rather than asking the
        // model again.
        if (token.cancelled()) {
            return endCancelled(i + 1);
        }
    }

    // Reached the iteration cap without a final answer (loop guard).
    result.completed = false;
    result.end = RunEnd::MaxIterations;
    if (result.output.empty()) {
        result.output = "[stopped: reached maxIterations]";
    }
    return result;
}

}  // namespace corvus
