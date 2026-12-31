---
title: "Lock-Free Is Not Free: ABA and Tagged Pointers"
date: 2026-07-16
categories: [C++, Performance]
tags: [concurrency, queue, lock-free, aba, treiber-stack, tagged-pointer, cas, atomics, benchmarks, arm]
description: >-
  All 27 tests passed after I replaced a queue's free-list mutex with a lock-free stack.
  The next forty runs all failed. The culprit was the ABA problem.
mermaid: true
image:
  path: /assets/img/og/lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring.png
  alt: "Lock-Free Is Not Free: ABA and Tagged Pointers"
  hero: false
---

I replaced the mutex protecting a queue's free list with a lock-free stack. On a 64-core AMD EPYC (Rome) VM, `make test-queue` passed all 27 tests.

Then I ran the same binary forty more times. Every run failed. In one of them, eight producers pushed 800,000 items into the queue and the consumer received 8,815.

The [original node pool]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}) was supposed to save a `new` and a `delete` per item. Instead, producers and consumers ended up competing for the pool's mutex. I wanted to find out how much that lock was costing me.

The [companion code at `7f0f0b0`](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94) keeps the broken stack in a separate demo. Run `make aba-demo` for the reproducer and `make test-queue` for the regular tests, which now use the tagged version.

## A Lock-Free Free List
{: #the-obvious-move }

The free list is a stack of spare nodes. A producer pops one when it needs space for a new item. A consumer pushes one back when it removes an item. I used a Treiber stack, with one compare-exchange loop for each operation:

```cpp
Node<T>* getNode() {
    Node<T>* old = _freeList.load(std::memory_order_acquire);
    for (;;) {
        if (old == NULL) return new Node<T>();
        Node<T>* next = old->next.load(std::memory_order_relaxed);
        if (_freeList.compare_exchange_weak(old, next,
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            old->next.store(NULL, std::memory_order_relaxed);
            return old;
        }
    }
}

void freeNode(Node<T>* n) {
    Node<T>* head = _freeList.load(std::memory_order_relaxed);
    do {
        n->next.store(head, std::memory_order_relaxed);
    } while (!_freeList.compare_exchange_weak(head, n,
                                              std::memory_order_acq_rel,
                                              std::memory_order_relaxed));
}
```

Both loops already retry on failure, so I used `compare_exchange_weak`. It can fail spuriously. On machines that implement compare-exchange with load-linked/store-conditional, the weak form can leave the retry to this loop. On x86-64 both forms compile to `cmpxchg`.

The queue around it is unchanged from the previous post: separate head and tail mutexes, an atomic `next` link with release on publish and acquire on read. Only the free list changed.

The tests covered single-threaded FIFO order, four producers and four consumers, fan-out and fan-in. Each concurrent run checked both the count and the checksum. One green run was all it took for me to believe the thing worked.

## Forty Out of Forty

All forty failures came from the test with eight producers and one consumer. Here are three of them:

```
[TwoLockLFPool] 8P x 1C x 100000 -> count=516864/800000 sum=16960450423/40000400000  FAIL
[TwoLockLFPool] 8P x 1C x 100000 -> count=8815/800000   sum=4922931/40000400000      FAIL
[TwoLockLFPool] 8P x 1C x 100000 -> count=320235/800000 sum=6510990442/40000400000   FAIL
```

The problem was in `getNode()`. Thread A reads the head of the free list, sees node N1, and reads `N1->next`, which is N2. Before A's compare-exchange runs, thread B pops N1 off the stack, then pops N2 for its next item, and both go into the queue carrying values. A consumer later returns N1 to the free list. The head is N1 again, but N2 is no longer underneath it. A's compare-exchange compares the head against N1, finds a match, and swings the head to N2, a node that is currently live inside the queue. The next producer can now take N2 from the free list and overwrite a node the queue is still using.

```mermaid
sequenceDiagram
    participant A as Producer A
    participant F as Free list
    participant B as Producer B
    participant C as Consumer
    Note over F: head: N1, N2, N3
    A->>F: read head = N1, N1.next = N2
    Note over A: preempted before its CAS
    B->>F: pop N1 (head: N2, N3)
    B->>F: pop N2 (head: N3)
    Note over B: N1 and N2 now carry items in the queue
    C->>F: free N1 (head: N1, N3)
    A->>F: CAS(head, N1 to N2) succeeds
    Note over F: head: N2, which is still in the queue
```

That's the ABA problem. The head changed from N1 to something else and back to N1. Comparing the address alone tells A nothing about whether `N1->next` is still N2.

The forty failures came from rerunning the regular tests before I fixed the free list. The [standalone reproducer](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94/queue/examples/aba_demo.cpp#L43-L114) runs twenty trials per mix. Unlike the regular tests, it checks only the count. For each trial it takes the absolute difference between the number of items pushed and the number received. The means here include only trials with a nonzero difference. The demo prints zero if all twenty counts match.

| Mix | Xeon failures | Xeon mean deviation on failures | ARM failures | ARM mean deviation on failures |
|-----------|------:|---------:|------:|---------:|
| 1P x 1C   | 0/20  | 0 | 0/20  | 0 |
| 4P x 4C   | 0/20  | 0 | 0/20  | 0 |
| 8P x 8C   | 0/20  | 0 | 1/20  | 48 |
| 1P x 8C   | 0/20  | 0 | 0/20  | 0 |
| 1P x 15C  | 0/20  | 0 | 0/20  | 0 |
| 8P x 1C   | 4/20  | 220,139 | 11/20 | 131,662 |
| 15P x 1C  | 9/20  | 677,903 | 7/20  | 576,915 |

A corrupted queue can also deliver *more* items than went in. One trial lost 744,783 items. The failed 8P x 8C run on ARM was off by just 48.

Every single-producer run passed. Only producers pop nodes from the free list, and they do it before taking the tail lock. With just one producer, no other thread can pop N1 and N2 between the load and the compare-exchange, however many consumers are returning nodes.

With fifteen producers taking nodes and one consumer returning them, the free list can shrink to a node or two. A node can leave the head and come straight back while another producer is still trying to claim it.

## The Same Bug, Different Odds

At 8P x 1C the Xeon corrupts 4 trials in 20 and ARM corrupts 11, while the EPYC VM where I first hit this corrupts every one. The balanced 8P x 8C mix is spotless on the Xeon across 20 trials, breaks once on ARM, and breaks 3 times in 20 on the EPYC. Totalled across all seven mixes: 13 of 140, 19 of 140, 46 of 140.

I could have run the balanced 8P x 8C test twenty times on the Xeon and missed the bug entirely. The EPYC VM also used a different compiler (GCC 11.4.0), so I can't attribute the difference in failure rates to hardware alone.

The [original implementation notes](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/7f0f0b060b056acf6cd4e9c9efd985ec5d260f94/queue/examples/two_lock_queue_lf_pool.hpp#L44-L47) report 83 percent loss at 8P x 1C without specifying how that percentage was aggregated. It isn't a mean from the table.

## Making the Pointer Change

I added a version counter to the head and compared the pointer and version together. Keeping a full 64-bit pointer and a 64-bit counter would take a 128-bit compare-exchange. Examples include `cmpxchg16b` on x86-64 and `CASP` on AArch64 with LSE. I wanted to keep the existing build flags on both machines.

For these runs I used the low 48 bits for the node address and the high 16 for the version:

```
 63          48 47                                    0
 +-------------+---------------------------------------+
 |   version   |            node address               |
 +-------------+---------------------------------------+
```

That makes the whole thing a plain `std::atomic<uint64_t>`, lock-free on both architectures with no special flags:

```cpp
static uint64_t pack(Node<T>* p, uint64_t tag) {
    return (reinterpret_cast<uint64_t>(p) & PTR_MASK) | ((tag & TAG_MASK) << TAG_SHIFT);
}

Node<T>* getNode() {
    uint64_t old = _freeList.load(std::memory_order_acquire);
    for (;;) {
        Node<T>* p = ptr_of(old);
        if (p == NULL) return make_node();
        Node<T>* next = p->next.load(std::memory_order_relaxed);
        if (_freeList.compare_exchange_weak(old, pack(next, tag_of(old) + 1),
                                            std::memory_order_acq_rel,
                                            std::memory_order_acquire)) {
            p->next.store(NULL, std::memory_order_relaxed);
            return p;
        }
    }
}
```

Both `getNode` and `freeNode` increment the version. When N1 comes back, the stale compare-exchange fails as long as the version has not wrapped back to the same value. `make_node` uses `assert` to check that each address fits. Defining `NDEBUG` removes that check.

The 48-bit limit is an assumption about the addresses in this benchmark. x86-64 with [5-level paging](https://docs.kernel.org/arch/x86/x86_64/5level-paging.html) supports 57-bit addresses, and AArch64 with LVA supports 52-bit ones. `pack` discards bits 48 through 63 of the address.

The tag wraps every 65,536 modifications. A producer could be descheduled long enough for other threads to cycle through the tag and put the same node back at the head. A wider counter postpones that problem. To prevent reuse while a thread might still be reading a node, I'd consider [hazard pointers or epoch-based reclamation]({% post_url 2026-12-23-who-frees-the-node-a-tag-a-grace-period-and-a-hazard-pointer %}#let-the-reader-finish). Neither is implemented here.

The tagged version passed thirty consecutive runs of the full test suite on each benchmark machine and forty on the EPYC. That was enough for me to benchmark it, but it doesn't prove the stack correct.

The [next post]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %}) compares the tagged pool with the three earlier designs on the Xeon and ARM. I also tried a bounded ring buffer that never allocates in steady state ([design]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %}) and [benchmarks]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %})).

---

Companion repo: [github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp)

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes); ARM Neoverse-N1 (16 cores, single NUMA node).
Compilers: GCC 13.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`. The original builds used the same flags on both architectures, without `-march` or explicit alignment flags.
ABA rates: 20 trials per mix at 100k items per producer, reported as absolute deviation from the expected item count. The third machine cited is a 64-core AMD EPYC (Rome) VM running GCC 11.4.0, a different compiler from the other two, so its higher corruption rate is an extra data point and not a controlled comparison.

**Previously:** [A Deep Dive into Producer-Consumer Queues in C++]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %})

**Next:** [Taking the Lock Out of the Pool, and Building a Ring Instead]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %})
