#pragma once

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace corvus {

// Shared value types used across the tool, memory, and client interfaces.
// Kept in one dependency-light header so tool.h / memory.h / llm_client.h
// never need to include each other.

// A tool invocation the model asked for.
struct ToolCall {
    std::string id;         // provider-assigned id (echoed back with the result)
    std::string name;       // tool name
    std::string arguments;  // JSON object string
};

// One part of a multi-part message body (Message::blocks). A flat struct: read
// the fields that match `kind`. More kinds (documents, audio) may be added
// later, so `switch` on `kind` with a `default:` branch.
struct ContentBlock {
    enum class Kind { Text, Image };

    Kind kind = Kind::Text;
    std::string text;       // Kind::Text
    std::string data;       // Kind::Image: raw image bytes (binary-safe), never base64
    std::string mediaType;  // Kind::Image: "image/jpeg" | "image/png" | "image/gif" | "image/webp"
};

inline ContentBlock textBlock(std::string text) {
    ContentBlock b;
    b.kind = ContentBlock::Kind::Text;
    b.text = std::move(text);
    return b;
}

inline ContentBlock imageBlock(std::string bytes, std::string mediaType) {
    ContentBlock b;
    b.kind = ContentBlock::Kind::Image;
    b.data = std::move(bytes);
    b.mediaType = std::move(mediaType);
    return b;
}

// ProviderContent — an opaque copy of an assistant turn exactly as one
// provider sent it (e.g. Claude's content array with its signed thinking
// blocks). Written and read only by the client whose id is in `format`; that
// client sends `json` back verbatim instead of rebuilding the turn from the
// portable fields. Everything else just carries it.
//
// Rules:
//  - Authoritative: code that changes a message's portable fields (content,
//    blocks, toolCalls) must clear its providerContent, or the provider gets
//    the old version. Clearing is always safe: the turn is then rebuilt from
//    the portable fields, without the provider's hidden reasoning.
//  - Transcript rule: if message i is removed or changed, clear
//    providerContent on every message after i (providers bind sealed
//    reasoning to everything before it).
//  - May hold reasoning text: never log it or send it to telemetry.
struct ProviderContent {
    std::string format;  // issuer + wire format, e.g. "anthropic-messages"; empty = none
    std::string json;    // the provider's own representation of this turn, verbatim

    bool empty() const { return format.empty(); }
};

// A single conversation turn kept in agent memory. Carries enough to
// reconstruct the exact provider wire format: an assistant turn keeps the
// tool calls it requested; a tool turn keeps the id it answers.
//
// The body is `content` (one string, the common case) OR `blocks` (several
// parts, e.g. an image and a question) — never both: when `blocks` is
// non-empty, `content` must be empty.
struct Message {
    std::string role;                  // "system" | "user" | "assistant" | "tool"
    std::string content;               // text body when `blocks` is empty
    std::string name;                  // role=="tool": which tool produced this
    std::string toolCallId;            // role=="tool": pairs result with request
    std::vector<ToolCall> toolCalls;   // role=="assistant": calls it requested
    std::vector<ContentBlock> blocks;  // multi-part body, in order (content stays empty)
    ProviderContent providerContent;   // role=="assistant": provider's exact copy, see above
};

// The readable text of a message: `content`, or its text blocks joined with
// '\n' (images skipped). For logging, token estimates and "just the text".
inline std::string textOf(const Message& m) {
    if (m.blocks.empty()) {
        return m.content;
    }
    std::string out;
    bool first = true;
    for (const ContentBlock& b : m.blocks) {
        if (b.kind != ContentBlock::Kind::Text) {
            continue;
        }
        if (!first) {
            out += '\n';
        }
        out += b.text;
        first = false;
    }
    return out;
}

// CancelToken — cooperative cancellation. Copyable; all copies share one
// flag, so the caller can cancel a run from another thread.
class CancelToken {
public:
    void cancel() { flag_->store(true); }
    bool cancelled() const { return flag_->load(); }

private:
    std::shared_ptr<std::atomic<bool>> flag_ = std::make_shared<std::atomic<bool>>(false);
};

// ToolContext — per-call execution context handed to every tool. Tools that
// can block (network, subprocess, disk) must check `cancel` and `deadline`
// cooperatively; C++ cannot force-stop a thread, so ignoring them means a
// timeout can only abandon the call, not reclaim it.
struct ToolContext {
    CancelToken cancel;                                  // observe cooperatively
    std::chrono::steady_clock::time_point deadline{};    // zero = no deadline

    bool expired() const {
        return deadline != std::chrono::steady_clock::time_point{} &&
               std::chrono::steady_clock::now() >= deadline;
    }
};

// ToolResult — what a tool execution produced. The status enum is what the
// agent loop branches on (retry vs give up); the model only ever sees the
// rendered observation text.
struct ToolResult {
    enum class Status { Ok, RetryableError, FatalError, Timeout, Cancelled };

    Status status = Status::Ok;
    std::string content;  // observation text, or the error explanation

    static ToolResult ok(std::string s) { return {Status::Ok, std::move(s)}; }
    static ToolResult retryable(std::string why) { return {Status::RetryableError, std::move(why)}; }
    static ToolResult fatal(std::string why) { return {Status::FatalError, std::move(why)}; }
};

}  // namespace corvus
