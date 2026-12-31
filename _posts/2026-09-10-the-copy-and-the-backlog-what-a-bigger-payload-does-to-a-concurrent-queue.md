---
title: "The Copy: What a Bigger Payload Does to a Concurrent Queue"
date: 2026-09-10
categories: [C++, Performance]
tags: [concurrency, queue, payload, memcpy, glibc, malloc, page-faults, ring-buffer, benchmarks]
description: >-
  Moving a 4 KB copy outside a mutex appeared to make my queue five times faster.
  Once I accounted for glibc 2.28's allocator, the improvement was 1.54x on the Xeon.
image:
  path: /assets/img/og/the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue.png
  alt: "The Copy: What a Bigger Payload Does to a Concurrent Queue"
  hero: false
---

In the [previous post]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}), I predicted that larger payloads would hurt the ring buffer more than the linked queues because the linked queues passed pointers around.

I was wrong about what my own code did. When I switched from an eight-byte integer to a 4 KB array, every queue I tested copied the array twice. The difference was whether another thread had to wait for the copy to finish.

The [companion repository](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de) includes the benchmark and the [saved Xeon results](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/results/rerun-summary.md).

## A Correction to Part 4

Here's what I wrote in [Part 4]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}): using an `int64_t` "flatters the linked variants, which hand around pointers to nodes, and penalizes the ring, which copies values into cells."

The links between nodes are pointers. The payload inside each node is a value. Here's `TwoLockQueue`, the Michael-Scott design from [Part 1]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}):

```cpp
bool push(const T& v) {
    Node<T>* n = new Node<T>(v);          // copy 1: into the node, no lock held
    std::lock_guard l(_t);
    tail->next.store(n, std::memory_order_release);
    tail = n;
    return true;
}

bool pop(T& out) {
    Node<T>* old;
    {
        std::lock_guard l(_h);
        auto n = head->next.load(std::memory_order_acquire);
        if (n == NULL) return false;
        out = std::move(n->value);        // copy 2: out of the node, head lock held
        old = head;
        head = n;
    }
    delete old;
    return true;
}
```

The queue has to keep the item alive after `push` returns, even if the producer immediately reuses or destroys its local variable. `new Node<T>(v)` copies the value into the node before the producer takes the tail lock. On the way out, the consumer calls `std::move` while holding the head lock. For `std::array<char, N>`, moving still copies N bytes. The ring makes the same two transfers with `c->value = v` and `out = std::move(c->value)`.

Here's where each copy happens and which threads have to wait:

| Variant | Copy in (push) | Copy out (pop) |
|---|---|---|
| `MutexQueue` (deque + 1 lock) | inside the lock | inside the lock |
| `MutexLinkedQueue` (list + 1 lock) | before locking | inside the lock, so producers wait too |
| `TwoLockQueue` | before locking | inside the head lock, so other consumers wait |
| `TwoLockQueueDeferred` (new) | before locking | after unlocking |
| `LockFreeRing<1024>` | while holding a claimed cell | while holding a claimed cell |

`TwoLockQueueDeferred` is the experiment. It is `TwoLockQueue` with the move pushed out past the unlock, plus what that costs: a reference count of type `std::atomic<int>` adds eight bytes to the node on this Xeon, including padding. Each successful pop performs two atomic decrements. Moving the copy out also creates a lifetime problem: once the head lock is released, the next consumer can unlink and free the node we are still reading. The fix gives each node two references, one for "its value has been read" and one for "it has been unlinked as the old dummy," and whichever thread drops the last one deletes it:

```cpp
bool pop(T& out) {
    NodeD* n;
    NodeD* old;
    {
        std::lock_guard l(_h);
        n = head->next.load(std::memory_order_acquire);
        if (n == nullptr) return false;
        old = head;
        head = n;
    }
    out = std::move(n->value);   // outside the lock: the point of this variant
    release(n);                  // n's value has been read
    release(old);                // old has been unlinked
    return true;
}

static void release(NodeD* x) {  // value nodes start at refs = 2, the dummy at 1
    if (x->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete x;
}
```

Neither thread has to wait for the other to drop its reference; the `acq_rel` decrement orders the reader's move before the delete, whichever thread ends up doing it. It passes the full test suite under ThreadSanitizer and AddressSanitizer.

## The Setup

On the Xeon I tested `std::array<char, N>` for N from 8 to 4096, plus `std::string` of the same lengths as a control. A long string can transfer ownership of its buffer on the way out, so the consumer needn't copy all N bytes under the lock. [The ARM runs]({% post_url 2026-09-22-the-backlog-what-falling-behind-costs-an-unbounded-queue %}) used only arrays. Each producer stamps a sequence number into the first eight bytes so the existing count-and-checksum invariant still works. Consumers pass the popped object's address through an empty `asm volatile` with a memory clobber, which forces the compiler to keep the full copy without making the consumer read N bytes itself. I checked the result in the disassembly: every consumer loop at 4 KB still contains the full `rep movsq`, and for the deferred variant it sits after the unlock, where it should.

Queues now live on the heap (a 4 KB-payload ring is 4 MB), and everything else matches the earlier `int64_t` runs: same nine thread mixes, 1M items per producer, median of five runs, and, at first, all five variants back to back in one process. Keeping that last part was a mistake.

## The First Sweep

At 4 KB and four consumers, the first sweep had `TwoLockQueue` at 6,507 ns and the deferred variant at 1,273, a 5.1x gap; at sixteen consumers it was 7.2x.

Then I ran the deferred variant on its own, in a shorter run, and got 6,874 ns.

On its own, the variant that had just won by 5x was as slow as the one it beat. With glibc 2.28's default settings, freed memory at the top of a heap is handed back to the kernel once it passes a threshold that starts at 128 KB and [adjusts itself to the program](https://sourceware.org/glibc/manual/2.28/html_node/Memory-Allocation-Tunables.html), and the next allocation faults it back in. At 4 KB per node that costs about one page fault per item. Whether a run settles into that pattern is not a property of the variant: it shifted with whatever had run earlier in the same process, and, as it turned out, it varies from one process to the next even when a variant runs alone.

I reran each configuration from 1 KB up in its own process, first with the defaults and then with two changes. I raised `glibc.malloc.trim_threshold` to 16 GiB and `glibc.malloc.top_pad` to 1 GiB. I call that combination “trimming off” in the tables. I didn't vary the two settings independently.

| Xeon, 4 KB | First sweep | Own process, default | Own process, trimming off |
|---|---:|---:|---:|
| TwoLockQueue, 4P x 4C | 6507 | 6655 | 2059 |
| TwoLockQueueDeferred, 4P x 4C | 1273 | 1150 | 1333 |
| TwoLockQueue, string, 4P x 4C | 5535 | 5513 | 1444 |
| TwoLockQueueDeferred, string, 4P x 4C | 1328 | 1239 | 1295 |
| MutexLinkedQueue, 15P x 1C | 10181 | 10480 | 1930 |
| TwoLockQueue, 15P x 1C | 10260 | 1447 | 1015 |
| TwoLockQueueDeferred, 15P x 1C | 10257 | 9950 | 1449 |

Even with `std::string`, the first run showed a fourfold gap. There was no 4 KB array copy to move out of the head lock in that test. With trimming off, the string results were much closer: 1,444 ns against 1,295. Most of the 5x was the allocator. Default glibc on this machine is bimodal at large payloads. Each process lands in a fast mode around 1 to 2 microseconds or a slow one around 5 to 10, so the same variant can win in one process and lose by 7x in another, as `TwoLockQueue` at 15P x 1C does in the table. The [page-fault measurements](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/1dd1b6d5f3c04410952e03f637e74829a93751de/results/diagnostics-heap-trim.md) show the difference: 1.04 to 1.08 faults per item for the linked queues in the slow mode at 4 KB, and under 0.001 for the ring.

I used the last column to compare the two implementations with both allocator settings changed. The middle column shows what I measured with the default settings on this Xeon. I didn't test jemalloc, tcmalloc or mimalloc.

## Where the Copy Happens

These are the array results for four producers and four consumers on the Xeon. Up to 512 bytes I used the original sweep. From 1 KB onwards I ran each variant in its own process with both allocator settings changed.

| N (bytes) | MutexQueue | TwoLockQueue | TwoLockQueueDeferred | Ring | TwoLock / Deferred |
|---:|---:|---:|---:|---:|---:|
| 8 | 530 | 1200 | 1166 | 344 | 1.03x |
| 64 | 1053 | 1218 | 1199 | 478 | 1.02x |
| 256 | 2040 | 1221 | 1160 | 476 | 1.05x |
| 512 | 2896 | 1317 | 1111 | 443 | 1.19x |
| 1024 | 3181 | 1311 | 1172 | 389 | 1.12x |
| 2048 | 3599 | 1572 | 1229 | 434 | 1.28x |
| 4096 | 4698 | 2059 | 1333 | 488 | 1.54x |

Nanoseconds per item, Xeon, 4P x 4C.

![Nanoseconds per item against payload size from 8 bytes to 4 KB, Xeon, four producers and four consumers. MutexQueue climbs from 530 to 4698 ns, TwoLockQueue from 1200 to 2059, TwoLockQueueDeferred stays between 1111 and 1333, and the ring stays between 344 and 488.](/assets/img/payload-sweep-light.svg){: .light w="720" h="380" }
![Nanoseconds per item against payload size from 8 bytes to 4 KB, Xeon, four producers and four consumers. MutexQueue climbs from 530 to 4698 ns, TwoLockQueue from 1200 to 2059, TwoLockQueueDeferred stays between 1111 and 1333, and the ring stays between 344 and 488.](/assets/img/payload-sweep-dark.svg){: .dark w="720" h="380" }
_The vertical line separates the original sweep from the runs with both allocator settings changed and one process per variant._

The deferred variant stays flat at 1.1 to 1.3 microseconds while `TwoLockQueue` climbs, and the gap opens with N, reaching 1.54x at 4 KB. At sixteen consumers it is 1.41x at 4 KB.

At 1 KB the two nodes happen to straddle a glibc 2.28 allocation threshold: `TwoLockQueue`'s node is exactly 1,032 bytes, the largest request glibc's per-thread cache (tcache) will hold, and the deferred node's extra reference count makes it 1,040. With tcache disabled for both, the 1 KB gap is 1.28x at four and at eight consumers, in line with its neighbors.

`MutexQueue`, which does both copies inside its one lock, gets worse from the very first size step: going from 8 to 64 bytes roughly doubles its cost, because every extra byte lengthens the only critical section in the queue.

Two controls say this is about the copy and not about the deferred variant being generally quicker. With one consumer there is nobody else waiting on the head lock, and the two variants come out even through 2 KB (1.04x at 1 KB, 0.97x at 2 KB). At 4 KB the deferred variant is actually slower with one consumer, 1,449 ns against 1,015. I profiled it: both spend over half their cycles in the kernel's futex path, with the fifteen producers fighting over the tail lock, and the deferred variant takes about 20 percent more context switches. I haven't found the cause.

For long `std::string` values, the move transfers ownership of the buffer instead of copying its contents. With trimming off, the ratio of `TwoLockQueue` time to deferred time ranged from 0.96x to 1.11x for 1 KB through 4 KB in the balanced 2P x 2C through 16P x 16C runs. With fifteen producers and one consumer the deferred version was slower: the ratio fell to 0.75x at 4 KB.

The string also lets you move the push-side cost instead. With a `push(T&&)` overload the producer hands its buffer to the queue instead of the queue allocating and copying a new one, and the effect depends entirely on where that copy used to sit:

| 4 KB string | `push(const T&)` | `push(T&&)` |
|---|---:|---:|
| MutexQueue, 4P x 4C | 2964 | 2285 |
| MutexQueue, 15P x 1C | 3623 | 1632 |
| TwoLockQueue, 4P x 4C | 1444 | 1362 |
| TwoLockQueue, 15P x 1C | 885 | 926 |

`MutexQueue` copies on push inside its lock, so taking the copy away helps by up to 2.2x. `TwoLockQueue` already copies before it takes the lock, so the same change is noise.

With sixteen producers and sixteen consumers on ARM, one of the two queues failed to finish the 4 KB test with both allocator settings changed. [The Backlog: What Falling Behind Costs an Unbounded Queue]({% post_url 2026-09-22-the-backlog-what-falling-behind-costs-an-unbounded-queue %}) follows the missing result.

---

Companion repo: [github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp)

**Running the benchmark.** The full 4 KB sweep can exhaust memory. In a fresh checkout of [`1dd1b6d`](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de), start with this small run:

```bash
make build/bench_queue
ITERS=1000 RUNS=1 SIZES=64 SOLO=1 bash scripts/run_part3.sh array
```

For the string controls use `string` or `string-move` instead of `array`. Omit `ITERS` and `RUNS` for the measured run lengths. `SIZES` takes space-separated byte counts; `SOLO=1` isolates variants. Omit `SOLO` for the original shared-process sweep. The allocator settings follow.

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes, 187 GB, glibc 2.28 from the machine's stock OS, the same box as Parts 1 to 4); two primary ARM Neoverse-N1 cloud instances and a third for the remaining 4 KB runs (16 cores, single NUMA node, 62 GB, Ubuntu 24.04, glibc 2.39), whose results are in [The Backlog: What Falling Behind Costs an Unbounded Queue]({% post_url 2026-09-22-the-backlog-what-falling-behind-costs-an-unbounded-queue %}). 16P x 16C is 32 threads on both, which oversubscribes ARM's 16 cores.
Xeon compiler: GCC 13.4.0. Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`, no `-march`, linked with `-static-libstdc++` so `std::string` runs the compiler's own runtime. No code-alignment flags, to match Parts 1 to 4. An `-O3` spot check (4P x 4C and 15P x 1C at 8, 512 and 4096 bytes) agreed with `-O2` within run-to-run spread.
Methodology: 1M items per producer, 5 runs after warmup, median reported, synchronized start, count and checksum checks. The harness requests consecutive logical CPU IDs (alternating sockets on the Xeon), skips out-of-range IDs and doesn't verify affinity. On the Xeon, payloads up to 512 bytes come from a sweep with all variants in one process; from 1 KB up, every variant ran in its own process, with default glibc and with `GLIBC_TUNABLES=glibc.malloc.trim_threshold=17179869184:glibc.malloc.top_pad=1073741824`. An `int64_t` baseline through the new harness matched Part 4's Xeon table within about 10 percent except the 1P x 1C cells, which are noisy on this machine. Re-running the 1 KB trimming-off cells two weeks later moved the 8P x 8C ratio from 0.97x to 1.11x, so treat single-cell differences of that size as noise. The single-consumer slowdown of `TwoLockQueueDeferred` on the Xeon is measured but unexplained.

**Previously:** [The Ring That Doesn't Allocate]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %})

**Next:** [The Backlog: What Falling Behind Costs an Unbounded Queue]({% post_url 2026-09-22-the-backlog-what-falling-behind-costs-an-unbounded-queue %})
