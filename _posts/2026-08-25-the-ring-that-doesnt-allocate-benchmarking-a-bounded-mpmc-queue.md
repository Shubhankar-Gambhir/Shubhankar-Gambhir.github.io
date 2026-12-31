---
title: "The Ring That Doesn't Allocate"
date: 2026-08-25
categories: [C++, Performance]
tags: [concurrency, queue, lock-free, ring-buffer, cas, atomics, benchmarks, arm]
description: >-
  Across eight workloads on a Xeon, a 1,024-slot ring buffer took 424 to 598 ns per item.
  A deque protected by one mutex ranged from 353 to 3,762 ns.
image:
  path: /assets/img/og/the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue.png
  alt: "The Ring That Doesn't Allocate"
  hero: false
---

What surprised me about the ring buffer was how little its performance changed as I varied the number of producers and consumers.

Across eight contended workloads on the Xeon, the 1,024-slot ring took between 424 and 598 ns per item. A `std::deque` protected by one mutex ranged from 353 to 3,762 ns.

I tested [my C++17 implementation of Dmitry Vyukov's bounded queue](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94/queue/examples/lock_free_ring.hpp#L42-L118) with 1,024 and 65,536 slots. It allocates an array once. Producers claim positions with a shared counter and publish each item by updating a sequence number in its slot. The [implementation]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %}) takes no mutex, though a stalled producer can still hold up every consumer.

I ran nine combinations of producers and consumers on a two-socket Xeon and a 16-core ARM machine. Every queue carried `int64_t` values. I compared the ring with [a deque behind one mutex and a two-lock linked list]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}) that allocates a node per item, plus a version of that list with a lock-free node pool.

## The Ring

Only the ring has a capacity limit. When it fills up, `push` returns `false` and the benchmark retries until the item goes in. The times include that spinning. The other queues can grow.

Both tables show median nanoseconds per item. `P` counts producers and `C` consumers.

| Mix (Xeon) | Deque + 1 mutex | Two locks | Lock-free pool | Ring (1024) | Ring (65536) |
|-----------|------:|------:|------:|------:|------:|
| 1P x 1C   | 379  | 993  | 1158 | **90**  | 104 |
| 2P x 2C   | 611  | 743  | 1002 | 424 | **408** |
| 4P x 4C   | 596  | 1104 | 1276 | 472 | **453** |
| 8P x 8C   | 593  | 1227 | 1428 | 505 | **483** |
| 16P x 16C | 576  | 1203 | 1417 | 598 | **559** |
| 1P x 8C   | 2141 | 886  | 864  | 433 | **415** |
| 1P x 15C  | 3762 | 810  | 819  | 460 | **426** |
| 8P x 1C   | **353**  | 1009 | 1370 | 429 | 425 |
| 15P x 1C  | **368**  | 994  | 1360 | 450 | 430 |

With one producer and one consumer, the smaller ring took 90 ns per item. In this run it was four times as fast as the deque and eleven times as fast as the two-lock linked queue. Its 1,024 cells occupy 16 KB, small enough to fit in either core's 32 KB L1 data cache.

*Update (November 2026): treat the 1P x 1C row as the noisiest in this table. The same `MutexQueue` cell measured 186 ns in [Part 1]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}) and 221 ns under the harness used from [The Copy]({% post_url 2026-09-10-the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue %}) on, against 379 here, and in the later reruns the cells whose five runs spread by more than 1.5x were mostly ring, 1P x 1C and fan-out cells. The ring wins 1P x 1C in every run, but "four times" is the high end; the later harness puts it nearer two (119 ns against 221).*

Going from 1P x 1C to 2P x 2C took the smaller ring from 90 to 424 ns. Now two producers compete for `_enq` and two consumers compete for `_deq`. This comparison changes both ends at once.

From 2P x 2C onwards, the slowest of the eight mixes took only 1.4 times as long as the fastest for the smaller ring. The two-lock queue also had a fairly narrow range (1.65x), but even its best result, 743 ns, was slower than the smaller ring's worst in those eight mixes.

![Nanoseconds per item on the Xeon across nine thread mixes, log scale. The 1,024-slot ring stays between 424 and 598 ns across the eight contended mixes; the deque behind one mutex ranges from 353 to 3762 ns; the two-lock queue stays between 743 and 1227 ns.](/assets/img/ring-flatness-light.svg){: .light w="720" h="380" }
![Nanoseconds per item on the Xeon across nine thread mixes, log scale. The 1,024-slot ring stays between 424 and 598 ns across the eight contended mixes; the deque behind one mutex ranges from 353 to 3762 ns; the two-lock queue stays between 743 and 1227 ns.](/assets/img/ring-flatness-dark.svg){: .dark w="720" h="380" }
_The shaded band covers the 1,024-slot ring's eight contended workloads on the Xeon. The vertical axis is logarithmic._

On the 16-core ARM machine, capacity mattered most with 32 threads:

| Mix (ARM) | Deque + 1 mutex | Two locks | Lock-free pool | Ring (1024) | Ring (65536) |
|-----------|------:|------:|------:|------:|------:|
| 1P x 1C   | 206  | 340 | 464 | 34  | **32**  |
| 2P x 2C   | 247  | 459 | 541 | **170** | 172 |
| 4P x 4C   | 418  | 520 | 649 | **213** | 217 |
| 8P x 8C   | 389  | 752 | 857 | **322** | 326 |
| 16P x 16C | 486  | 844 | 957 | 763 | **357** |
| 1P x 8C   | 1367 | 588 | 609 | **328** | 350 |
| 1P x 15C  | 2189 | 620 | 678 | 541 | **510** |
| 8P x 1C   | **248**  | 394 | 615 | 364 | 379 |
| 15P x 1C  | **245**  | 448 | 628 | 539 | 500 |

At 16P x 16C, increasing capacity from 1,024 to 65,536 slots cut the time from 763 to 357 ns, a 2.1x speedup. With twice as many threads as cores, a producer can be descheduled while holding a ticket. A larger ring gives the other producers more room to keep writing, though it can't let a consumer skip an unpublished item. I didn't measure how often that happened.

On the Xeon the larger ring saved 1 to 7 percent in the contended mixes but took 16 percent longer at 1P x 1C. On ARM the larger ring gave me the lowest time in either table, 32 ns per item at 1P x 1C. That's about six times as fast as the deque. A dedicated single-producer, single-consumer ring could dispense with the compare-exchanges too.

With fifteen producers feeding one consumer, the deque won on both machines. On ARM it took 245 ns per item against 539 for the smaller ring and 500 for the larger one. For the smaller ring that's a 2.2x difference on ARM, compared with 1.2x on the Xeon.

I kept the original unpadded layout. Four cells share a 64-byte cache line, so producers writing consecutive slots can run into [false sharing]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}). Padding each cell to a full line would quadruple the storage. I didn't benchmark that trade-off.

I haven't benchmarked `boost::lockfree::queue`, `moodycamel::ConcurrentQueue` or `folly::MPMCQueue` here. I wanted to vary the queue design while keeping the harness and payload the same.

## A Correction to Part 1

Re-running the Part 1 variants to get these ARM numbers cost that post one of its conclusions. Part 1 argued that the two-lock queue's fan-in penalty was a property of the two-socket Xeon, citing an ARM run where the two-lock queue beat the single-lock linked list at 15P x 1C, 321 nanoseconds against 378. On this ARM machine the ordering is reversed: 345 for the single-lock linked queue against 448 for the two-lock. Both rented instances had the same CPU model and core count, and I used GCC 13.3.0 with the same flags on both.

I do not know which run is representative. My best reading is that this particular comparison sits inside the noise floor of a setup where I control neither placement nor neighbors, so I was wrong to call this result "solid and repeatable" in the original version of Part 1. What I would still defend are the results with large margins and a mechanism behind them: fan-out favoring the split lock by 3.7x or more, the deque beating the single-lock linked list at 1P x 1C, every pool variant losing to the allocator on ARM. A 15 percent gap between two linked variants on a cloud instance is not one of those.

<span id="where-that-leaves-the-pool"></span>

I'd used an `int64_t` because I wanted to spend as little time as possible copying the payload. My prediction at the time was that this "flatters the linked variants, which hand around pointers to nodes, and penalizes the ring, which copies values into cells." I expected a larger payload to hurt the ring most.

*Update: I was wrong about what the linked queues copied. [The Copy]({% post_url 2026-09-10-the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue %}) shows where the bytes actually go.*

---

Companion repo: [current version](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp) · [Both ring capacities and the pooled queues at `7f0f0b0`](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94). In a fresh checkout of that revision, run `make bench-queue`.

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes); ARM Neoverse-N1 (16 cores, single NUMA node).
Compilers: GCC 13.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`. The original builds used the same flags on both architectures, without `-march` or explicit alignment flags.
Methodology: 1M items per producer, synchronized start, one warmup and five timed runs, median reported. Count and checksum are sanity checks. The harness requests consecutive logical CPU IDs, which alternate sockets on the Xeon. It skips IDs beyond the reported CPU count and doesn't check whether affinity requests succeed. At 16P x 16C, 32 threads share 16 ARM cores.

**Previously:** [Taking the Lock Out of the Pool, and Building a Ring Instead]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %})

**Next:** [The Copy: What a Bigger Payload Does to a Concurrent Queue]({% post_url 2026-09-10-the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue %})
