#pragma once

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "corvus/tool.h"

namespace corvus {

// What registerTool() does when a tool with the same name already exists.
// Default is Error: silently replacing a tool by name is how a malicious or
// misconfigured tool shadows a trusted one, so replacement must be explicit.
enum class OverwritePolicy { Error, Replace };

// ToolRegistry — thread-safe home for every tool, regardless of source
// (built-in, user-defined C++, or MCP-adapted). The agent queries it to build
// the tool specs it hands to the model.
// Every member function is safe to call concurrently (one internal mutex).
class ToolRegistry {
public:
    // Adds `tool` under tool->name(). Throws std::invalid_argument if `tool`
    // is null, if the name is taken and `policy` is Error, or if the name is
    // not one every provider accepts: a letter or '_' first, then letters,
    // digits, '_' or '-', at most 64 characters (^[A-Za-z_][A-Za-z0-9_-]{0,63}$).
    // Checking here turns a 400 on every request into an error at startup.
    void registerTool(ToolPtr tool, OverwritePolicy policy = OverwritePolicy::Error);

    // Adds every tool, or none: if one is null or its name is invalid or taken
    // by a different tool, throws std::invalid_argument and changes nothing.
    // A tool object that is already registered is accepted and left in place.
    void registerTools(const std::vector<ToolPtr>& tools);

    // The tool registered under `name`, or nullptr if there is none.
    ToolPtr get(const std::string& name) const;
    bool has(const std::string& name) const;
    // Snapshot copy of every tool, ordered by name (deterministic spec order).
    std::vector<ToolPtr> all() const;
    std::size_t size() const;

private:
    mutable std::mutex mutex_;
    std::map<std::string, ToolPtr> tools_;
};

using ToolRegistryPtr = std::shared_ptr<ToolRegistry>;

}  // namespace corvus
