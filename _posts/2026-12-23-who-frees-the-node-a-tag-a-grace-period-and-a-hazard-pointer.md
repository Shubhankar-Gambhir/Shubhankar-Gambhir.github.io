---
title: "Who Frees the Node? A Tag, a Grace Period and a Hazard Pointer"
date: 2026-12-23
categories: [C++, Concurrency]
tags: [concurrency, lock-free, memory-reclamation, aba, hazard-pointers, rcu, hotspot, openjdk, garbage-collection, zgc]
description: >-
  A stress test with a 200 GB Java heap exhausted a separate pool of memory used by
  an OpenJDK garbage collector. The limit came from how a lock-free C++ stack stored its pointers.
image:
  path: /assets/img/og/who-frees-the-node-a-tag-a-grace-period-and-a-hazard-pointer.png
  alt: "Who Frees the Node? A Tag, a Grace Period and a Hazard Pointer"
  hero: false
---

For nearly seven years, Java users could hit a memory limit that existed because of how a C++ stack handled `pop()`.

Run out of mark stack space and [the JVM stopped](https://github.com/openjdk/jdk/blob/jdk-24-ga/src/hotspot/share/gc/z/zMarkStackAllocator.cpp#L73-L90). The error message told you to increase `-XX:ZMarkStackSpaceLimit` and printed the current limit. In the [review that finally got rid of the option](https://mail.openjdk.org/pipermail/hotspot-dev/2025-February/101290.html), Erik Österlund wrote:

> Not to mention that users have no idea what number to put in to this JVM option.

The numbers in this history come from the OpenJDK engineers and users in the linked reports. The C++ example is a correctness test.

## A stack of stacks

ZGC is a low-latency garbage collector in [HotSpot]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}), the C++ virtual machine inside OpenJDK. To [find live objects]({% post_url 2026-10-28-hotspot-for-cpp-programmers-the-queue-inside-a-java-pointer-store %}#finding-live-objects-while-the-program-keeps-running) it follows pointers, starting from roots such as local variables on each thread's stack. When it reaches an object with a hundred children, it needs somewhere to put references to the children it hasn't visited yet. That's a *mark stack*. It lives outside the Java heap.

There are two stacks to keep straight. A thread pushes individual pieces of work into a private array. When that fills, it [publishes the whole array](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/z/zMarkStack.inline.hpp#L119-L144) for a garbage collector worker to pick up. The shared structure holding those arrays is itself a stack, this time a linked list. There are several such work lists, partitioned into *stripes* by [bits of the object's address](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/z/zMarkStack.inline.hpp#L94-L98).

It's the linked list that gave us the flag.

Suppose you and I both want to pop the first node, A. I load the head pointer. Before I can read `A->next`, you pop A. You own the work now. Can you delete A?

If you do, my next instruction can read freed memory. Even if you keep the storage, you can get into trouble. Say I already read `A->next` as B. You pop A, pop B and put A back. My compare-and-swap (CAS) sees A where I left it and installs B as the new head. I've just put a node you own back on the stack. That's [the ABA problem that broke my queue's node pool]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %}).

## How much address fits beside a version?

ZGC's [original JDK 11 implementation](https://github.com/openjdk/jdk/blob/jdk-11-ga/src/hotspot/share/gc/z/zMarkStack.inline.hpp#L81-L103) packed two numbers into the word it compared. The low 32 bits held a version. Each successful push or pop advanced it, so the A I read at version 41 would come back at version 44. My CAS would fail. Like any finite tag, it can wrap.

That leaves 32 bits for the address. ZGC reserved one contiguous range of virtual memory and numbered the stacks within it. In [JDK 24](https://github.com/openjdk/jdk/blob/jdk-24-ga/src/hotspot/share/gc/z/zMarkStack.inline.hpp#L84-L106) you can see it subtract the base and shift right by [11 bits](https://github.com/openjdk/jdk/blob/jdk-24-ga/src/hotspot/share/gc/z/zGlobals.hpp#L74-L75). Stack number 7 starts 14 KiB from the base.

The tag can reject a stale CAS. It can't make `A->next` safe to read. Don't copy the version trick into a Treiber stack and follow a successful pop with `delete`. The old ZGC code had its own allocator and recycled stack storage within that range.

JDK 11 called the option [`ZMarkStacksMax`](https://github.com/openjdk/jdk/blob/jdk-11-ga/src/hotspot/share/gc/z/z_globals.hpp#L56-L58). It [became `ZMarkStackSpaceLimit`](https://github.com/openjdk/jdk/commit/f50c8dddfafd104e48847bea102389a9ee08fbc4) in `jdk-12+7`. The [8 GiB default](https://github.com/openjdk/jdk/blob/jdk-24-ga/src/hotspot/share/gc/z/z_globals.hpp#L44-L46) was a policy choice. Those 32 bits could address far more, but ZGC had to [reserve a contiguous range at startup](https://github.com/openjdk/jdk/blob/jdk-24-ga/src/hotspot/share/gc/z/zMarkStackAllocator.cpp#L42-L55). It committed memory a piece at a time.

## Where the extra work went

HotSpot already had a place where half a word was plenty. In the [2007 source](https://github.com/openjdk/jdk/blob/8153779ad32d1e8ddd37ced826c76c7aafc61894/hotspot/src/share/vm/utilities/taskqueue.hpp#L35-L54), a worker's double-ended queue paired a ring index with a tag. The owner takes tasks from one end and idle workers steal from the other. When [a thief wraps the index](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/shared/taskqueue.inline.hpp#L276-L288), it increments the tag. The array stays put.

Once the ring filled, extra tasks went onto a private overflow stack. One worker could have thousands of tasks nobody else could steal, even with the other workers idle.

In 2016 Thomas Schatzl [changed the way the owner drained that stack](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2016-May/018147.html). Before doing a task itself, the owner tried putting it back where a thief could reach it. On **one application**, Schatzl reported "a 200% overall throughput improvement". The ring hadn't got any bigger.

HotSpot kept its circular adaptation of the Arora, Blumofe and Plaxton deque. In 2020, reviewing a proposed change to the last-item race based on the related Chase-Lev algorithm, Kim Barrett [preferred to](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2020-April/029261.html) "stay close to ABP, rather than use some hybrid."

## Let the reader finish

Barrett took a different approach to a linked stack. In the [2019 review of `LockFreeStack`](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2019-January/024463.html):

> This class doesn't attempt to solve the ABA problem, instead leaving that to the client.

The client was a buffer allocator. A thread that might dereference the head enters a read-side critical section *before* loading it. Returned buffers accumulate on a pending list. Before [moving a batch back to the free list](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/shared/freeListAllocator.cpp#L143-L191), the allocator waits for a *grace period*: every reader that could still have an old pointer must have left its critical section.

HotSpot calls the mechanism `GlobalCounter`. In its [2018 review](https://mail.openjdk.org/pipermail/hotspot-dev/2018-April/031498.html), David Holmes wrote, "Sorry no, I don't understand what this counter is doing at all."

The awkward case is a reader that loads the global generation and gets descheduled before announcing that it's active. A writer removes A, advances the generation, [checks the threads](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/utilities/globalCounter.cpp#L40-L72) and sees no active reader. How can it safely free A?

[Robbin Ehn's walkthrough](https://mail.openjdk.org/pipermail/hotspot-dev/2018-April/031499.html) points out that the reader has only loaded the generation number at this point. It hasn't read the pointer to A yet. A [fence on entry](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/utilities/globalCounter.inline.hpp#L34-L47) keeps that pointer load after the announcement. Together with the writer's ordering, that means if the writer missed the reader, the reader can't pick up the old pointer. [Holmes's reply](https://mail.openjdk.org/pipermail/hotspot-dev/2018-April/031502.html): "Okay I have a better sense of how the access to the data completes the handshake."

A single slow reader can delay reclamation of a whole batch, even if it only needs one node.

## A 200 GB heap and an hour to failure

In 2021 Chao Wang [reported a ZooKeeper stress test](https://bugs.openjdk.org/browse/JDK-8260267) on a 200 GB heap. It ran for about an hour before exhausting mark stack space. The heap size alone couldn't tell you how many objects would be waiting to be traced at the busiest point in the traversal.

Suppose the worker tracing an object sends most of its children to another stripe. It can fill stacks there faster than the worker assigned to that stripe can drain them. One proposal was to push the children onto the first worker's own stripe instead. Per Lidén [tried it on the supplied reproducer](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2021-April/034522.html). Marking took roughly twice as long. The [patch was withdrawn](https://mail.openjdk.org/pipermail/hotspot-gc-dev/2021-April/034525.html).

[Lidén explained why the stacks couldn't simply grow](https://bugs.openjdk.org/browse/JDK-8260267): the stacks shared a base pointer, so the reservation had to fit in one contiguous range.

JDK 17 [let workers take work from their own partially filled stacks](https://github.com/openjdk/jdk/commit/31abe68fa4592a4682f95327b8d5ea056389c50e) instead of flushing them all when their home stripe ran dry. It also [cut down on duplicate work](https://github.com/openjdk/jdk/commit/aba22656829913d5f8d619a184c929a7de8431e4). The limit stayed.

## Give each worker one pointer

By January 2025 [another report had reached OpenJDK](https://bugs.openjdk.org/browse/JDK-8347335). Someone had hit the default limit and didn't know what to set it to. This time the fix removed the reservation. In `jdk-25+12` ZGC switched to [ordinary native allocation and hazard pointers](https://github.com/openjdk/jdk/commit/65f79c145b7b1b32ed064a37ad4d2b6aca935a4c). The flag [became obsolete](https://github.com/openjdk/jdk/blob/jdk-25-ga/src/hotspot/share/runtime/arguments.cpp#L547).

A *hazard pointer* is a slot where I publish the address of a node I'm about to read. Anyone about to free that node has to check my slot first.

[Österlund](https://mail.openjdk.org/pipermail/hotspot-dev/2025-February/101290.html) pointed out that "only GC workers pop entries from the mark stacks." And [this pop](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/z/zMarkStack.cpp#L105-L160) only dereferences the head. It reads the address of the next node without looking inside that node, so one slot per worker suffices.

A push just copies the old head pointer into a fresh node. Compare that with [G1's FIFO]({% post_url 2026-12-23-a-lock-free-queue-with-one-user %}#the-push-that-lost-the-list), where the producer had to write through the old tail pointer and needed protection too.

Here's the pop from my C++17 sketch. Each worker owns a slot indexed by `me`. All atomics use sequential consistency. The sketch assumes you can copy and compare a stale pointer value without dereferencing it, a choice [C++17 leaves to the implementation](https://www.ece.uvic.ca/~frodo/cppdraft/n4659/html/basic.stc#4).

```cpp
    T* pop(std::size_t me) {
        auto& hazard = workers_[me].hazard;
        for (;;) {
            T* p = head_.load();
            hazard.store(p);
            if (!p) return nullptr;               // also clears any previous hazard
            T* current = head_.load();
            if (current != p) continue;           // validate before dereferencing
            T* next = current->next;
            if (head_.compare_exchange_strong(current, next)) {
                hazard.store(nullptr);
                return current;                   // caller must retire, not delete
            }
        }
    }
```

Suppose I load A, publish it in my slot and check the head again. If you popped A before I published it, the second load makes me retry unless the head has that address again. Even if the allocator has reused the address, I haven't read `next` yet. I read the link from the node I've just protected. If I finish validating A before you pop it, your scan has to see my hazard unless I've already finished reading the link and cleared it.

In [ZGC](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/z/zMarkStack.cpp#L146-L159), the winner takes the *mark stack* out of the list node and can immediately start tracing objects. The *list node* goes onto a private list for later deletion. That's what *retire* means. In the sketch the caller reads the payload, leaves `next` alone and calls `retire(me, p)`. Only fresh nodes go into `push()`.

## Back to the logger

Consider a C++ logger where each producer fills a private buffer of trace events for one background writer. A producer can move a `std::unique_ptr<Batch>` into a bounded queue and let the writer destroy the batch after writing it. As long as nobody keeps a pointer into that batch, ownership is straightforward.

Reusing the buffers changes that. If the writer pushes empty batches onto a shared free list, all the producers can pop from it. The logger has only one consumer, but the free list has as many readers as there are producers.

If a producer pauses halfway through a pop, a grace period can hold up a whole batch of returns. A hazard pointer lets the other threads see which particular node it still needs.

In 2019 the engineers working on Java Flight Recorder, HotSpot's event recorder, ran into a publication problem with a single writer. One thread wrote event bytes and advanced a position. Another flushed up to that position. [Denghui Dong asked](https://mail.openjdk.org/pipermail/hotspot-jfr-dev/2019-November/000868.html) whether the position could arrive before the bytes. The [reply](https://mail.openjdk.org/pipermail/hotspot-jfr-dev/2019-November/000869.html) distinguished seeing a position late from seeing it too early. [The fix](https://github.com/openjdk/jdk/commit/d713fb8aa23b2226a53a5f02c719e852e488477a) gave publication release semantics and the reader an acquire.

## The other side of the fence

ZGC [batches retired nodes](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/gc/z/zMarkingSMR.cpp#L59-L95). Once a worker has eight times as many as there are worker slots, it scans the hazard pointers. It deletes the nodes nobody named and keeps the rest.

The harness simulates a reader paused with A in its slot. With two worker slots the first scan runs after 16 retirements, deletes 15 nodes and keeps A. Once the reader clears its slot, another 15 retirements bring the count back to 16. The second scan deletes all 16, including A.

For this to work across threads, I must publish my hazard before I recheck the head. You must unlink the node before you scan for my hazard. Otherwise we could each miss the other's update.

The [initial JDK 25, 26 and 27 releases](https://bugs.openjdk.org/browse/JDK-8391060) had the reader's fence but lacked the ordering on the reclaiming side. A use-after-free was possible. The [fix in `jdk-28+14`](https://github.com/openjdk/jdk/commit/8ca671b95ffd6df058284693750372c916bb8285) adds one fence per batch, just before the scan. The issue lists backports; check your update build separately. My sketch uses a sequentially consistent CAS and sequentially consistent loads for that scan, so it needs no separate fence.

---

**Examples from the series**

| Situation | Start with | Reconsider when | HotSpot example |
|---|---|---|---|
| Writer falls behind | Bound the queue and name a loss policy | Every record must survive | [Pick Two]({% post_url 2026-11-12-pick-two-what-your-queue-does-when-the-consumer-falls-behind %}) |
| Requests rarely overlap | One slot if callers wait | A blocked request must be skippable | [Two Commits, One Day]({% post_url 2026-12-22-two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted %}) |
| Too many handoffs | Private buffers | Partial batches hide work | [A Lock-Free Queue With One User]({% post_url 2026-12-23-a-lock-free-queue-with-one-user %}) |
| A reader may still hold a node | Keep storage stable or defer reuse | You can protect individual nodes instead of waiting for every old reader | [ZGC's mark stacks](#give-each-worker-one-pointer) |

---

[OpenJDK source](https://github.com/openjdk/jdk): code links use release tags or individual commits. The [C++17 stress harness](https://github.com/Shubhankar-Gambhir/Shubhankar-Gambhir.github.io/blob/d0a4d8a6552da773c4910ece942b9915e04e9a36/tools/hotspot_series/sketches/who-frees-the-node-a-tag-a-grace-period-and-a-hazard-pointer.cpp) runs four workers, each pushing and popping 125,000 fresh nodes. Tested with GCC 14.3.0 under ThreadSanitizer and, separately, AddressSanitizer with UBSan. These checks don't prove the memory ordering correct.

**Previously:** [A Lock-Free Queue With One User]({% post_url 2026-12-23-a-lock-free-queue-with-one-user %})
