---
title: "Your Mutex Doesn't Know It Can Deadlock"
date: 2026-12-22 20:17:00 +0530
categories: [C++, Concurrency]
tags: [concurrency, mutex, deadlock, lock-ordering, threadsanitizer, hotspot, lockdep, debugging, benchmarks, arm]
description: >-
  ThreadSanitizer caught a lock-order inversion in two threads that never ran together.
  A HotSpot-style rank check caught it with just one thread. What each detector needs to
  see, and what the rank check costs on a Xeon.
image:
  path: /assets/img/og/your-mutex-doesnt-know-it-can-deadlock.png
  alt: "Your Mutex Doesn't Know It Can Deadlock"
  hero: false
---

ThreadSanitizer reported a potential deadlock between two threads I'd gone out of my way to run one at a time.

I was working on a talk and had a claim to check before putting it on a slide. I thought ThreadSanitizer (TSan) would miss two paths taking the same locks in opposite orders as long as they never overlapped. Here's the program that proved me wrong:

```cpp
#include <mutex>
#include <thread>

std::mutex a, b;

void good() { std::lock_guard la(a); std::lock_guard lb(b); }   // A, then B
void bad()  { std::lock_guard lb(b); std::lock_guard la(a); }   // B, then A

int main() {
    std::thread(good).join();
    std::thread(bad).join();
}
```

The first `join()` returns before the second thread even exists. Neither thread can get stuck waiting for a lock held by the other. I built it with GCC 13.4.0, `-std=c++17 -O1 -g -pthread -fsanitize=thread`, and got this (addresses and stack traces omitted):

```text
WARNING: ThreadSanitizer: lock-order-inversion (potential deadlock)
  Cycle in lock order graph: M0 => M1 => M0
  Mutex M1 acquired here while holding mutex M0 in thread T1:
  ...
  Mutex M0 acquired here while holding mutex M1 in thread T2:
```

Acquiring B while holding A gives TSan's deadlock detector an edge from A to B. The first thread exits, but the edge survives. When the second thread adds B to A, the graph has a cycle.

## What if the tests run in separate processes?

I gave [the demo](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/locking/examples/abba_demo.cpp) a command-line argument so I could run either path alone. The last column uses a mutex that knows A must come before B.

| Paths run in one process | TSan with `std::mutex` | Checked `ranked_mutex` |
|---|---|---|
| `good` only | Silent | Silent |
| `bad` only | **Silent** | **Aborts** |
| `good`, then `bad` | Reports a cycle | Aborts at `bad` |

Suppose your integration test covers the normal path and a separate test binary exercises error recovery. One takes A then B, the other B then A. You can run both binaries every night for years without showing either process a cycle.

On its own, B then A is a perfectly good order. I called the function `bad` because I'd already decided which order I wanted. TSan can't tell which of the two functions to change. In fact, if you swap the two `join()` lines, `good()` is the one that closes the cycle.

## How HotSpot writes the order down

[HotSpot]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}#hotspots-concurrency-toolkit), the C++ virtual machine inside OpenJDK, assigns ranks to locks. Read three adjacent [definitions in JDK 27](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutexLocker.cpp#L312-L315) and you can see the order: `CompiledIC_lock`, then `VtableStubs_lock`, then `CodeCache_lock`, then `NMethodState_lock`. Each definition names the lock you may already hold. The [macro](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutexLocker.cpp#L192-L199) subtracts one from its rank.

The comment in [`Mutex::check_rank`](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L421-L474) explains which way you're allowed to go:

> if m1 is the lowest ranked mutex that the thread holds and m2 is the mutex the thread is trying to acquire, then deadlock prevention rules require that the rank of m2 be less than the rank of m1.

Follow a chain of threads waiting for locks. If every blocking acquisition obeys the rule, the ranks have to decrease at every step. You can't get back to the lock you started with. HotSpot [checks the rule in debug builds](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.hpp#L146).

For the demo I gave A rank 20 and B rank 10:

```cpp
sync_bench::ranked_mutex a{20, "A"}, b{10, "B"};
```

Run `bad` alone and the wrapper stops before it even tries to lock A:

```text
ranked_mutex: acquiring "A" (rank 20) while holding "B" (rank 10)
```

## Keeping track of what you hold

HotSpot keeps a list of owned locks on its `Thread` object. [My wrapper](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/locking/ranked_mutex.hpp#L53-L119) uses a `thread_local` array with room for sixteen mutex pointers. A seventeenth acquisition aborts. Here's the checked `lock()`:

```cpp
void lock() {
    Held& h = held();
    const ranked_mutex* lowest = nullptr;
    for (int i = 0; i < h.n; ++i)
        if (lowest == nullptr || h.m[i]->_rank < lowest->_rank) lowest = h.m[i];
    if (lowest != nullptr && _rank >= lowest->_rank) {
        std::fprintf(stderr, "ranked_mutex: acquiring \"%s\" (rank %d) while holding \"%s\" (rank %d)\n",
                     _name, _rank, lowest->_name, lowest->_rank);
        std::abort();
    }
    check_capacity(h);
    _m.lock();
    h.m[h.n++] = this;
}
```

Why keep the whole list? Take locks 30, 20 and 10, release 20, then release 10. The next `lock()` needs a rank less than 30. If unlocking 10 simply restored the rank it saw on entry, you'd be checking against 20, a lock you no longer hold. `unlock()` removes the pointer wherever it sits in the array.

Equal ranks fail too. That's useful when you accidentally lock A twice and awkward when you need to move an item between two queues whose mutexes have the same rank.

I made one deliberate departure from HotSpot here. Its [`try_lock()`](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L160-L191) normally checks rank. You have to ask for `try_lock_without_rank_check()` to skip it. My `try_lock()` always skips the check because it never waits. It still records a successful acquisition. If I hold B (10) and successfully try A (20), the next blocking acquisition has to rank lower than 10, even though the last lock I took was 20.

With neither lock held on entry, `std::scoped_lock guard(b, a)` works in the tested libstdc++ 13.4.0 implementation. It can **block** on one mutex, try the other and release the first before retrying. Don't generalize that to a caller already holding a third lock, or to code that spins on `try_lock()` until it succeeds.

## How much did the check cost?

I started with the [producer-consumer queues]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}). `MutexQueue` protects a deque with one mutex. `TwoLockQueue` has separate head and tail locks. Neither nests the locks during push or pop, so the held list starts empty even in the two-lock queue.

The release build was supposed to be the easy comparison. Define `NDEBUG` and the wrapper contains only a `std::mutex`. A test checks that the two types have the same size. That also means you need to agree on `NDEBUG` across translation units that share the wrapper: the checked and release class definitions differ. Here's what GCC 13.4.0 emitted for a `std::lock_guard` around `++x` with the wrapper at `-O3 -DNDEBUG`:

```nasm
with_ranked(sync_bench::ranked_mutex&, int&):
        pushq   %rbp                         # save callee-saved rbp
        movq    %rsi, %rbp                   # rbp = &x
        pushq   %rbx                         # save callee-saved rbx
        movq    %rdi, %rbx                   # rbx = &m (the std::mutex is all there is)
        subq    $8, %rsp                     # keep the stack 16-byte aligned for the call
        call    pthread_mutex_lock           # lock_guard constructor: m.lock()
        testl   %eax, %eax                   # nonzero return means lock() failed
        jne     .L9                          # go throw std::system_error
        addl    $1, 0(%rbp)                  # ++x
        addq    $8, %rsp                     # undo the alignment adjustment
        movq    %rbx, %rdi                   # argument for unlock: &m
        popq    %rbx                         # restore rbx
        popq    %rbp                         # restore rbp
        jmp     pthread_mutex_unlock         # lock_guard destructor, as a tail call
.L9:
        movl    %eax, %edi                   # error code
        call    std::__throw_system_error(int)  # what std::mutex::lock() does on failure
```

Replace the wrapper with `std::mutex` and the instructions match at [`-O3`](https://godbolt.org/z/TP47jqbnT) and again at [`-O2`](https://godbolt.org/z/7h9Gcqabz). That's the whole lock-increment-unlock function. It doesn't tell you whether two queue implementations will run at the same speed.

With checks enabled, my first version tested a lazy-initialization guard on every lock. Removing the default initializer from `int n = 0;` let the `thread_local` list rely on static zero-initialization. The guard disappeared, and the [checked listing](https://godbolt.org/z/E5MoK7a5P) shows what remains.

The queue tables give median nanoseconds per item. `P × C` counts producers and consumers. Release is `-O3 -DNDEBUG`, checked is `-O3` with ranks enabled, and debug is `-Og` without `NDEBUG`. To see what happens when you turn the check on, compare **Release ranked** with **Checked ranked**.

### Xeon Gold 6130

| Queue | P × C | Release plain | Release ranked | Checked ranked | Debug plain | Debug ranked |
|---|---|---:|---:|---:|---:|---:|
| Mutex | 1 × 1 | 233 | 202 | 266 | 305 | 467 |
| Mutex | 4 × 4 | 551 | 635 | 643 | 660 | 822 |
| Mutex | 16 × 16 | 619 | 645 | 716 | 691 | 805 |
| Mutex | 15 × 1 | 335 | 360 | 359 | 401 | 454 |
| TwoLock | 1 × 1 | 981 | 774 | 936 | 916 | 997 |
| TwoLock | 4 × 4 | 1189 | 1009 | 1058 | 1195 | 1101 |
| TwoLock | 16 × 16 | 1292 | 1232 | 1215 | 1322 | 1235 |
| TwoLock | 15 × 1 | 1309 | 1155 | 1182 | 1269 | 1187 |

At 1 × 1 the release wrapper apparently saved `MutexQueue` 31 ns per item. Then I ran five more rounds, alternating configurations. The median of those five medians was 220.36 ns for plain and 338.73 ns for ranked. The wrapper now appeared to **cost** 118 ns, with the check still compiled out.

### Neoverse-N1

I ran the same sweep on two rented 16-core instances. Each cell gives **first / second** in ns per item. At 16 × 16, 32 threads share 16 cores.

| Queue | P × C | Release plain | Release ranked | Checked ranked | Debug plain | Debug ranked |
|---|---|---:|---:|---:|---:|---:|
| Mutex | 1 × 1 | 219 / 215 | 197 / 253 | 200 / 219 | 214 / 209 | 290 / 293 |
| Mutex | 4 × 4 | 447 / 479 | 444 / 432 | 453 / 453 | 473 / 443 | 449 / 478 |
| Mutex | 16 × 16 | 488 / 500 | 560 / 485 | 514 / 512 | 494 / 504 | 533 / 575 |
| Mutex | 15 × 1 | 240 / 250 | 244 / 257 | 265 / 235 | 251 / 254 | 286 / 272 |
| TwoLock | 1 × 1 | 347 / 328 | 375 / 340 | 336 / 369 | 398 / 410 | 373 / 382 |
| TwoLock | 4 × 4 | 506 / 532 | 400 / 436 | 386 / 439 | 550 / 524 | 411 / 412 |
| TwoLock | 16 × 16 | 635 / 691 | 617 / 616 | 651 / 607 | 673 / 685 | 619 / 634 |
| TwoLock | 15 × 1 | 426 / 482 | 406 / 428 | 449 / 401 | 462 / 462 | 447 / 421 |

Take `TwoLockQueue` at 4 × 4. The checked wrapper beat plain `std::mutex` on both machines. Now compare the two *ranked* columns at `-O3`. On the first machine, turning the checks on took the time per item from 400 to 386 ns. On the second it went from 436 to 439 ns.

That difference changed sign in **seven of the eight** workloads. At 15 × 1 in `MutexQueue`, the checks appeared to cost 21 ns per item on one machine and save 22 ns on the other. [I've seen a reversal between rented instances before]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}). These runs don't tell me why it happened, or how much time the rank check itself takes.

### Take the queue away

I timed one thread locking a mutex, incrementing a counter and unlocking. In the nested case it holds an outer mutex for the entire timed loop, so each acquisition has one rank to compare against. Here are nanoseconds per inner lock/unlock pair on the Xeon:

| Build | Plain | Ranked | Plain, nested | Ranked, nested |
|---|---:|---:|---:|---:|
| Release | 25.35 | 25.36 | 25.35 | 25.36 |
| Checked | 25.35 | 30.64 | 25.36 | 29.18 |
| Debug | 29.16 | 34.01 | 29.16 | 34.92 |

In the checked `-O3` build, the wrapper took 5.29 ns more per pair than `std::mutex` with nothing held, and 3.82 ns more with one lock held. That includes recording the acquisition and removing it on unlock. I wouldn't infer that scanning a longer list is cheaper. Those are two different loops, and neither tells you what a contended queue will do.

## Who supplies the missing edge?

Linux [lockdep](https://github.com/torvalds/linux/blob/v6.12/Documentation/locking/lockdep-design.rst) tracks dependencies between lock classes across the running kernel. Two paths can run hours apart. Abseil's [`absl::Mutex`](https://github.com/abseil/abseil-cpp/blob/20260107.1/absl/synchronization/mutex.h#L1293-L1307) can likewise report a cycle in a debug build using its own graph. Both learn from acquisitions that actually happened.

With [Clang 20.1.0's thread safety analysis](https://releases.llvm.org/20.1.0/tools/clang/docs/ThreadSafetyAnalysis.html#acquired-before-acquired-after), you can declare an order using `ACQUIRED_AFTER` on annotated members and catch an inversion without executing it. The ordering support is experimental, under `-Wthread-safety-beta`.

Go back to the error recovery test. The rank check still needs you to make the error happen. What it saves you is arranging for the normal path to run in the same process.

One more place a lock gets taken is easy to miss. Pass a `std::unique_lock<ranked_mutex>` to `std::condition_variable_any::wait` and it unlocks the mutex, then locks it again before returning. If you went to sleep holding two locks, which one did you let go of? The answer determines whether you can take it back.

---

[Companion repository and build commands](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de) · [Benchmark CSVs](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de/results/locking)

Run `make test-locking demo-locking codegen-locking` for the tests and demo. Build the benchmark binaries with `make bench-lock-smoke bench-uncontended-smoke` before running `scripts/run_locking.sh`.

Intel Xeon Gold 6130 at 2.10 GHz, GCC 13.4.0. Both ARM Neoverse-N1 instances used glibc 2.39 and GCC 13.3.0, with different Ubuntu package revisions (`13.3.0-6ubuntu2~24.04.1` and `13.3.0-6ubuntu2~24.04.2`, respectively). I treat gaps under 20% on a single ARM instance as inconclusive.

Benchmarks: `-std=c++17 -Wall -Wextra -pthread -static-libstdc++ -falign-functions=64 -falign-loops=64`, no `-march`. The build flags in the tables differ from the queue series' `-O2`.

Queues: one process per configuration, 1M eight-byte items per producer, one warmup and five timed runs, medians rounded to the nearest ns. Uncontended harness defaults: 2M warmup pairs per mutex type without nesting, then seven runs of 20M pairs per case, median reported.

**Previously:** [Two Commits, One Day: The Queue HotSpot Added and the Queue It Deleted]({% post_url 2026-12-22-two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted %})

**Next:** What happens to the lock order when a thread waits on a condition variable? (coming soon)
