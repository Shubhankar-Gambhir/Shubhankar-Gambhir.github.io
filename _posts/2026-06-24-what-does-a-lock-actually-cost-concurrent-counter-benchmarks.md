---
title: "What Does a Lock Actually Cost? Concurrent Counters in C++"
date: 2026-06-24
categories: [C++, Performance]
tags: [concurrency, mutex, atomic, false-sharing, cache-line, memory-ordering, benchmarks, cpp20, arm, striped-counter]
description: >-
  I timed a mutex, atomics and per-thread counters on x86 and ARM. Sharing a cache line
  between threads' counters made x86 31x slower. seq_cst had no consistent cost.
image:
  path: /assets/img/og/what-does-a-lock-actually-cost-concurrent-counter-benchmarks.png
  alt: "What Does a Lock Actually Cost? Concurrent Counters in C++"
  hero: false
---

I knew a mutex was slower than an atomic, but I'd never had the number: how many nanoseconds slower, and does the gap hold once threads fight over the same cache line, or on a different architecture?

I built four concurrent counter variants in C++17, added three more in C++20, and measured them across thread counts on an Intel Xeon Gold 6130 and an ARM Neoverse-N1. I was sure `seq_cst` would hurt throughput on ARM. When the numbers didn't bear that out, I went to the disassembler.

The companion repo is [on GitHub](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp). Everything here is reproducible with `make bench`.

## The Setup

A concurrent counter is the simplest possible shared mutable state: multiple threads call `increment()`, and after they all finish, `get()` returns the total. It's two methods over a single integer, with nothing else to measure but the synchronization.

The four C++17 variants each pick a different strategy. The mutex version is the obvious baseline:

```cpp
class MutexCounter {
    mutable std::mutex _m;
    int64_t _counter = 0;
public:
    void increment() { std::lock_guard l(_m); _counter++; }
    int64_t get() const { std::lock_guard l(_m); return _counter; }
};
```

The atomic versions differ only in the memory order passed to `fetch_add`:

```cpp
class AtomicCounter {
    std::atomic<int64_t> _counter{0};
public:
    void increment() { _counter.fetch_add(1, std::memory_order_relaxed); }
    int64_t get() const { return _counter.load(std::memory_order_relaxed); }
};
// AtomicSeqCstCounter is identical but uses std::memory_order_seq_cst.
```

The striped counter borrows the idea behind Java's `LongAdder`: instead of one hot integer that every thread fights over, keep an array of cells, send each thread to its own cell, and sum them at the end. Each thread picks a slot once and keeps it. The slot affects speed, never the total. `get()` is exact only after every writer has joined:

```cpp
template <typename T, std::size_t N = 64, bool Align = true>
class StripedCounter {
    struct alignas(Align ? hardware_destructive_interference_size
                         : alignof(T)) Cell { T counter; };
    std::array<Cell, N> _v;
    // each thread is handed a slot once, then reuses it
public:
    void increment() { _v[slot() % N].counter.increment(); }
    int64_t get() const { /* sum every cell */ }
};
```

That `bool Align` template parameter is deliberate. It lets me build the exact same data structure with and without cache-line padding and measure the difference.

The harness creates T threads, pins thread i to CPU i on Linux, releases them all at once through an atomic go-flag, and measures wall-clock time. On this Xeon, consecutive CPU numbers alternate between the two sockets. The ARM machine has 16 cores, so at 32 threads the second 16 run unpinned. Each configuration runs five times after a warmup; I report the median with min and max. After every run a post-run invariant check confirms `get() == threads * iterations`, because a counter that loses updates would still print a plausible time.

### Hardware and Compiler

| | Intel Xeon Gold 6130 | ARM Neoverse-N1 |
|-|---------------------|-----------------|
| Cores | 2x16 (32 physical, 64 with HT) | 16 |
| Clock | 2.10 GHz | -- |
| Architecture | Skylake | ARMv8.2-A |
| Compiler | GCC 11.4.0 | GCC 13.3.0 |
| Flags | `-O2 -march=skylake-avx512` | `-O2` |

## The Uncontended Lock

At one thread there is zero contention. This isolates the cost of the primitive itself.

| Variant | x86 (ns/op) | ARM (ns/op) |
|---------|-------------|-------------|
| MutexCounter | 25.9 | 21.3 |
| AtomicCounter (relaxed) | 8.6 | 5.1 |
| AtomicSeqCstCounter | 8.6 | 5.1 |
| AtomicRefCounter (C++20) | 8.6 | 4.9 |

An uncontended `std::mutex` lock/unlock pair costs 26 ns on x86 and 21 ns on ARM. There's no syscall in that. libstdc++ delegates to glibc's `pthread_mutex_lock`, whose fast path is a single compare-and-swap on the lock word in userspace; the kernel only gets involved when a thread actually has to sleep on contention. The 3x gap to a bare `fetch_add` is real, but 26 ns is still small. If your critical section does any real work, say a hash lookup or a string copy, the lock overhead matters much less. Measure the lock before replacing it.

## The Contention Curve

### x86 Xeon Gold 6130 (ops/sec)

| Variant | 1 | 2 | 4 | 8 | 16 | 32 |
|---------|---|---|---|---|----|----|
| MutexCounter | 38.7M | 6.7M | 5.1M | 7.0M | 6.9M | 6.9M |
| AtomicCounter (relaxed) | 115.8M | 16.1M | 20.8M | 24.4M | 27.0M | 29.1M |
| AtomicSeqCstCounter | 115.8M | 21.1M | 24.2M | 26.7M | 29.4M | 29.2M |

### ARM Neoverse-N1 (ops/sec)

| Variant | 1 | 2 | 4 | 8 | 16 | 32 |
|---------|---|---|---|---|----|----|
| MutexCounter | 47.0M | 13.1M | 9.9M | 9.0M | 9.8M | 9.1M |
| AtomicCounter (relaxed) | 196.2M | 108.5M | 102.9M | 82.6M | 83.5M | 100.7M |
| AtomicSeqCstCounter | 196.8M | 108.2M | 108.7M | 85.8M | 91.5M | 102.2M |

On x86, a second thread cuts the mutex from 38.7M to 6.7M, an 83% loss, and it stays between 5M and 7M from there.

Adding a second thread cost `AtomicCounter` 45% of its throughput on the Neoverse-N1 (196.2M to 108.5M ops/sec), against 86% on the Xeon (115.8M to 16.1M). Part of that gap is placement: the Xeon's two threads were on different sockets. When I reran it with both on one socket, the relaxed atomic got about 37M ops/sec, a loss of 68%.

## relaxed vs seq_cst in a fetch_add Loop

ARM's memory ordering is weaker than x86's, so I expected asking for `seq_cst` to cost extra there. Instead I saw 108.5M ops/sec relaxed and 108.2M sequentially consistent at two threads. The bigger gap was on the Xeon, where `seq_cst` looked faster: 16.1M versus 21.1M. In seven reruns the order flipped, with medians of 20.8M and 18.7M and overlapping ranges, so I read that gap as noise.

On x86 both orders compile to the same instruction ([Compiler Explorer](https://godbolt.org/z/of1MTz4nG)):

```nasm
        lock xaddq  %rax, (counter)   # atomic read-modify-write, full barrier
```

The locked add is a full barrier whichever order you ask for. The two orders still give the compiler different freedom to reorder surrounding operations, but there's no extra instruction here.

On ARM I built with just `-O2`. Ubuntu's GCC 13.3.0 defaults to outline atomics, so each order becomes a call to a runtime-dispatched helper ([Compiler Explorer](https://godbolt.org/z/j57eWPnx8)):

```nasm
_Z17fetch_add_relaxedv:
        mov     x0, 1
        add     x1, x1, :lo12:.LANCHOR0
        bl      __aarch64_ldadd8_relax      # runtime-dispatched relaxed add
_Z17fetch_add_seq_cstv:
        mov     x0, 1
        add     x1, x1, :lo12:.LANCHOR0
        bl      __aarch64_ldadd8_acq_rel    # runtime-dispatched acquire+release add
```

On every call, the helper checks a global flag (`__aarch64_have_lse_atomics`) and branches. On a pre-LSE core it falls back to an exclusive loop: `ldxr` / `stxr` for relaxed, `ldaxr` / `stlxr` (load-acquire-exclusive, store-release-exclusive) for seq_cst. The Neoverse-N1 implements the Large System Extensions, so the branch that actually ran on my hardware is the single-instruction LSE form, which is also what GCC emits directly with `-march=armv8.1-a` ([Compiler Explorer](https://godbolt.org/z/xeMaTerxE)):

```nasm
f_relax:    ldadd    x1, x1, [x0]     # atomic add, no ordering
f_seq_cst:  ldaddal  x1, x1, [x0]     # atomic add, acquire (a) + release (l)
```

The `al` in `ldaddal` matters. Acquire keeps later memory operations from moving before the add; release keeps earlier ones from moving after it. Here each iteration just increments the same counter. There's little independent memory traffic for that ordering to constrain.

What about standalone loads and stores? The same probe shows different instructions for those too ([Compiler Explorer](https://godbolt.org/z/j57eWPnx8)):

```nasm
store relaxed:  str   x0, [x1]    # plain store
store seq_cst:  stlr  x0, [x1]    # store-release
load  relaxed:  ldr   x0, [x0]    # plain load
load  seq_cst:  ldar  x0, [x0]    # load-acquire
```

I didn't time these. Different opcodes alone don't tell you how much throughput changes. For a producer publishing non-atomic data through a flag, correctness comes first: a release store and an acquire load that sees it make the data safe to read. If the flag is the only synchronization, switching both operations to relaxed introduces a data race on the payload.

## The False Sharing Tax

The striped counter exists to dodge the contention curve: give each thread its own cell and the threads stop fighting. But the cells must sit on separate cache lines. Put two cells on the same 64-byte line and two threads that look independent keep passing that line between their cores. This is false sharing, and the `Align` template parameter lets me measure it.

### x86 (ops/sec, 32 threads)

| Variant | Aligned | Unaligned | Penalty |
|---------|---------|-----------|---------|
| Striped\<Atomic\> | 2,459M | 79M | **31x** |
| Striped\<Mutex\> | 1,023M | 49M | **21x** |

### ARM (ops/sec, 32 threads)

| Variant | Aligned | Unaligned | Penalty |
|---------|---------|-----------|---------|
| Striped\<Atomic\> | 2,380M | 397M | **6x** |
| Striped\<Mutex\> | 658M | 215M | **3x** |

On x86 the aligned striped counter sustains 2.5 billion increments per second at 32 threads. The unaligned version, byte-for-byte the same logic minus the `alignas(64)` on the cell, collapses to 79 million.

ARM's penalty is milder, 6x rather than 31x, and I didn't measure why. The unaligned cell gets `alignof(int64_t)`, 8 bytes, on both machines, so eight cells share each 64-byte line either way. (GCC 13 on the Neoverse-N1 reports `std::hardware_destructive_interference_size` as 256 bytes, which changes the *aligned* layout only; it can't explain the unaligned case.) I suspected the Xeon's two sockets, since a contended line has to cross between them. They don't seem to be most of it: at 16 threads, the penalty was about 26x with threads on both sockets and 23x with all of them on one. The ARM run also had 32 threads on 16 cores, so fewer of them were fighting over a line at any instant.

The flip side is the aligned scaling, which is close to linear. Each thread owns its line, so adding a core adds throughput with no cross-core traffic at all: 1,296M ops/sec at 16 threads, 2,459M at 32. That is close to double, for the cost of some padding per cell. Of everything I tried, stripe-and-pad gave the biggest return for the least effort.

## C++20: What Is Worth the Upgrade

Three C++20 features, measured against the C++17 baseline.

### std::atomic_ref: no measurable overhead
{: #stdatomic_ref-zero-overhead }

`AtomicRefCounter` wraps a plain `int64_t` with `std::atomic_ref` instead of declaring a `std::atomic<int64_t>`. At one thread it matched `AtomicCounter` on x86 (8.6 ns) and came within 0.2 ns of it on ARM (4.9 vs 5.1 ns). This is the feature to reach for when you cannot change the storage type itself: a field in a struct that came from a C library, a slice of a memory-mapped region, a member of a class hierarchy you do not own.

There is one ergonomic snag. `atomic_ref<T>` takes a non-const `T&`, so using it inside a `const` method takes either a `mutable` member or a `const_cast`, even if all you do is load.

### atomic::notify_one: not free

`WaitNotifyCounter` calls `_counter.notify_one()` after every `fetch_add`. Nobody is waiting; the point is to price the call itself.

| | x86 (1 thread) | ARM (1 thread) |
|-|----------------|-----------------|
| AtomicCounter | 115.8M ops/s | 196.2M ops/s |
| WaitNotifyCounter | 59.7M ops/s | 81.8M ops/s |
| **Overhead** | **48%** | **58%** |

With nobody waiting, `notify_one` skips the system call. A million calls on the Xeon made three futex calls in the whole process. But for a 64-bit counter, libstdc++ 11 first does a second atomic add, on an internal version number that waiters watch. That extra add is probably most of the cost. In a real producer-consumer you notify only when you have reason to think someone is blocked, or you batch notifications.

### ModernStripedCounter: same speed, cleaner code

The C++20 striped counter uses `atomic_ref` over plain `int64_t` cells rather than wrapping each cell in an atomic class. Performance matches the C++17 version on both platforms; the code loses a wrapper type and reads a little cleaner. Take it if you are already on C++20.

## GCC Version Sweep

Same benchmark, three GCC versions, x86 only.

| Variant (32 threads) | GCC 9 | GCC 11 | GCC 13 |
|---------------------|-------|--------|--------|
| MutexCounter | 4.6M | 6.9M | 5.6M |
| AtomicCounter | 30.5M | 29.1M | 29.0M |
| Striped\<Atomic, aligned\> | 2,535M | 2,459M | 2,405M |

The atomic and striped numbers barely move, and the compiler emits the same `lock xadd` each time.

The mutex row looks like a compiler difference, but it isn't a reliable one. I reran it seven times per compiler, alternating between them:

| MutexCounter rerun (32 threads) | GCC 9 | GCC 11 | GCC 13 |
|---|---|---|---|
| Median | 6.4M | 5.9M | 6.0M |
| Range | 4.7-8.0M | 5.2-8.0M | 5.1-7.3M |

GCC 9 went from the lowest median to the highest, and the ranges almost coincide. With this much variation between runs, I can't rank the compilers.

*Update (December 2026): this section originally credited the mutex difference to the glibc bundled with each compiler. That was wrong: all three builds load the same system glibc, 2.28.*

## The Number I'd Keep

The counter is the first data structure in a synchronization benchmark lab I am building. If I had to keep one number from it, it's the 31x from a missing `alignas`. The compiler says nothing about it, and the slow result looks exactly like ordinary contention.

The next post moves to a concurrent queue, where threads contend on the head and tail instead of a single integer.

---

Companion repo: [github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp)

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake); ARM Neoverse-N1 (16 cores).
Compilers: GCC 11.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-O2`, `-march=skylake-avx512` (x86), C++17 and C++20.
Methodology: 1M iterations per thread, 5 runs after warmup, median reported, synchronized start, post-run invariant check. December 2026 reruns: Xeon only, glibc 2.28, GCC 9.5.0, 11.4.0 and 13.4.0, 0.4M to 2M iterations per thread, one process per sample with its own warmup, median of 7. Assembly captured with `-O2 -S`; ARM LSE forms shown with `-march=armv8.1-a`.

**Next:** [A Deep Dive into Producer-Consumer Queues in C++]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %})
