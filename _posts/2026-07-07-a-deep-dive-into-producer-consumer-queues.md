---
title: "A Deep Dive into Producer-Consumer Queues in C++"
date: 2026-07-07
categories: [C++, Performance]
tags: [concurrency, queue, mutex, michael-scott, two-lock-queue, object-pool, malloc, false-sharing, numa, benchmarks, arm]
description: >-
  With one producer and fifteen consumers, splitting a queue's mutex in two made it
  6.8x faster on a Xeon. With fifteen producers and one consumer, it took nearly twice as long.
image:
  path: /assets/img/og/a-deep-dive-into-producer-consumer-queues.png
  alt: "A Deep Dive into Producer-Consumer Queues in C++"
  hero: false
---

I added an object pool to a concurrent queue to avoid allocating a node for every item. The queue got slower on both machines I tested.

I'd previously measured what happens when several threads update [a single counter]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}). A queue gave me another option. Producers add items at the tail and consumers remove them from the head, so why make them wait for the same mutex?

I built six queues supporting multiple producers and multiple consumers (MPMC) in C++17, from a mutex around `std::queue` to a Michael-Scott two-lock queue with a sharded node pool. I ran each with nine combinations of producers and consumers on an Intel Xeon Gold 6130 and a 16-core ARM machine.

The [six-queue harness](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/41d1e7183e905d295ff5f49b557d6cb1c40b4e48) predates the payload benchmarks. The current version runs a different set of queues.

## The Contract

Every variant implements the same two methods:

```cpp
bool push(const T& v);   // enqueue; returns false only when full (bounded variants)
bool pop(T& out);        // dequeue into out; returns false when empty
```

All six queues are unbounded, so `push` always returns `true`.

The benchmark starts P producer threads and C consumer threads together. Each producer pushes a million items. After the consumers finish, the harness checks the total item count and the sum of the values against the expected totals. A missing item and a duplicate with the same value could cancel out, so passing both checks doesn't establish that every item arrived exactly once. The tables give median nanoseconds per item over five runs after a warmup.

I tested equal numbers of producers and consumers (balanced), one producer feeding many consumers (fan-out), and many producers feeding one consumer (fan-in). In fan-out, consumers can spend time checking an empty queue. In fan-in, items can accumulate if the consumer falls behind.

## One Lock, Two Data Structures

The obvious baseline is a mutex around the standard library's queue:

```cpp
template <typename T>
class MutexQueue {
    std::mutex _m;
    std::queue<T> _q;
public:
    bool push(const T& v) {
        std::lock_guard l(_m);
        _q.push(v);
        return true;
    }
    bool pop(T& out) {
        std::lock_guard l(_m);
        if (!_q.empty()) {
            out = std::move(_q.front());
            _q.pop();
            return true;
        }
        return false;
    }
};
```

`std::queue` sits on a `std::deque`, which allocates in chunks and keeps elements contiguous within each chunk. To see what that buys you, the control is the same single lock over a hand-rolled linked list, where every `push` is a separate `new` and every `pop` a `delete`:

```cpp
template <typename T>
class MutexLinkedQueue {
    std::mutex _m;
    NodeNA<T>* head;
    NodeNA<T>* tail;
public:
    bool push(const T& v) {
        NodeNA<T>* n = new NodeNA<T>(v);
        std::lock_guard l(_m);
        tail->next = n;
        tail = n;
        return true;
    }
    bool pop(T& out) {
        NodeNA<T>* old;
        {
            std::lock_guard l(_m);
            auto n = head->next;
            if (n == NULL) return false;
            out = std::move(n->value);
            old = head;
            head = n;
        }
        delete old;
        return true;
    }
    // dummy-node constructor and drain destructor omitted
};
```

With one producer and one consumer, the linked list took over five times as long per item on the Xeon:

| Variant (1P x 1C) | x86 ns/item | ARM ns/item |
|-------------------|------------:|------------:|
| MutexQueue (deque)     | 186 | 221 |
| MutexLinkedQueue       | 960 | 484 |

On ARM the difference was closer to a factor of two. The linked queue allocates and frees a node for each item, and adjacent nodes needn't sit next to one another in memory. I didn't measure how much of the gap came from allocation and how much came from cache locality.

## Two Locks

Even when the queue has plenty of items, a producer adding to the tail has to wait for a consumer at the head. The [Michael-Scott two-lock queue](https://www.cs.rochester.edu/research/synchronization/pseudocode/queues.html) fixes that by giving the head and the tail their own locks:

```cpp
template <typename T>
class TwoLockQueue {
    std::mutex _h;   // consumers only
    std::mutex _t;   // producers only
    Node<T>* head;
    Node<T>* tail;
public:
    bool push(const T& v) {
        Node<T>* n = new Node<T>(v);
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
            out = std::move(n->value);
            old = head;
            head = n;
        }
        delete old;
        return true;
    }
};
```

The first item is at `head->next`. The node at `head` is a dummy. Each successful pop advances `head` to the node it just read, making that node the new dummy. A producer only ever touches `tail`; a consumer only ever touches `head`; they meet at exactly one place, the `next` pointer of the node at the boundary when the queue is nearly empty. That single shared field is why `next` is a `std::atomic` with a release store in `push` and an acquire load in `pop`. The release-acquire pair is the handoff: it guarantees that when a consumer reads a newly published `next`, it also sees the fully constructed node behind it.

## The Measurement

Here is the two-lock queue against the single-lock linked list on the Xeon:

| Mix | MutexLinkedQueue (1 lock) | TwoLockQueue (2 locks) | Speedup |
|-----|--------------------------:|-----------------------:|--------:|
| 1P x 8C (fan-out)  | 3946 ns | 822 ns  | 4.8x |
| 1P x 15C (fan-out) | 5974 ns | 873 ns  | 6.8x |
| 8P x 8C (balanced) | 1266 ns | 1273 ns | 1.0x |
| 8P x 1C (fan-in)   | 592 ns  | 1107 ns | 0.5x |
| 15P x 1C (fan-in)  | 612 ns  | 1130 ns | 0.5x |

My explanation for the fan-out result is that even a `pop` that finds the queue empty takes the mutex the producer needs to put something in it. With separate locks, the consumers compete for `_h`, but the producer has `_t` to itself. At 1P x 15C the time per item fell from 5,974 to 873 ns.

With fifteen producers and one consumer, the producers still have to take turns at the tail. Separating the locks lets the consumer work in parallel, but the two ends now communicate through the atomic `next` pointer. On the Xeon this version took 1,130 ns per item against 612 for the single lock.

On the ARM machine, which had one NUMA node, the two-lock queue won at 15P x 1C, 321 ns against 378. I initially put the Xeon result down to cache lines moving between sockets. I didn't measure those transfers.

*Update (August 2026): On another ARM instance with the same CPU model, the order reversed. I was too confident about the socket explanation. [Part 4 compares the two runs]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}#a-correction-to-part-1).*

The deque that took just 186 ns per item at 1P x 1C also uses one mutex:

| Mix | MutexQueue (deque) x86 |
|-----|-----------------------:|
| 1P x 1C  | 186 ns  |
| 1P x 8C  | 2301 ns |
| 1P x 15C | 3493 ns |

With eight consumers it took over twelve times as long per item as it did with one, even though the producer was still pushing the same million items.

Splitting the lock on the linked queue helped on ARM too. At 1P x 8C it took 534 ns instead of 1,957, a 3.7x speedup against 4.8x on the Xeon.

## The Pooling Detour

I wanted to see how much of the linked list's overhead I could recover by reusing nodes. I kept a free list of nodes that consumers had finished with.

Because a producer allocates a node and a consumer frees it, the free list is touched from both ends, so it needs its own synchronization. That is a third lock:

```cpp
Node<T>* getNode() {
    {
        std::lock_guard l(_f);          // free-list lock
        if (freeList) {
            Node<T>* n = freeList;
            freeList = freeList->next.load(std::memory_order_relaxed);
            n->next.store(NULL, std::memory_order_relaxed);
            return n;
        }
    }
    return new Node<T>();               // pool empty, fall back to malloc
}

void freeNode(Node<T>* n) {
    std::lock_guard l(_f);
    n->next.store(freeList, std::memory_order_relaxed);
    freeList = n;
}
```

`push` calls `getNode` instead of `new`; `pop` calls `freeNode` instead of `delete`. The queue's own locks are untouched. In principle this trades a pair of allocator calls for a pair of pointer swaps under a lock, which should be cheaper. It is not:

| Mix | TwoLockQueue | TwoLockQueuePooled | ARM: TwoLockQueue | ARM: Pooled |
|-----|-------------:|-------------------:|------------------:|------------:|
| 1P x 1C   | 962 ns  | 968 ns  | 282 ns | 577 ns |
| 1P x 8C   | 822 ns  | 966 ns  | 534 ns | 836 ns |
| 1P x 15C  | 873 ns  | 1062 ns | 568 ns | 783 ns |
| 16P x 16C | 1233 ns | 1242 ns | 750 ns | 1030 ns |

The extra lock barely showed up at 1P x 1C on the Xeon. On ARM the time per item more than doubled. Every `push` and every successful `pop` now takes `_f`. I set out to remove an allocator call and instead added a global lock that producers and consumers both have to take.

In contrast, [glibc's allocator](https://sourceware.org/glibc/wiki/MallocInternals) can serve small allocations from a thread-local cache. It also uses multiple arenas, which threads can share. Replacing it with one free list put all the threads behind a single mutex.

In the single-lock linked queue, pooling cost 12 percent at 1P x 1C and 93 percent at 1P x 15C. With fifteen consumers returning nodes through the same free-list lock, I suspected contention on `_f`.

Would splitting the free list recover the loss? I gave each of sixteen free lists its own lock and used `alignas(64)` to avoid [false sharing]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}). Each thread hashes its id to pick a shard.

*Update (November 2026): I thought the ARM results confirmed the diagnosis until I counted how often the producer actually reused a node. Consumers return nodes to their own shards, and the producer checks only its own. In these mixes 99 to 100 percent of producer allocations fell back to `new`. A rerun with a corrected pool remains open. These results don't tell us how a sharded pool with reliable cross-thread reuse would perform.*

| Mix (ARM) | TwoLockPooled (1 free list) | TwoLockSharded (mostly `new`) |
|-----------|----------------------------:|-------------------------------:|
| 1P x 1C   | 577 ns | 370 ns |
| 1P x 8C   | 836 ns | 673 ns |
| 1P x 15C  | 783 ns | 660 ns |

At 1P x 1C, 370 ns looks good next to 577 ns, but plain `new`/`delete` took 282 ns. The sharded producer usually paid for both the lock and the allocation.

On the Xeon the single pool still costs 22 percent at 1P x 15C (873 ns to 1062 ns). Sharding ranged from neutral to slower. On neither machine does this comparison isolate the effect of splitting the lock.

<span id="one-suspect-left"></span>

I wanted a producer to be able to reuse a node returned by *any* consumer. So I went back to a single free list and [replaced its mutex with a compare-and-swap loop]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %}).

---

Companion repo: [current version](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp) · [Six-queue harness at `41d1e71`](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/41d1e7183e905d295ff5f49b557d6cb1c40b4e48). In a fresh checkout of that revision, run `make bench-queue`.

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes); ARM Neoverse-N1 (16 cores, single NUMA node).
Compilers: GCC 13.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`. The original builds used the same flags on both architectures, without `-march` or explicit alignment flags.
Methodology: 1M items per producer, synchronized start, one warmup and five timed runs, median reported. Count and checksum are sanity checks. The harness requests consecutive logical CPU IDs, which alternate sockets on the Xeon. It skips IDs beyond the reported CPU count and doesn't check whether affinity requests succeed. At 16P x 16C, 32 threads share 16 ARM cores.

**Next:** [Lock-Free Is Not Free: ABA and Tagged Pointers]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %})
