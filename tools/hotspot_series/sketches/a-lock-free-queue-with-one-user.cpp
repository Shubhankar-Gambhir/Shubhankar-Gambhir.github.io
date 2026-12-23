// Companion to "A Lock-Free Queue With One User". A blocking baseline,
// not an implementation of HotSpot's NonblockingQueue.
// Build: g++ -std=c++17 -O2 -Wall -Wextra -pthread <this file>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

struct Batch {
    std::array<void*, 256> entries;
    std::size_t used = 0;
};

class BatchList {
    std::mutex m_;
    std::condition_variable ready_;
    std::deque<std::unique_ptr<Batch>> batches_;
public:
    void push_batch(std::unique_ptr<Batch> batch) {
        {
            std::lock_guard lock(m_);
            batches_.push_back(std::move(batch));
        }
        ready_.notify_one();
    }
    std::unique_ptr<Batch> pop_batch() {
        std::unique_lock lock(m_);
        ready_.wait(lock, [&] { return !batches_.empty(); });
        auto batch = std::move(batches_.front());
        batches_.pop_front();
        return batch;
    }
};

class ThreadLog {
    BatchList& out_;
    std::unique_ptr<Batch> batch_ = std::make_unique<Batch>();
public:
    explicit ThreadLog(BatchList& out) : out_(out) {}
    void log(void* p) {
        batch_->entries[batch_->used++] = p;
        if (batch_->used == batch_->entries.size()) flush();
    }
    void flush() {
        if (batch_->used != 0)
            out_.push_batch(std::exchange(batch_, std::make_unique<Batch>()));
    }
};

int main() {
    constexpr std::size_t producers = 8, per_thread = 1'000'000;
    constexpr std::size_t total = producers * per_thread;
    constexpr std::size_t capacity = std::tuple_size<decltype(Batch::entries)>::value;
    BatchList batches;
    std::vector<std::size_t> values(total);
    std::vector<unsigned char> seen(total, 0);
    std::size_t received = 0, duplicates = 0, invalid = 0, full = 0, partial = 0;
    std::thread consumer([&] {
        while (auto batch = batches.pop_batch()) {
            if (batch->used == capacity) ++full;
            else if (batch->used == per_thread % capacity) ++partial;
            else ++invalid;
            for (std::size_t i = 0; i < batch->used; ++i) {
                auto id = *static_cast<std::size_t*>(batch->entries[i]);
                if (id >= total) ++invalid;
                else if (seen[id]) ++duplicates;
                else seen[id] = 1;
                ++received;
            }
        }
    });
    std::vector<std::thread> writers;
    for (std::size_t t = 0; t < producers; ++t) {
        writers.emplace_back([&, t] {
            ThreadLog log(batches);
            for (std::size_t i = 0; i < per_thread; ++i) {
                auto id = t * per_thread + i;
                values[id] = id;
                log.log(&values[id]);
            }
            log.flush();
        });
    }
    for (auto& writer : writers) writer.join();
    batches.push_batch(nullptr);  // Only after every producer flushed and joined.
    consumer.join();
    auto missing = std::count(seen.begin(), seen.end(), 0);
    std::printf("received=%zu full=%zu partial=%zu missing=%zu duplicate=%zu invalid=%zu\n",
                received, full, partial, static_cast<std::size_t>(missing), duplicates, invalid);
    return received == total && !missing && !duplicates && !invalid &&
           full == producers * (per_thread / capacity) && partial == producers ? 0 : 1;
}
