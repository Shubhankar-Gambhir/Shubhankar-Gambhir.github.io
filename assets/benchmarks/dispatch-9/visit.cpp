// Standalone experiment: can an unused alternative change the hot loop?
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <variant>

#ifndef STEPS
#define STEPS 24
#endif

struct FastPath {
    unsigned operator()(unsigned x) const { return x + 1; }
};

struct SlowPath {
#ifdef OUTLINE
    [[gnu::noinline]]
#endif
    unsigned operator()(unsigned x) const {
        // Repeatedly reduce x by one sixteenth, rounding at every step.
        for (int i = 0; i < STEPS; ++i)
            x -= x >> 4;
        return x;
    }
};

using Op = std::variant<FastPath, SlowPath>;
using Batch = std::array<Op, 256>;

// Each visit reads a runtime-selected tag. No per-visit timing, no volatile
// stores and no compiler barrier in the loop. The result feeds the next call.
extern "C" [[gnu::noinline]] unsigned run(const Batch& ops, unsigned n, unsigned x) {
    for (unsigned i = 0; i < n; ++i)
        x = std::visit([x](const auto& f) { return f(x); }, ops[i & 255]);
    return x;
}

int main(int argc, char** argv) {
    if (argc != 2 || (std::strcmp(argv[1], "hot") && std::strcmp(argv[1], "slow")))
        return 2;
    Batch ops;
    const bool slow = !std::strcmp(argv[1], "slow");
    if (slow) for (auto& op : ops) op.emplace<SlowPath>();
    constexpr unsigned seed = 1234567, warmup = 1000000, calls = 100000000;
    if (slow) { // Separate correctness check only. No slow calls in a hot process.
        std::printf("%u\n", run(ops, 1, seed));
        return 0;
    }
    auto x = run(ops, warmup, seed);
    if (x != seed + warmup) return 3;
    const auto begin = std::chrono::steady_clock::now();
    x = run(ops, calls, x);
    const auto elapsed = std::chrono::steady_clock::now() - begin;
    if (x != seed + warmup + calls) return 4;
    std::printf("%.5f %u\n", std::chrono::duration<double, std::nano>(elapsed).count() / calls, x);
}
