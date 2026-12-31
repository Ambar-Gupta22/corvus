#include <doctest/doctest.h>

#include <stdexcept>
#include <string>

#include "corvus/tool.h"
#include "corvus/tool_registry.h"

using namespace corvus;

namespace {
ToolPtr trivial(const std::string& name, const std::string& desc = "desc") {
    return makeTool(name, desc, "{}", [](const std::string&) -> std::string { return "ok"; });
}
}  // namespace

TEST_CASE("registry registers, finds, and lists tools") {
    ToolRegistry reg;
    CHECK(reg.size() == 0);

    reg.registerTool(trivial("a"));
    reg.registerTool(trivial("b"));

    CHECK(reg.size() == 2);
    CHECK(reg.has("a"));
    CHECK(reg.has("b"));
    CHECK_FALSE(reg.has("missing"));
    // Extra parens: keep doctest from trying to stringify a shared_ptr<Tool>.
    CHECK((reg.get("a") != nullptr));
    CHECK((reg.get("missing") == nullptr));
    CHECK(reg.all().size() == 2);
}

TEST_CASE("registering a duplicate name throws by default (no silent shadowing)") {
    ToolRegistry reg;
    reg.registerTool(trivial("dup"));
    CHECK_THROWS(reg.registerTool(trivial("dup")));
    CHECK(reg.size() == 1);
}

TEST_CASE("OverwritePolicy::Replace replaces deliberately") {
    ToolRegistry reg;
    reg.registerTool(trivial("dup", "old"));
    reg.registerTool(trivial("dup", "new"), OverwritePolicy::Replace);

    CHECK(reg.size() == 1);
    CHECK(reg.get("dup")->description() == "new");
}

TEST_CASE("registering a null tool throws") {
    ToolRegistry reg;
    CHECK_THROWS(reg.registerTool(nullptr));
}

TEST_CASE("registerTools adds every tool, or none if one is rejected") {
    ToolRegistry reg;
    const ToolPtr search = trivial("search", "original");
    reg.registerTool(search);

    CHECK_THROWS_AS(reg.registerTools({trivial("delete_file"), trivial("search")}),
                    std::invalid_argument);  // name taken by a different tool
    CHECK_THROWS_AS(reg.registerTools({trivial("delete_file"), trivial("bad name")}),
                    std::invalid_argument);
    CHECK_THROWS_AS(reg.registerTools({trivial("delete_file"), nullptr}), std::invalid_argument);
    CHECK_THROWS_AS(reg.registerTools({trivial("x"), trivial("x")}), std::invalid_argument);
    CHECK(reg.size() == 1);
    CHECK((reg.get("search") == search));

    // The same tool object again is fine: a repeated build() does this.
    reg.registerTools({search, trivial("a"), trivial("b")});
    CHECK(reg.size() == 3);
    reg.registerTools({});
    CHECK(reg.size() == 3);
}

TEST_CASE("tool names every provider accepts register") {
    ToolRegistry reg;
    for (const std::string& name :
         {std::string("calc"), std::string("_x"), std::string("get-weather"),
          std::string("move_to2"), std::string("A"), std::string(64, 'a')}) {
        CAPTURE(name);
        CHECK_NOTHROW(reg.registerTool(trivial(name)));
    }
    CHECK(reg.size() == 6);
}

TEST_CASE("tool names a provider would reject throw at registration") {
    ToolRegistry reg;
    for (const std::string& name :
         {std::string(""), std::string("get weather"), std::string("fs/read"), std::string("a.b"),
          std::string("1tool"), std::string("-x"), std::string("ns:tool"),
          std::string("caf\xC3\xA9"), std::string(65, 'a')}) {
        CAPTURE(name);
        CHECK_THROWS_AS(reg.registerTool(trivial(name)), std::invalid_argument);
    }
    CHECK(reg.size() == 0);
}
