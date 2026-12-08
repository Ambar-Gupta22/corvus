#include <doctest/doctest.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "corvus/agent_builder.h"
#include "corvus/mock_llm.h"
#include "corvus/tool.h"

using namespace corvus;

namespace {

ToolPtr echoTool() {
    return makeTool("echo", "echoes its arguments", "{}",
                    [](const std::string& args) -> std::string { return args; });
}

// Bytes a real JPEG/PNG would contain: NUL and 0xFF must survive untouched.
std::string binaryBytes() {
    std::string bytes = "\xFF\xD8\xFF";
    bytes.push_back('\0');
    bytes += "mid";
    bytes.push_back('\0');
    bytes += "\xFF\xD9";
    return bytes;
}

ProviderContent sealed(std::string json) {
    ProviderContent pc;
    pc.format = "test-format";
    pc.json = std::move(json);
    return pc;
}

}  // namespace

TEST_CASE("message: new fields default empty and old aggregate init still compiles") {
    Message m{"user", "hi"};
    CHECK(m.role == "user");
    CHECK(m.content == "hi");
    CHECK(m.blocks.empty());
    CHECK(m.providerContent.empty());
    CHECK(m.providerContent.json.empty());

    LLMResponse r;
    CHECK(r.providerContent.empty());
}

TEST_CASE("content blocks: constructors set kind and fields") {
    ContentBlock t = textBlock("question");
    CHECK(t.kind == ContentBlock::Kind::Text);
    CHECK(t.text == "question");
    CHECK(t.data.empty());

    ContentBlock i = imageBlock(binaryBytes(), "image/png");
    CHECK(i.kind == ContentBlock::Kind::Image);
    CHECK(i.data == binaryBytes());
    CHECK(i.mediaType == "image/png");
    CHECK(i.text.empty());
}

TEST_CASE("textOf: content, text blocks joined, images skipped, empty") {
    SUBCASE("content only") {
        Message m{"user", "plain"};
        CHECK(textOf(m) == "plain");
    }
    SUBCASE("blocks only") {
        Message m;
        m.role = "user";
        m.blocks = {textBlock("first"), imageBlock("x", "image/jpeg"), textBlock("second")};
        CHECK(textOf(m) == "first\nsecond");
    }
    SUBCASE("image only") {
        Message m;
        m.blocks = {imageBlock("x", "image/jpeg")};
        CHECK(textOf(m).empty());
    }
    SUBCASE("empty message") { CHECK(textOf(Message{}).empty()); }
}

TEST_CASE("block task: stored as one user message with blocks in order") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->reply("yes");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.run({imageBlock(binaryBytes(), "image/png"), textBlock("clear?")});

    CHECK(res.completed);
    CHECK(res.output == "yes");
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[0].role == "user");
    CHECK(ctx[0].content.empty());
    REQUIRE(ctx[0].blocks.size() == 2);
    CHECK(ctx[0].blocks[0].kind == ContentBlock::Kind::Image);
    CHECK(ctx[0].blocks[0].data == binaryBytes());  // binary-safe: NUL and 0xFF kept
    CHECK(ctx[0].blocks[0].data.size() == binaryBytes().size());
    CHECK(ctx[0].blocks[0].mediaType == "image/png");
    CHECK(ctx[0].blocks[1].kind == ContentBlock::Kind::Text);
    CHECK(ctx[0].blocks[1].text == "clear?");
}

TEST_CASE("block task: every supported media type and an empty text block are accepted") {
    for (const char* type : {"image/jpeg", "image/png", "image/gif", "image/webp"}) {
        auto mock = std::make_shared<MockLLM>();
        mock->reply("ok");
        auto agent = AgentBuilder().withModel(mock).build();
        CHECK(agent.run({imageBlock("x", type), textBlock("")}).completed);
    }
}

TEST_CASE("block task: runAsync stores the same message") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->reply("done");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    RunResult res = agent.runAsync({textBlock("a"), imageBlock("img", "image/webp")}).get();

    CHECK(res.completed);
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    REQUIRE(ctx[0].blocks.size() == 2);
    CHECK(ctx[0].blocks[0].text == "a");
    CHECK(ctx[0].blocks[1].mediaType == "image/webp");
}

TEST_CASE("block task: invalid tasks throw before anything is stored or sent") {
    std::vector<ContentBlock> bad;
    SUBCASE("empty list") {}
    SUBCASE("image without data") { bad = {imageBlock("", "image/png")}; }
    SUBCASE("unsupported media type") { bad = {imageBlock("x", "image/bmp")}; }
    SUBCASE("missing media type") { bad = {textBlock("q"), imageBlock("x", "")}; }

    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->reply("never");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();
    int steps = 0;
    AgentCallbacks cb;
    cb.onStep = [&](int) { ++steps; };

    CHECK_THROWS_AS(agent.run(bad, cb), std::invalid_argument);
    CHECK(memory->context().empty());
    CHECK(steps == 0);  // the model was never called

    auto future = agent.runAsync(bad, CancelToken{}, cb);
    CHECK_THROWS_AS(future.get(), std::invalid_argument);
    CHECK(memory->context().empty());
    CHECK(steps == 0);

    // The agent is still usable: a failed validation releases nothing it held.
    CHECK(agent.run("hi").output == "never");
}

TEST_CASE("text task: string path unchanged, no blocks") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();
    mock->reply("hello");
    auto agent = AgentBuilder().withModel(mock).withMemory(memory).build();

    agent.run("hi");

    auto ctx = memory->context();
    REQUIRE(ctx.size() == 2);
    CHECK(ctx[0].content == "hi");
    CHECK(ctx[0].blocks.empty());
    CHECK(ctx[1].providerContent.empty());  // MockLLM.reply carries none
}

TEST_CASE("provider content: stored verbatim on tool-call and final assistant turns") {
    auto memory = inMemory();
    auto mock = std::make_shared<MockLLM>();

    LLMResponse toolTurn;
    toolTurn.text = "checking";
    toolTurn.toolCalls.push_back(ToolCall{"", "echo", R"({"x":1})"});
    toolTurn.providerContent =
        sealed(R"([{"type":"thinking","signature":"s1"},{"type":"tool_use"}])");
    LLMResponse finalTurn;
    finalTurn.text = "done";
    finalTurn.providerContent = sealed(R"([{"type":"text","text":"done"}])");
    mock->respond(toolTurn).respond(finalTurn);

    auto agent = AgentBuilder().withModel(mock).withTool(echoTool()).withMemory(memory).build();
    RunResult res = agent.run("go");

    CHECK(res.completed);
    CHECK(res.output == "done");
    auto ctx = memory->context();
    REQUIRE(ctx.size() == 4);  // user, assistant(tool call), tool, final assistant
    CHECK(ctx[1].role == "assistant");
    CHECK(ctx[1].content == "checking");  // portable fields still filled
    REQUIRE(ctx[1].toolCalls.size() == 1);
    CHECK(ctx[1].providerContent.format == "test-format");
    CHECK(ctx[1].providerContent.json ==
          R"([{"type":"thinking","signature":"s1"},{"type":"tool_use"}])");
    CHECK(ctx[2].role == "tool");
    CHECK(ctx[2].providerContent.empty());
    CHECK(ctx[3].providerContent.json == R"([{"type":"text","text":"done"}])");
}

TEST_CASE("MockLLM::respond fills only missing tool-call ids, uniquely") {
    MockLLM mock;
    LLMResponse r;
    r.toolCalls.push_back(ToolCall{"", "a", "{}"});
    r.toolCalls.push_back(ToolCall{"given-id", "b", "{}"});
    r.toolCalls.push_back(ToolCall{"", "c", "{}"});
    mock.respond(r).callTool("d", "{}");

    LLMResponse first = mock.complete({}, {});
    REQUIRE(first.toolCalls.size() == 3);
    CHECK_FALSE(first.toolCalls[0].id.empty());
    CHECK(first.toolCalls[1].id == "given-id");
    CHECK_FALSE(first.toolCalls[2].id.empty());
    CHECK(first.toolCalls[0].id != first.toolCalls[2].id);

    LLMResponse second = mock.complete({}, {});
    REQUIRE(second.toolCalls.size() == 1);
    CHECK(second.toolCalls[0].id != first.toolCalls[0].id);
    CHECK(second.toolCalls[0].id != first.toolCalls[2].id);
}
