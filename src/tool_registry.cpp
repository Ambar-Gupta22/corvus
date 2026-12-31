#include "corvus/tool_registry.h"

#include <cstddef>
#include <stdexcept>

namespace corvus {

namespace {

constexpr std::size_t kMaxToolNameLength = 64;

bool isAsciiLetter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isAsciiDigit(char c) { return c >= '0' && c <= '9'; }

// The tool-name set every target provider accepts: OpenAI allows no dots,
// Gemini needs a letter or '_' first, and 64 is the lowest length limit.
// Throws std::invalid_argument naming the rule that failed.
void checkToolName(const std::string& name) {
    const std::string prefix = "corvus: tool name '" + name + "' ";
    if (name.empty()) {
        throw std::invalid_argument("corvus: tool name is empty");
    }
    if (name.size() > kMaxToolNameLength) {
        throw std::invalid_argument(prefix + "is longer than 64 characters");
    }
    if (!isAsciiLetter(name[0]) && name[0] != '_') {
        throw std::invalid_argument(prefix + "must start with a letter or '_'");
    }
    for (char c : name) {
        if (!isAsciiLetter(c) && !isAsciiDigit(c) && c != '_' && c != '-') {
            throw std::invalid_argument(prefix +
                                        "may contain only letters, digits, '_' and '-'");
        }
    }
}

void checkNotNull(const ToolPtr& tool) {
    if (!tool) {
        throw std::invalid_argument("corvus: registerTool() received a null tool");
    }
}

[[noreturn]] void throwNameTaken(const std::string& name) {
    throw std::invalid_argument("corvus: tool '" + name +
                                "' is already registered — pass OverwritePolicy::Replace to "
                                "replace it deliberately");
}

}  // namespace

void ToolRegistry::registerTool(ToolPtr tool, OverwritePolicy policy) {
    checkNotNull(tool);
    const std::string name = tool->name();
    checkToolName(name);
    std::lock_guard<std::mutex> lock(mutex_);
    if (policy == OverwritePolicy::Error && tools_.count(name) != 0) {
        throwNameTaken(name);
    }
    tools_[name] = std::move(tool);
}

void ToolRegistry::registerTools(const std::vector<ToolPtr>& tools) {
    // name() is user code, so it runs before the lock is taken.
    std::vector<std::string> names;
    names.reserve(tools.size());
    for (const ToolPtr& tool : tools) {
        checkNotNull(tool);
        names.push_back(tool->name());
        checkToolName(names.back());
    }

    // Build the result aside and swap it in, so a throw changes nothing.
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, ToolPtr> next = tools_;
    for (std::size_t i = 0; i < tools.size(); ++i) {
        const auto inserted = next.emplace(names[i], tools[i]);
        if (!inserted.second && inserted.first->second != tools[i]) {
            throwNameTaken(names[i]);
        }
    }
    tools_.swap(next);
}

ToolPtr ToolRegistry::get(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tools_.find(name);
    return it == tools_.end() ? nullptr : it->second;
}

bool ToolRegistry::has(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tools_.find(name) != tools_.end();
}

std::vector<ToolPtr> ToolRegistry::all() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ToolPtr> out;
    out.reserve(tools_.size());
    for (const auto& kv : tools_) {
        out.push_back(kv.second);
    }
    return out;
}

std::size_t ToolRegistry::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tools_.size();
}

}  // namespace corvus
