#include <doctest/doctest.h>

#include <atomic>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "corvus/memory.h"

using namespace corvus;

namespace {

Message msg(std::string role, std::string content) {
    Message m;
    m.role = std::move(role);
    m.content = std::move(content);
    return m;
}

}  // namespace

// ---- Memory::appendAll ---------------------------------------------------------------------

TEST_CASE("appendAll: InMemoryMemory keeps the order and adds after existing messages") {
    InMemoryMemory memory;
    memory.append(msg("user", "first"));
    memory.appendAll({msg("assistant", "second"), msg("user", "third"), msg("assistant", "fourth")});

    const auto ctx = memory.context();
    REQUIRE(ctx.size() == 4);
    CHECK(ctx[0].content == "first");
    CHECK(ctx[1].content == "second");
    CHECK(ctx[2].content == "third");
    CHECK(ctx[3].content == "fourth");
    CHECK(ctx[1].role == "assistant");
}

TEST_CASE("appendAll: an empty batch changes nothing") {
    InMemoryMemory memory;
    memory.append(msg("user", "only"));
    memory.appendAll({});
    const auto ctx = memory.context();
    REQUIRE(ctx.size() == 1);
    CHECK(ctx[0].content == "only");
}

TEST_CASE("appendAll: a subclass with only append gets the default, one append per message") {
    // Written against the old three-method interface: it must still compile and work.
    struct Recording : Memory {
        std::vector<std::string> appended;
        void append(const Message& message) override { appended.push_back(message.content); }
        std::vector<Message> context() const override { return {}; }
        void clear() override { appended.clear(); }
    };

    Recording memory;
    memory.appendAll({msg("user", "a"), msg("assistant", "b"), msg("tool", "c")});
    CHECK(memory.appended == std::vector<std::string>{"a", "b", "c"});

    memory.appendAll({});
    CHECK(memory.appended.size() == 3);
}

TEST_CASE("appendAll: a reader thread never sees half a batch") {
    InMemoryMemory memory;
    std::atomic<bool> done{false};
    std::atomic<int> oddSizesSeen{0};

    std::thread reader([&] {
        while (!done.load()) {
            if (memory.context().size() % 2 != 0) {
                ++oddSizesSeen;
            }
        }
    });

    for (int i = 0; i < 500; ++i) {
        memory.appendAll({msg("assistant", "call"), msg("tool", "result")});
    }
    done = true;
    reader.join();

    CHECK(oddSizesSeen.load() == 0);
    CHECK(memory.context().size() == 1000);
}
