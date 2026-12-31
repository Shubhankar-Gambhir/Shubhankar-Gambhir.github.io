---
title: "Taking the Lock Out of the Pool, and Building a Ring Instead"
date: 2026-08-04
categories: [C++, Performance]
tags: [concurrency, queue, lock-free, treiber-stack, ring-buffer, cas, atomics, benchmarks, arm]
description: >-
  A lock-free node pool beat the mutex version in all nine workloads on ARM and lost
  seven of nine on a two-socket Xeon. On ARM, ordinary new and delete still beat both.
image:
  path: /assets/img/og/taking-the-lock-out-of-the-pool-and-building-a-ring-instead.png
  alt: "Taking the Lock Out of the Pool, and Building a Ring Instead"
  hero: false
---

Replacing a mutex with a compare-exchange loop made my node pool slower in seven of nine workloads on a two-socket Xeon. The same change made it faster in all nine on a 16-core ARM machine.

The [two-lock queue]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}) still has two mutexes, one at the head and one at the tail. I changed only the free list where consumers return spare nodes for producers to reuse. Instead of locking it, I used a Treiber stack with [a 16-bit version tag to detect a node leaving the stack and coming back]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %}).

## Removing the Mutex Made It Slower, On One Machine

The two columns I wanted to compare were **Mutex pool** and **Lock-free pool**. Times are nanoseconds per item on the Xeon, medians of five runs after a warmup. `P` counts producers and `C` consumers.

*Update (November 2026): the sharded pool in both tables mostly isn't pooling. Producers check only their own shard, while consumers return nodes to theirs. In an instrumented rerun, 99 to 100 percent of single-producer allocations fell back to `new`, and about 75 percent did at 8P x 8C. A rerun with a corrected pool remains open. These results don't tell us how a sharded pool with reliable cross-thread reuse would perform.*

| Mix | `new`/`delete` | Mutex pool | Sharded (mostly `new`) | Lock-free pool |
|-----------|------:|------:|------:|------:|
| 1P x 1C   | 993  | 738  | 862  | 1158 |
| 2P x 2C   | 743  | 964  | 931  | 1002 |
| 4P x 4C   | 1104 | 1174 | 1209 | 1276 |
| 8P x 8C   | 1227 | 1179 | 1364 | 1428 |
| 16P x 16C | 1203 | 1190 | 1350 | 1417 |
| 1P x 8C   | 886  | 1240 | 939  | 864  |
| 1P x 15C  | 810  | 1271 | 969  | 819  |
| 8P x 1C   | 1009 | 1027 | 1333 | 1370 |
| 15P x 1C  | 994  | 1093 | 1350 | 1360 |

Under fan-out, the lock-free pool takes 30 to 36 percent less time per item than the single-mutex pool (864 vs 1240 ns and 819 vs 1271 ns). It takes 4 to 57 percent longer when balanced and 24 to 33 percent longer under fan-in.

With one producer, only one thread pops from the free list. Consumers can still change the head by pushing nodes back, so even that producer's compare-exchange can fail.

My explanation at the time was that with fifteen producers competing for the same head, the losers retry immediately. Those repeated attempts can generate extra cache traffic. A contended mutex can put waiting threads to sleep.

*Update, November 2026: after Fedor Pikus's CppCon talk I'd put this differently. His spinlock with backoff never sleeps and still beats a compare-exchange loop under contention, so sleeping is just one way of standing down. More in the [CppCon trip report]({% post_url 2026-09-29-a-week-in-aurora-cppcon-2026 %}).*

On ARM the lock-free pool beat the single-mutex pool even with fifteen producers and one consumer:

| Mix (ARM) | `new`/`delete` | Mutex pool | Sharded (mostly `new`) | Lock-free pool |
|-----------|------:|------:|------:|------:|
| 1P x 1C   | 340 | 648  | 362 | 464 |
| 2P x 2C   | 459 | 706  | 497 | 541 |
| 4P x 4C   | 520 | 888  | 538 | 649 |
| 8P x 8C   | 752 | 963  | 793 | 857 |
| 16P x 16C | 844 | 1164 | 976 | 957 |
| 1P x 8C   | 588 | 779  | 647 | 609 |
| 1P x 15C  | 620 | 779  | 641 | 678 |
| 8P x 1C   | 394 | 632  | 479 | 615 |
| 15P x 1C  | 448 | 715  | 548 | 628 |

The advantage ranged from 3 to 28 percent across the nine ARM workloads. I suspected the difference between the machines had to do with where the threads ran. As in [Part 1]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}), pinning threads to consecutive core IDs spreads them across both Xeon sockets. The Neoverse-N1 has a single NUMA node. I didn't measure how often retries moved a cache line between sockets.

Against the sharded version, the lock-free pool loses seven of nine mixes on ARM, winning only 16P x 16C and 1P x 8C. I originally credited the sixteen mutexes. Look at 1P x 1C, though: 362 ns for the sharded version, 340 ns for plain `new`/`delete`, 464 ns for the lock-free pool. With almost every allocation falling back to `new`, the sharded result mostly measures the allocator plus a lock. (At 16P x 16C on ARM, 32 threads share 16 cores.)

I added the pool to avoid calling `new` and `delete`. On ARM those calls still beat all three pools in all nine workloads, and on the Xeon they won five of nine. Even without the mutex, every producer and consumer recycling a node has to update the same free-list head. By contrast, [glibc's allocator](https://sourceware.org/glibc/wiki/MallocInternals) can satisfy some requests from a thread-local cache.

## Not Allocating At All

I also wanted a queue that didn't need a node pool in the first place. [My C++17 implementation of Dmitry Vyukov's bounded queue](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94/queue/examples/lock_free_ring.hpp#L42-L118) allocates an array of cells once, in the constructor. Multiple producers and consumers reuse those cells as they go around the ring.

A shared tail counter tells a consumer that a producer has claimed a slot. The producer might still be waiting for CPU time to write the value. Vyukov gives each cell a sequence number so that a consumer can tell when the value is ready.

Cell `i` starts with sequence number `i`. The producer with ticket 0 can write to cell 0 immediately. Once it has written the value, it sets the sequence to 1 so the consumer with ticket 0 knows it can read.

```
producer holding ticket pos:
  seq == pos       -> cell is free: claim the ticket and write it
  seq <  pos       -> last lap's value is still unread: FULL
consumer holding ticket pos:
  seq == pos + 1   -> cell is full: claim the ticket and read it
  seq <  pos + 1   -> nothing published here yet: EMPTY
```

```cpp
bool push(const T& v) {
    Cell* c;
    size_t pos = _enq.load(std::memory_order_relaxed);
    for (;;) {
        c = &_buf[pos & MASK];
        size_t seq = c->seq.load(std::memory_order_acquire);
        intptr_t diff = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos);
        if (diff == 0) {
            if (_enq.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                break;
        } else if (diff < 0) {
            return false;                                  // full
        } else {
            pos = _enq.load(std::memory_order_relaxed);    // stale ticket, re-read
        }
    }
    c->value = v;
    c->seq.store(pos + 1, std::memory_order_release);
    return true;
}
```

The shared counter assigns tickets. The producer publishes the value with a release store to the cell's `seq`, and the consumer checks that sequence number with an acquire load before reading the value.

A note on `diff`: the code casts each counter to `intptr_t` before subtracting. Near the signed limit, two adjacent tickets can end up on opposite sides of that limit, and the subtraction can overflow. Signed overflow is undefined in C++17. These runs never approached that boundary.

`pop` is the mirror image, with one extra step at the end:

```cpp
bool pop(T& out) {
    Cell* c;
    size_t pos = _deq.load(std::memory_order_relaxed);
    for (;;) {
        c = &_buf[pos & MASK];
        size_t seq = c->seq.load(std::memory_order_acquire);
        intptr_t diff = static_cast<intptr_t>(seq) - static_cast<intptr_t>(pos + 1);
        if (diff == 0) {
            if (_deq.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed))
                break;
        } else if (diff < 0) {
            return false;                                  // empty
        } else {
            pos = _deq.load(std::memory_order_relaxed);
        }
    }
    out = std::move(c->value);
    // Hand the cell to the producer one full lap ahead.
    c->seq.store(pos + Capacity, std::memory_order_release);
    return true;
}
```

That last store is what makes it a ring. The consumer that empties a cell sets its sequence number to `pos + Capacity`, which is exactly the ticket the producer one lap ahead will arrive holding.

A stalled producer is where the cell-level design shows its limit. The garbage read is gone: a consumer that reaches a claimed but unwritten cell finds `seq == pos`, reports EMPTY, and tries again later. But consumers take tickets in order, so every one of them stops at that cell, even when the cells behind it are full:

![An eight-cell ring. The dequeue ticket is 10 and points at cell 2, which a stalled producer claimed but never wrote, so it still holds seq 10. Cells 3 to 5 are full with seq 12, 13 and 14. The consumer at ticket 10 sees seq 10 instead of 11 and returns empty.](/assets/img/vyukov-ring-stall-light.svg){: .light w="720" h="236" }
![An eight-cell ring. The dequeue ticket is 10 and points at cell 2, which a stalled producer claimed but never wrote, so it still holds seq 10. Cells 3 to 5 are full with seq 12, 13 and 14. The consumer at ticket 10 sees seq 10 instead of 11 and returns empty.](/assets/img/vyukov-ring-stall-dark.svg){: .dark w="720" h="236" }
_Capacity 8. The producer holding ticket 10 claimed cell 2 and was preempted before its release store._

Other producers keep filling the cells after it until the ring laps around to the stuck one, and then they stop too. One preempted thread can stall the whole queue, which makes the ring blocking in the formal sense, for all that it never takes a lock.

I benchmarked two capacities in [The Ring That Doesn't Allocate]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}).

---

Companion repo: [current version](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp) · [Pool and ring benchmarks at `7f0f0b0`](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94). In a fresh checkout of that revision, run `make bench-queue`.

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes); ARM Neoverse-N1 (16 cores, single NUMA node).
Compilers: GCC 13.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`. The original builds used the same flags on both architectures, without `-march` or explicit alignment flags.
Methodology: 1M items per producer, synchronized start, one warmup and five timed runs, median reported. Count and checksum are sanity checks. The harness requests consecutive logical CPU IDs, which alternate sockets on the Xeon. It skips IDs beyond the reported CPU count and doesn't check whether affinity requests succeed. At 16P x 16C, 32 threads share 16 ARM cores.

**Previously:** [Lock-Free Is Not Free: ABA and Tagged Pointers]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %})

**Next:** [The Ring That Doesn't Allocate]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %})
