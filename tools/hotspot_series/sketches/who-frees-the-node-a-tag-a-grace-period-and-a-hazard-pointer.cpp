// C++17 teaching example for "Who Frees the Node?". Build on Linux with:
// g++ -std=c++17 -O2 -Wall -Wextra -pthread <this file>
// Each worker owns one distinct slot for the duration of its thread.
// Push fresh nodes only. After a pop, leave next unchanged and retire that
// node exactly once on the same worker. Never put it back on the stack.
// This is not a general lock-free library: new, delete and vector may block.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <thread>
#include <vector>

template<class T, std::size_t N>
class HazardStack {
    struct Worker {
        std::atomic<T*> hazard{nullptr};
        std::vector<T*> retired;
    };
    std::array<Worker, N> workers_;
    std::atomic<T*> head_{nullptr};
    friend bool check_deferred_reclamation();  // Simulate a paused reader in the test.

public:
    void push(T* fresh) {
        fresh->next = head_.load();
        while (!head_.compare_exchange_weak(fresh->next, fresh)) {}
    }

    T* pop(std::size_t me) {
        auto& hazard = workers_[me].hazard;
        for (;;) {
            T* p = head_.load();
            hazard.store(p);
            if (!p) return nullptr;               // also clears any previous hazard
            T* current = head_.load();
            if (current != p) continue;           // validate before dereferencing
            T* next = current->next;
            if (head_.compare_exchange_strong(current, next)) {
                hazard.store(nullptr);
                return current;                   // caller must retire, not delete
            }
        }
    }

    void retire(std::size_t me, T* p) {
        auto& pending = workers_[me].retired;
        pending.push_back(p);
        if (pending.size() < 8 * N) return;

        // Every unlink in this batch precedes the scan in the seq_cst order.
        // HotSpot's relaxed unlink needs an explicit fence here (JDK-8391060).
        std::array<T*, N> snapshot;
        for (std::size_t i = 0; i < N; ++i)
            snapshot[i] = workers_[i].hazard.load();
        std::size_t kept = 0;
        for (T* node : pending) {
            if (std::find(snapshot.begin(), snapshot.end(), node) != snapshot.end())
                pending[kept++] = node;
            else
                delete node;
        }
        pending.resize(kept);
    }

    // Only after all worker threads have joined.
    ~HazardStack() {
        for (auto& worker : workers_)
            for (T* node : worker.retired) delete node;
        T* p = head_.load();
        while (p) {
            T* next = p->next;
            delete p;
            p = next;
        }
    }
};

struct Node {
    Node* next;
    std::size_t id;
    static std::atomic<std::size_t> destroyed;
    ~Node() { ++destroyed; }
};
std::atomic<std::size_t> Node::destroyed{0};

// Step through both roles on one thread so the scan cannot miss the test window.
bool check_deferred_reclamation() {
    HazardStack<Node, 2> stack;
    Node* first = new Node{nullptr, 0};
    stack.push(first);
    stack.workers_[0].hazard.store(first);  // Reader 0 pauses after validation.
    for (std::size_t i = 0; i < 31; ++i) {
        if (i != 0) stack.push(new Node{nullptr, i});
        Node* p = stack.pop(1);
        if (!p || p->id != i) return false;
        stack.retire(1, p);
        if (i == 15) {
            const auto& pending = stack.workers_[1].retired;
            if (Node::destroyed.load() != 15 || pending.size() != 1 || pending[0] != first)
                return false;
            stack.workers_[0].hazard.store(nullptr);
        }
    }
    // One survivor plus 15 new retirements triggered a second scan.
    return Node::destroyed.load() == 31 && stack.workers_[1].retired.empty();
}

int main() {
    if (!check_deferred_reclamation()) {
        std::fprintf(stderr, "Deferred reclamation check failed\n");
        return 1;
    }
    std::puts("Protected node retained on first scan and reclaimed on second scan");
    Node::destroyed.store(0);
    constexpr std::size_t workers = 4, pairs = 125'000;
    constexpr std::size_t total = workers * pairs;
    std::array<std::vector<std::size_t>, workers> popped;
    std::atomic<std::size_t> ready{0};
    std::atomic<bool> start{false};
    {
        HazardStack<Node, workers> stack;
        std::array<std::thread, workers> threads;
        for (std::size_t i = 0; i < workers; ++i) {
            threads[i] = std::thread([&, i] {
                popped[i].reserve(pairs);
                ++ready;
                while (!start.load()) std::this_thread::yield();
                for (std::size_t j = 0; j < pairs; ++j) {
                    stack.push(new Node{nullptr, i * pairs + j});
                    Node* p = stack.pop(i);
                    if (!p) return; // missing IDs fail the check after join
                    popped[i].push_back(p->id);
                    stack.retire(i, p);
                }
            });
        }
        while (ready.load() != workers) std::this_thread::yield();
        start.store(true);
        for (auto& t : threads) t.join();
        if (stack.pop(0) != nullptr) return 1;
    }
    std::vector<bool> seen(total);
    std::size_t unique = 0;
    for (const auto& ids : popped) {
        for (auto id : ids) {
            if (id >= total || seen[id]) return 1;
            seen[id] = true;
            ++unique;
        }
    }
    std::printf("unique=%zu destroyed=%zu expected=%zu\n", unique, Node::destroyed.load(), total);
    return unique == total && Node::destroyed.load() == total ? 0 : 1;
}
