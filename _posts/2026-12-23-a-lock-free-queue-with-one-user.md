---
title: "A Lock-Free Queue With One User"
date: 2026-12-23
categories: [C++, Concurrency]
tags: [concurrency, queue, producer-consumer, lock-free, aba, hotspot, jvm, openjdk, garbage-collection, g1]
description: >-
  HotSpot turned a private FIFO into a reusable C++ template, fixed a race that lost
  whole chains of buffers, then deleted it. What changed in G1 between JDK 25 and 26?
image:
  path: /assets/img/og/a-lock-free-queue-with-one-user.png
  alt: "A Lock-Free Queue With One User"
  hero: false
---

HotSpot's `LockFreeQueue` had one production user in OpenJDK mainline, and when that user stopped needing a queue, the whole class was deleted.

You can still find it in JDK 25, under a different name. Open [the header](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/utilities/nonblockingQueue.hpp#L31-L55) and there's a short example in the comments. One thread pushes an item, then immediately tries to pop it. The only other thread in the program does a push. The pop can return empty.

That's allowed. Losing track of 35,328 card entries, which happened in a test, wasn't.

The performance numbers here come from the OpenJDK reviews and [JEP 522](https://openjdk.org/jeps/522). The C++ example is a correctness test, not a benchmark.

## The other half of a pointer store

In [The Queue in a Pointer Store]({% post_url 2026-10-28-hotspot-for-cpp-programmers-the-queue-inside-a-java-pointer-store %}), we stopped just before the interesting instruction for this story. Most of that post was about saving the *old* pointer before a Java assignment like `a.field = b`. That's how G1, HotSpot's default garbage collector, keeps track of live objects while the application is running.

Now suppose `a` and `b` live in different regions of the heap. If G1 moves `b` during a collection, it'll need to find `a.field` and fix it up. Scanning the entire heap to find incoming references would defeat the point of collecting only a few regions at a time.

G1 divides the heap into *cards*, [512 bytes by default](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/shared/gc_globals.hpp#L612-L615). Each has a byte in a card table. After the store, a little piece of code called the post-write barrier can mark the card containing `a.field` dirty. A background thread later scans that stretch of heap and updates the record of which cards might point into each region. That's *refinement*.

How does the background thread know where to look?

In [JDK 25](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/g1/g1BarrierSet.cpp#L92-L101), the thread that dirties a card also logs the address of the card-table byte. Log the address once and you can find the card later, even in a very large table.

## A queue you touch once every 256 entries

The [2004 G1 paper](https://doi.org/10.1145/1029873.1029879) already had the division of labour. Each application thread filled a private buffer. Full buffers went into a shared collection. If the background thread fell too far behind, the application threads helped process them.

When [G1's source appeared in OpenJDK in 2008](https://github.com/openjdk/jdk/blob/18f3386a98e67f1c5b75c4cc47a0ebb898c59b9b/hotspot/src/share/vm/gc_implementation/g1/ptrQueue.cpp#L132-L172), that shared collection was a FIFO behind a lock. Seventeen years later the [private append](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/shared/ptrQueue.cpp#L70-L78) still counted down from the end of an array. A full buffer held [256 card addresses](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/g1/g1_globals.hpp#L164-L166) by default. That's 256 *entries*, which may take considerably more than 256 pointer stores to generate.

Here's a C++17 baseline with a mutex at the handoff. Give each producer its own `ThreadLog` and all of them the same `BatchList`. The batch owns the array. You have to keep the objects it points to alive until the consumer is done with them.

```cpp
struct Batch {
    std::array<void*, 256> entries;
    std::size_t used = 0;
};

class BatchList {
    std::mutex m_;
    std::condition_variable ready_;
    std::deque<std::unique_ptr<Batch>> batches_;
public:
    void push_batch(std::unique_ptr<Batch> batch) {
        {
            std::lock_guard lock(m_);
            batches_.push_back(std::move(batch));
        }
        ready_.notify_one();
    }
    std::unique_ptr<Batch> pop_batch() {
        std::unique_lock lock(m_);
        ready_.wait(lock, [&] { return !batches_.empty(); });
        auto batch = std::move(batches_.front());
        batches_.pop_front();
        return batch;
    }
};

class ThreadLog {
    BatchList& out_;
    std::unique_ptr<Batch> batch_ = std::make_unique<Batch>();
public:
    explicit ThreadLog(BatchList& out) : out_(out) {}
    void log(void* p) {
        batch_->entries[batch_->used++] = p;
        if (batch_->used == batch_->entries.size()) flush();
    }
    void flush() {
        if (batch_->used != 0)
            out_.push_batch(std::exchange(batch_, std::make_unique<Batch>()));
    }
};
```

The consumer takes the same mutex the producer released. That's enough to make all 256 earlier stores visible. The consumer then has the batch to itself and can process it outside the lock.

Try a million entries per producer. Each producer hands over 3,906 full batches and has 64 pointers left. Forget to call `flush()` before the producer exits and the eight producers in the harness lose 512 entries between them. Even if you remember, a producer that goes idle after its first entry can keep the consumer waiting indefinitely. Decide how long you're willing to wait before you pick a batch size.

That trade shows up in G1's other log. In 2011 Tony Printezis [reported](https://bugs.openjdk.org/browse/JDK-7011379) that "marking cycles would start but never complete". The threads logging old pointers were outrunning the marker. The [fix](https://github.com/openjdk/jdk/commit/05b7df20dd11fb1a02074ed95d16c036c2f444ea) let the producer filter its own buffer and keep filling it if enough space came free. Now the marker got fewer buffers, but useful entries could [stay private until the final pause](https://bugs.openjdk.org/browse/JDK-8205353). That's the catch with doing more work in batches: the collector has a deadline even if the producer never fills another buffer.

## A lock hidden in an assignment

In 2017 Erik Österlund opened [JDK-8182703](https://bugs.openjdk.org/browse/JDK-8182703) with "The G1 barrier queue locks are a mess."

Imagine you're working on HotSpot itself. You're holding a low-ranked mutex and you write a reference into a Java object. Once in a while that write needs a fresh buffer. Now you're trying to acquire a second lock, and [HotSpot's lock ordering rules]({% post_url 2026-12-22-your-mutex-doesnt-know-it-can-deadlock %}) apply even if you can't see the acquisition anywhere in your function.

[Österlund described the workarounds](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2017-June/020018.html):

> In some cases, object writes have been moved out of locks and replaced with lock-free CAS, only to dodge the G1 write barrier locks.

The [immediate fix](https://github.com/openjdk/jdk/commit/c1a71be1bffc48c82ee63d5ad21dede51db45006) gave the locks a new rank. Kim Barrett spent the next few releases getting rid of them.

In January 2019 the free list that recycled empty buffers became a [lock-free stack](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2019-January/024463.html). Barrett reported: "Performance testing found no significant difference." Threads contending for that lock would probably also contend for the lock on the completed buffers, which was still there.

In June the completed buffers for the old-pointer log, SATB, [went onto a stack too](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2019-June/026272.html). The marker needs to visit every live object. Whether it gets the oldest buffer or the latest one first makes no difference to reachability. The review repeats the January sentence verbatim, this time pointing to producer-side filtering: "On the mutator side, buffer filtering reduces the amount of buffer completion substantially."

For dirty cards there was a reason to prefer the oldest buffer. If you clean the card an application thread has just dirtied, there's a good chance the next few writes will dirty it again. G1 even [changed which buffer a producer takes when it helps out](https://bugs.openjdk.org/browse/JDK-8139652) so it wouldn't immediately undo its own work.

Barrett kept FIFO order. The [January 2020 patch](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2020-January/028317.html) replaced the monitor with a FIFO private to G1 and a semaphore to wake the refinement thread. "Normal performance testing showed no significant change." A big machine showed a 3.5% average improvement in SPECjbb2015 critical-jOPS, which Barrett reported as statistically insignificant.

So why go to all that trouble? Look at what disappeared from the path of a reference write: one of the last two locks that needed that special rank.

## The last buffer

[The first version](https://github.com/openjdk/jdk/blob/ccbd819a0161e6434a7b22b4f58285e8c11cc92c/src/hotspot/share/gc/g1/g1DirtyCardQueue.hpp#L79-L86) couldn't pop the last buffer. It had to wait for another push or let a bulk drain take it. [A week later](https://github.com/openjdk/jdk/commit/087074334de89c65c52f6c283aa6ce1234182b7c) a pop could take it, unless a concurrent push got in the way.

In March 2021 Man Cao [wanted the FIFO for a second use](https://bugs.openjdk.org/browse/JDK-8263551), a proposed [epoch protocol](https://bugs.openjdk.org/browse/JDK-8236485) for coordinating writers and refinement threads. Barrett had kept it private on purpose. In [the review](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2021-March/034477.html), explaining the different ways a pop could fail:

> But it's pretty ugly for a general utility, which is why I left this queue class buried inside G1DCQS rather than hoisting it out and generalizing it.

It became [`LockFreeQueue`](https://github.com/openjdk/jdk/commit/e2ec997b5538dbe766ad85b26a2e11945283cb85) in `jdk-17+17`. In June Barrett changed how a pop claims the last node and [renamed the class](https://mail.openjdk.org/pipermail/hotspot-dev/2021-June/052667.html) `NonblockingQueue`: "The old name suggests stronger guarantees than actually provided."

Here's how the header's example works. Start with an empty queue. [A push has two steps](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/utilities/nonblockingQueue.inline.hpp#L102-L138): exchange the tail pointer, then link the new node into the list.

| Thread 1 | Thread 2 |
|---|---|
| | Exchanges the tail for B. The old tail was null. Pauses before setting the head. |
| Pushes A. The old tail is B, so it links B to A and returns. | |
| Pops. The head is still null. Returns empty. | |
| | Sets the head to B. Both items are now reachable. |

Thread 1 has finished its push, but no consumer can reach A until thread 2 publishes the head. In a linearizable FIFO the pop would have to return an item: A was already in the queue before the pop started, and nobody else took it. [G1 explicitly allows that pop to return null](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/g1/g1DirtyCardQueue.cpp#L135-L153). Imagine using that result as [permission for another thread to resume]({% post_url 2026-12-22-two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted %}#the-gap-between-popping-and-finishing).

## The push that lost the list

In a JDK 18 test build, [a consistency check](https://bugs.openjdk.org/browse/JDK-8273383) expected 42,569 card entries and found 7,241. Thomas Schatzl put the reproduction rate at "like 1/8000".

This time start with a single node X. Its `next` field contains a special end marker. Here's the shortest version of [Barrett's reconstruction](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2022-January/038371.html):

1. A producer starts pushing Y. It exchanges the tail for Y and pauses just before linking X to Y.
2. A consumer claims X by changing `X.next` from the end marker to null. It clears the head, processes X and returns it to the allocator.
3. Another producer gets X back and pushes it after Y. The chain is now `Y → X`, with the end marker back in `X.next`.
4. The first producer wakes up. Its compare-and-swap finds exactly the end marker it expected and links X to Y. Now `Y → X → Y` is a cycle, and the head is still null.

The next push finds that the tail, X, already points to something. It installs a new head and tail, leaving the cycle unreachable. This time waiting for the producer to finish won't bring the missing entries back.

That's ABA: `X.next` went from end marker to null and back to end marker, so the first producer couldn't tell that X had been recycled. When I [ran into ABA on a stack]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %}), the thread at risk was popping. Here it was pushing.

The [fix in `jdk-18+32`](https://github.com/openjdk/jdk/commit/69cfa9cb36ab2b5490c231c30306f682665faab4) changed G1, not the queue. A `GlobalCounter` critical section around the push delays reuse of X until the producer has finished with it. With tiny three-entry buffers Barrett could reproduce the failure roughly once in 1,000 runs before the fix. After it, [more than 60,000 runs passed](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2022-January/038371.html).

## Where did the work go?

While all this was happening, another line of work was trying to cut the cost of the barrier itself. Back in 2019 Cao had [disabled incremental collections](https://bugs.openjdk.org/browse/JDK-8226197) to experiment with removing individual pieces safely. "Surprisingly, removing the store-load fence or the enqueue operation does not reduce overhead much."

Even in JDK 25, repeated writes to a card that was already dirty didn't need another log entry. The expensive part was coordinating a writer setting that byte with a refinement thread clearing it.

Six years after Cao's experiment, [JEP 522](https://openjdk.org/jeps/522) gave application threads one card table and refinement threads another. When enough work accumulates, the tables swap roles. The refinement threads can find dirty cards by sweeping the old table. Nobody needs to send them the addresses anymore.

There's a catch if you want to do this in C++. What if a writer loaded the old table pointer just before you swapped it? HotSpot [uses a handshake to update each Java thread's copy](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/g1/g1ConcurrentRefine.cpp#L192-L245) and separately synchronizes the GC threads. A single `std::atomic<Table*>::exchange` won't tell you when the last writer has stopped using the old table.

The [JDK 27 post-barrier](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/g1/g1BarrierSet.inline.hpp#L72-L81) can just dirty a byte. The JEP puts the x64 barrier at about 12 instructions, down from around 50, and reports 5 to 15 percent throughput gains on applications that heavily modify reference fields. The extra table costs about 2 MB per GB of heap capacity, before accounting for the buffers it replaced. The SATB log for *old* pointers is still there.

Before choosing between a mutex and a library queue like `moodycamel::ConcurrentQueue`, ask what you'd lose if a hundred updates to the same address became one dirty byte. For a log of payments you'd lose 99 payments. For G1, a hundred reminders to scan the same card can become one reminder, as long as the collector sees the writes when it scans.

Cao's epoch proposal never landed. [Project Leyden tried the queue for compilation tasks](https://github.com/openjdk/leyden/commit/fa117d9ac2a31f71da13039b6456cbb9103afec7) on a separate branch. In mainline the [one production user](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/gc/g1/g1DirtyCardQueue.hpp#L169-L175) disappeared in [`jdk-26+17`](https://bugs.openjdk.org/browse/JDK-8342382).

On 14 November 2025 Barrett [deleted the queue and its tests](https://github.com/openjdk/jdk/commit/91b97a49d48ee8528b34486172293fd3a68ae3c7). The [issue](https://bugs.openjdk.org/browse/JDK-8371922) called it "(somewhat complicated) dead code." Coleen Phillimore [replied](https://mail.openjdk.org/pipermail/hotspot-dev/2025-November/115107.html):

> I tried to use this once because it sounded cool but it didn't solve my problem iirc.

---

[OpenJDK source](https://github.com/openjdk/jdk): code links use `jdk-25-ga` for the queue, `jdk-27-ga` for its replacement and individual commits for the history. The [C++17 harness](https://github.com/Shubhankar-Gambhir/Shubhankar-Gambhir.github.io/blob/9f4ba8cfb5507f4256769eff3a20c97ff6c4f356/tools/hotspot_series/sketches/a-lock-free-queue-with-one-user.cpp) checks eight producers logging one million entries each. Tested with GCC 14.3.0 under ThreadSanitizer and, separately, AddressSanitizer with UBSan.

**Previously:** [Two Commits, One Day: The Queue HotSpot Added and the Queue It Deleted]({% post_url 2026-12-22-two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted %})

**Next:** [Who Frees the Node? A Tag, a Grace Period and a Hazard Pointer]({% post_url 2026-12-23-who-frees-the-node-a-tag-a-grace-period-and-a-hazard-pointer %})
