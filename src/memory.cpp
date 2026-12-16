#include "corvus/memory.h"

#include <algorithm>
#include <cstddef>
#include <type_traits>
#include <utility>

namespace corvus {

void Memory::appendAll(const std::vector<Message>& messages) {
    for (const Message& message : messages) {
        append(message);
    }
}

void InMemoryMemory::append(const Message& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.push_back(message);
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
        // At least double: reserving the exact size on every commit would move
        // the whole history each time.
        messages_.reserve((std::max)(needed, messages_.capacity() * 2));
    }
    for (Message& message : batch) {
        messages_.push_back(std::move(message));
    }
}

std::vector<Message> InMemoryMemory::context() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
}

void InMemoryMemory::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    messages_.clear();
}

MemoryPtr inMemory() { return std::make_shared<InMemoryMemory>(); }

}  // namespace corvus
