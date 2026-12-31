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

I was working on a talk, and one slide was going to say that ThreadSanitizer (TSan) misses two paths taking the same locks in opposite orders as long as they never overlap. It was part of my case for ranking locks the way HotSpot does. Here's the program that proved me wrong:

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

The first `join()` returns before the second thread even exists, so neither thread can get stuck waiting on the other. I built it with GCC 13.4.0, `-std=c++17 -O1 -g -pthread -fsanitize=thread`, and got this (addresses and stack traces omitted):

```text
WARNING: ThreadSanitizer: lock-order-inversion (potential deadlock)
  Cycle in lock order graph: M0 => M1 => M0
  Mutex M1 acquired here while holding mutex M0 in thread T1:
  ...
  Mutex M0 acquired here while holding mutex M1 in thread T2:
```

Locking B while holding A gives TSan an edge from A to B in its lock graph, and that edge stays there after the first thread exits. When the second thread adds one from B to A, there's a cycle, and TSan reports it even though nothing ever hung.

So the claim had to get narrower. TSan does need to see both orders, and it needs to see them in the same process.

## One order at a time

I gave [the demo](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/locking/examples/abba_demo.cpp) a command-line argument so I could run either path alone. The last column uses a mutex that knows A must come before B.

| Paths run in one process | TSan with `std::mutex` | Checked `ranked_mutex` |
|---|---|---|
| `good` only | Silent | Silent |
| `bad` only | **Silent** | **Aborts** |
| `good`, then `bad` | Reports a cycle | Aborts at `bad` |

Say your integration test covers the normal path, A then B, and a separate test binary exercises error recovery, B then A. You can run both every night for years and TSan will never report a cycle, because neither process contains one.

On its own, B then A is a perfectly good order, and I only called the function `bad` because I'd already decided which order I wanted. TSan has no way to know that. If you swap the two `join()` lines, `good()` is the one that closes the cycle.

## How HotSpot writes the order down

[HotSpot]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}#hotspots-concurrency-toolkit), the C++ virtual machine inside OpenJDK, writes the order into the code by giving its locks ranks. Three adjacent [definitions in JDK 27](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutexLocker.cpp#L312-L315) put `VtableStubs_lock` after `CompiledIC_lock`, then `CodeCache_lock`, then `NMethodState_lock`. Each one names the lock you may already hold, and the [macro](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutexLocker.cpp#L192-L199) subtracts one from that lock's rank.

The comment in [`Mutex::check_rank`](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L421-L474) explains which way you're allowed to go:

> if m1 is the lowest ranked mutex that the thread holds and m2 is the mutex the thread is trying to acquire, then deadlock prevention rules require that the rank of m2 be less than the rank of m1.

A deadlock needs a chain of threads waiting on each other's locks that loops back on itself. If every blocking acquisition obeys the rule, the rank goes down at every step of the chain, so it can't loop. HotSpot [checks the rule in debug builds](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.hpp#L146).

For the demo I gave A rank 20 and B rank 10:

```cpp
sync_bench::ranked_mutex a{20, "A"}, b{10, "B"};
```

Now running `bad` alone is enough, and the wrapper stops before it even tries to lock A:

```text
ranked_mutex: acquiring "A" (rank 20) while holding "B" (rank 10)
```

## Keeping track of what you hold

HotSpot keeps a list of owned locks on its `Thread` object. [My wrapper](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/locking/ranked_mutex.hpp#L53-L119) uses a `thread_local` array with room for sixteen mutex pointers, and a seventeenth acquisition aborts. Here's the checked `lock()`:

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

I could have stored one number per thread, the lowest rank it holds, but that breaks when locks are released out of order. Say you take 30, 20 and 10, release 20, then release 10. If unlocking 10 simply restored the rank it saw on entry, the next `lock()` would be checked against 20, a lock you no longer hold, when it should be checked against 30. With a list, `unlock()` removes the pointer wherever it sits.

Equal ranks fail too, which catches you accidentally locking A twice but gets awkward when you need to move an item between two queues whose mutexes have the same rank.

The one place I deliberately left HotSpot's design is `try_lock()`. [Theirs](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L160-L191) normally checks rank, and you have to ask for `try_lock_without_rank_check()` to skip it. Mine always skips the check because it never waits, but it still records a successful acquisition. So if I hold B (10) and successfully try A (20), the next blocking acquisition has to rank lower than 10.

That's also why `std::scoped_lock guard(b, a)` works with neither lock held on entry. The libstdc++ 13.4.0 version I tested blocks on one mutex, tries the other, and releases the first before retrying. I wouldn't stretch that to a caller already holding a third lock, or to code that spins on `try_lock()` until it succeeds.

## What the check costs

I started with the [producer-consumer queues]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}), since I already had a harness for them. `MutexQueue` protects a deque with one mutex, and `TwoLockQueue` has separate head and tail locks. Neither nests locks during push or pop, so the held list starts empty even in the two-lock queue.

The release build was supposed to be the easy comparison. With `NDEBUG` defined the wrapper contains only a `std::mutex`, and a test checks that the two types have the same size. (The class definition depends on `NDEBUG`, so translation units that share the wrapper have to agree on it.) Here's what GCC 13.4.0 emitted for a `std::lock_guard` around `++x` with the wrapper at `-O3 -DNDEBUG`:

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

Replace the wrapper with `std::mutex` and the instructions match at [`-O3`](https://godbolt.org/z/TP47jqbnT) and again at [`-O2`](https://godbolt.org/z/7h9Gcqabz). That settles it for this one function, but the queues were another matter.

The checked build did need a fix. My first version tested a lazy-initialization guard on every lock, all because I'd written `int n = 0;` in the `thread_local` list. That storage is zero-initialized anyway, so I dropped the initializer and the guard disappeared. The [checked listing](https://godbolt.org/z/E5MoK7a5P) shows what remains.

The queue tables give median nanoseconds per item, and `P × C` counts producers and consumers. Release is `-O3 -DNDEBUG`, checked is `-O3` with ranks enabled, and debug is `-Og` without `NDEBUG`. To see what turning the check on does, compare **Release ranked** with **Checked ranked**.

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

The first row doesn't make sense. At 1 × 1 the release wrapper is 31 ns per item faster than the `std::mutex` it wraps. So I ran five more rounds, alternating configurations, and the median of those five medians was 220.36 ns for plain and 338.73 ns for ranked. Now the wrapper appeared to cost 118 ns, with the check still compiled out, and the ranked medians alone ranged from 271 to 411 ns.

### Neoverse-N1

I ran the same sweep on two rented 16-core instances, so each cell gives **first / second** in ns per item. At 16 × 16, that's 32 threads sharing 16 cores.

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

These were no easier to read. In `TwoLockQueue` at 4 × 4, the checked wrapper beat plain `std::mutex` on both machines. Between the two ranked columns at `-O3`, turning the checks on took it from 400 to 386 ns on the first machine and from 436 to 439 ns on the second.

That difference changed sign in seven of the eight workloads. In `MutexQueue` at 15 × 1, the checks appeared to cost 21 ns on one machine and save 22 ns on the other. [I've seen a reversal between rented instances before]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}), and I don't know what caused this one either. Whatever the rank check costs, it gets lost in the noise of these queues.

### Without the queue

To get at the check itself, I timed one thread locking a mutex, incrementing a counter and unlocking. In the nested case it holds an outer mutex for the entire timed loop, so each acquisition has one rank to compare against. Here are nanoseconds per inner lock/unlock pair on the Xeon:

| Build | Plain | Ranked | Plain, nested | Ranked, nested |
|---|---:|---:|---:|---:|
| Release | 25.35 | 25.36 | 25.35 | 25.36 |
| Checked | 25.35 | 30.64 | 25.36 | 29.18 |
| Debug | 29.16 | 34.01 | 29.16 | 34.92 |

This time the release columns agree to within 0.01 ns, as you'd hope for identical instructions. In the checked `-O3` build, the wrapper took 5.29 ns more per pair than `std::mutex` with nothing held, and 3.82 ns more with one lock held, including recording the acquisition and removing it on unlock. The lower nested number doesn't mean a longer list is cheaper to scan, since those are two different loops. It's also one thread with no contention, so a busy queue may behave differently.

## Lockdep, Abseil and Clang

Linux [lockdep](https://github.com/torvalds/linux/blob/v6.12/Documentation/locking/lockdep-design.rst) tracks dependencies between lock classes across the whole running kernel, so the two paths can run hours apart. Abseil's [`absl::Mutex`](https://github.com/abseil/abseil-cpp/blob/20260107.1/absl/synchronization/mutex.h#L1293-L1307) can report a cycle in a debug build using its own graph. Like TSan, both learn only from acquisitions that actually happened.

[Clang 20.1.0's thread safety analysis](https://releases.llvm.org/20.1.0/tools/clang/docs/ThreadSafetyAnalysis.html#acquired-before-acquired-after) doesn't need to run anything. You declare an order using `ACQUIRED_AFTER` on annotated members, and it can catch an inversion at compile time. The ordering support is experimental, under `-Wthread-safety-beta`.

With a rank check you still have to make the error recovery path run, but the normal path doesn't have to run in the same process. That's a smaller claim than the one I'd planned for the slide, and this one I can back up.

There's one more place a lock gets taken, and it's easy to miss. When you wait on a `std::condition_variable_any` with a `std::unique_lock<ranked_mutex>`, `wait` unlocks the mutex and locks it again before returning. If you went to sleep holding two locks, that second acquisition can be in the wrong order, depending on which one you waited with.

---

[Companion repository and build commands](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de) · [Benchmark CSVs](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de/results/locking)

Run `make test-locking demo-locking codegen-locking` for the tests and demo. Build the benchmark binaries with `make bench-lock-smoke bench-uncontended-smoke` before running `scripts/run_locking.sh`.

Intel Xeon Gold 6130 at 2.10 GHz, GCC 13.4.0. Both ARM Neoverse-N1 instances used glibc 2.39 and GCC 13.3.0, with different Ubuntu package revisions (`13.3.0-6ubuntu2~24.04.1` and `13.3.0-6ubuntu2~24.04.2`, respectively). I treat gaps under 20% on a single ARM instance as inconclusive.

Benchmarks: `-std=c++17 -Wall -Wextra -pthread -static-libstdc++ -falign-functions=64 -falign-loops=64`, no `-march`. The build flags in the tables differ from the queue series' `-O2`.

Queues: one process per configuration, 1M eight-byte items per producer, one warmup and five timed runs, medians rounded to the nearest ns. Uncontended harness defaults: 2M warmup pairs per mutex type without nesting, then seven runs of 20M pairs per case, median reported.

**Previously:** [Two Commits, One Day: The Queue HotSpot Added and the Queue It Deleted]({% post_url 2026-12-22-two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted %})

**Next:** What happens to the lock order when a thread waits on a condition variable? (coming soon)
