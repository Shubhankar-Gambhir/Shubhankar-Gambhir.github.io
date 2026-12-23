---
title: "Two Commits, One Day: The Queue HotSpot Added and the Queue It Deleted"
date: 2026-12-22
categories: [C++, Concurrency]
tags: [concurrency, queue, producer-consumer, condition-variable, lock-free, hotspot, jvm, openjdk]
description: >-
  Two consecutive OpenJDK commits turned two slots into a queue and a queue into one slot.
  Why both made sense, and how an empty queue fooled the thread waiting for work to finish.
image:
  path: /assets/img/og/two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted.png
  alt: "Two Commits, One Day: The Queue HotSpot Added and the Queue It Deleted"
  hero: false
---

On 29 September 2020, Robbin Ehn [turned two slots into a queue](https://github.com/openjdk/jdk/commit/6bddeb709d1d263d0d753909cabce7e755e7e27d) in HotSpot and, 46 minutes later, [turned a queue into one slot](https://github.com/openjdk/jdk/commit/431338bcb3c2979fff049f625da732955bdbeffe).

The commits are consecutive in OpenJDK's history and first appeared in `jdk-16+18`. Read the two reviews and you'll find the same assumption in both: having several requests waiting at once would be rare. Why delete one queue and build the other?

Start with the second commit. HotSpot, the C++ virtual machine inside OpenJDK, has a dedicated thread called the VM thread. Other threads send it *VM operations*, often for work that requires every application thread to stop at a [safepoint]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}#stopping-threads-safepoints-and-handshakes).

## Every eleventh pick

In November 2000 [a garbage collector test hung](https://bugs.openjdk.org/browse/JDK-4390175) on a 550 MHz Pentium III. One thread allocated memory in a loop. An alarm thread was supposed to wake up and stop it.

The VM thread had two linked lists of requests and always looked at the high-priority list first. The allocation loop kept that list supplied with safepoint operations. The alarm thread woke up, but to continue it needed the VM thread to convert a compiled stack frame back to an interpreted one. That request went on the low-priority list.

The only thread that could stop the flood was stuck behind it.

Hui Huang found a Linux scheduling bug that made things worse, then in May 2001 wrote down the problem with the queue itself: "A steady stream of high priority operations can lock out lower priority operations."

The JDK 1.4 fix was a counter. Check the high-priority list first ten times, then give the low-priority list first pick on the eleventh. You can still see [the counter and the bug number](https://github.com/openjdk/jdk/blob/6bddeb709d1d263d0d753909cabce7e755e7e27d/src/hotspot/share/runtime/vmThread.cpp#L121-L140) in the tree exactly one commit before the queue disappeared.

## What the queue used to buy you

For one thing, you could submit a request and get on with your day. The caller allocated the operation on the heap, handed it off and returned. A [comment at one call site](https://github.com/openjdk/jdk/blob/6230791e9ef5767745f14c46b51548c842ba6082/src/hotspot/share/runtime/synchronizer.cpp#L1001-L1006) spelled out the ownership rule: "The VMThread will delete the op when completed."

In November 2019, with the CMS garbage collector gone, [Ehn proposed dropping asynchronous VM operations](https://bugs.openjdk.org/browse/JDK-8234086). If the caller had to wait anyway, the request could live on its stack.

One caller couldn't wait. It switched to setting a flag and waking the VM thread directly. David Holmes [doubted](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2019-November/037141.html) that this "really amounts to a simplification". And what about the WatcherThread, which runs periodic tasks? With a non-default startup delay, it could now sit waiting for a safepoint to enable an optimization called biased locking. [What happened to the other periodic tasks](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2019-November/037173.html) in the meantime?

[Ehn put numbers on it](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2019-November/037175.html). The timer resolution was 10 ms and the safepoint normally took less than 1 ms. Holmes [let it go](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2019-November/037234.html), and the asynchronous modes disappeared in `jdk-14+26`.

The queue also let the VM thread batch requests. If three operations needed the world stopped, why stop it three times? In June 2020 Erik Österlund [asked for a way to opt garbage collection out](https://bugs.openjdk.org/browse/JDK-8247179), then [proposed deleting batching altogether](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2020-June/040250.html):

> It's an optimization opportunity that almost never kicks in, especially after biased locking has been fixed to use handshakes (and soon removed). Yet it has caused several bugs over the years where assumptions break when operations are coalesced once in a blue moon.

Holmes had added that batching code in 2006. [A few test runs](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2020-June/040266.html) still turned up two tests where operations queued up, but neither worried Holmes. HotSpot stopped batching in `jdk-16+3`.

## 09:37 UTC: One slot

By September every caller submitting a VM operation waited for its own result, and the VM thread took one request at a time. [Ehn's patch](https://bugs.openjdk.org/browse/JDK-8212107) deleted both lists, the priorities and the tickets used to track completion. Holmes [asked what had replaced them](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043391.html).

The answer was [one pointer protected by a monitor](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/runtime/vmThread.cpp#L339-L366). Think `std::mutex` and `std::condition_variable`. A requester waits for the pointer to be null, installs the address of its stack object and wakes the VM thread. Then it waits again, this time for the pointer to stop pointing at *its* request.

Why not wait for null again? Suppose I submit A and you submit B. The VM thread finishes A, [clears the slot and wakes us both](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/runtime/vmThread.cpp#L437-L441). You get the mutex first and install B. By the time I get it, the slot is full again. I can still go home: the VM thread couldn't have let you install B until it had finished with A.

Dan Daugherty [spotted the price](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043707.html). If ten threads want the slot, every completion wakes the lot and only one gets to install a request. [Holmes's reply](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043716.html): "we no longer need a queue because we rarely have >1 VM-operations in-flight."

Coleen Phillimore [asked for a counter](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043527.html) to check that assumption. The [code that shipped](https://github.com/openjdk/jdk/blob/431338bcb3c2979fff049f625da732955bdbeffe/src/hotspot/share/runtime/vmThread.cpp#L346-L356) times installation and logs each failed attempt. [Ehn reported](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043740.html):

> When I do stress test I have not been able to produce a thread printing "A VM operation already set, waiting" twice in a row.

## 08:50 UTC: A thread stuck in a socket read

Now go back one commit. A *handshake* asks for work against a particular Java thread. The target can do the work itself, or another thread can sometimes do it on the target's behalf. In 2020 each target had [two slots](https://github.com/openjdk/jdk/blob/6d19fe65d1c1d8f41fd2f18afd09de134912505f/src/hotspot/share/runtime/handshake.hpp#L66-L72), one for handshakes from the VM thread and one for direct requests from other Java threads. You couldn't use the second as overflow for the first.

Ehn was adding asynchronous handshakes. The caller could return immediately, but only the target could execute the request. [The review](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043183.html) gives the awkward case: the target might block on a socket for the rest of the JVM's life.

That's fine for a request to suspend the thread. It's already stopped. The [guarantee you need](https://bugs.openjdk.org/browse/JDK-8238761) is that it'll handle the request before it goes back to running Java code.

But suppose that request, A, occupies the slot you need for B, a synchronous operation another thread could perform right away. A keeps B out. Swapping the slot for a strict FIFO lets B in, then leaves it stuck behind A.

HotSpot gave each target a [queue that lets a consumer skip entries](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/utilities/filterQueue.hpp#L31-L34). In the [2020 implementation](https://github.com/openjdk/jdk/blob/6bddeb709d1d263d0d753909cabce7e755e7e27d/src/hotspot/share/runtime/handshake.cpp#L378-L405), the target could take either request. A helper could skip A and take B.

That surprised even the reviewers. When Man Cao [proposed letting helpers run asynchronous operations too](https://bugs.openjdk.org/browse/JDK-8267079) in 2021, Holmes [asked](https://mail.openjdk.org/pipermail/hotspot-dev/2021-May/052158.html), "I thought we had to preserve the order of handshake operations?" [Cao pointed out](https://mail.openjdk.org/pipermail/hotspot-dev/2021-May/052162.html) that mixed requests could already run out of order. The proposal was withdrawn.

Producers push onto the newest end of the list with a compare-and-swap. The consumer takes the target's handshake lock and [walks the list](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/utilities/filterQueue.inline.hpp#L118-L138), keeping the *last* match it sees. That's the oldest request it's allowed to run. My reading is that a lock-free pop wouldn't save much here: the helper needs the lock to claim the target anyway.

Holmes [asked about the backoff in the compare-and-swap loop](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043394.html): "Was the need for spinwaits identified through benchmarking? Do you really expect this to be hot?"

["No and no."](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043433.html)

Ehn [estimated](https://mail.openjdk.org/pipermail/hotspot-dev/2020-September/043826.html) that "99% of the time the queue is empty". A thread can check that without taking the lock. What that check actually tells you turned out to be the hard part.

## The gap between popping and finishing

In May 2021 [an assertion failed in testing](https://bugs.openjdk.org/browse/JDK-8266557). Consider a helper running the only pending handshake. It takes the lock, pops the request and starts executing it. The queue is now empty, but the helper is still working on the target's behalf.

To decide whether it could resume, the target checked the lock and the queue without taking the lock itself. [Holmes explained the catch](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2021-May/048393.html): `Mutex::is_locked()` "can return false when the Mutex actually is locked." Both checks could say the coast was clear.

[Ehn changed the order](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2021-May/048299.html). Peek at the request, execute it, *then* remove it. Now the request stays visible to the target throughout the work. [When asked why](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2021-May/048553.html), Ehn put it this way:

> If has_operation() returns false we continue out of the transition into an unsafe state. Thus has_operation() must return true until it is safe to do so.

Patricio Chilano Mateo [suggested a fence](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2021-June/048849.html) that would let the helper keep popping first. [Ehn objected](https://mail.openjdk.org/pipermail/hotspot-runtime-dev/2021-June/049018.html): "But that would be relying on implementation details of a generic queue."

The fix shipped in `jdk-17+26`. Look at [the helper in JDK 27](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/runtime/handshake.cpp#L733-L740) next to the VM thread's slot. Both leave the request in place until the work is done.

## What else does the consumer need to know?

The [HotSpot primer]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}#tiered-compilation) left a question open about the just-in-time compiler. Why lock a whole queue of methods waiting for compilation? A method can get hotter while it waits. Since [2011](https://mail.openjdk.org/pipermail/hotspot-compiler-dev/2011-March/004826.html), the tiered compiler has [scanned under the lock](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/compiler/compilationPolicy.cpp#L691-L743) to update rates and discard stale tasks. A `std::priority_queue` scored at insertion would miss those changes.

[Contention at startup](https://bugs.openjdk.org/browse/JDK-8320283) led to experiments with lock-free submission. On the experimental Leyden branch, [a test hung](https://bugs.openjdk.org/browse/JDK-8348960) with the compilers idle. Discarding a stale task had left someone waiting for its result.

Sometimes the consumer doesn't need individual requests at all. My reading of [Java Flight Recorder's post box](https://github.com/openjdk/jdk/blob/815ff4dc327fe17f2433c7d115a5a503af10f3c4/src/hotspot/share/jfr/recorder/service/jfrPostBox.cpp#L87-L153) is that a bit per kind of work is enough for its asynchronous notifications. In C++ you can post with `fetch_or` and collect with `exchange(0)`. Ten identical notifications before collection become one bit. You couldn't do that with ten callers each expecting a different result.

## Trying the slot in C++

Here's the VM thread's arrangement in C++17, with a separate condition variable for the server and the counter Phillimore asked about. Each caller keeps its own request alive until `submit_and_wait` returns. The callback mustn't throw or submit another request to the same server.

```cpp
struct Request {                              // lives on the requester's stack
    std::function<void()> work;
};

class OneSlot {
    std::mutex m_;
    std::condition_variable server_cv_;       // the server waits here for a request
    std::condition_variable requester_cv_;    // requesters wait here: to install, then to finish
    Request* slot_ = nullptr;                 // capacity one
    bool stop_ = false;
    std::uint64_t waited_behind_ = 0;         // requests that found the slot taken
public:
    void submit_and_wait(Request& r) {        // any number of requesters
        std::unique_lock lk(m_);
        if (slot_ != nullptr) ++waited_behind_;
        requester_cv_.wait(lk, [&] { return slot_ == nullptr; });
        slot_ = &r;
        server_cv_.notify_one();
        requester_cv_.wait(lk, [&] { return slot_ != &r; });  // cleared only after the work
    }
    void serve_loop() {                       // exactly one server
        std::unique_lock lk(m_);
        for (;;) {
            server_cv_.wait(lk, [&] { return slot_ != nullptr || stop_; });
            if (slot_ == nullptr) return;     // stopped with nothing pending
            Request* r = slot_;
            lk.unlock();
            r->work();                        // outside the lock; r's owner is still waiting
            lk.lock();
            slot_ = nullptr;                  // "done" and "slot free" in one store
            requester_cv_.notify_all();
        }
    }
    void stop() {                             // call once every requester has returned
        std::lock_guard lk(m_);
        stop_ = true;
        server_cv_.notify_one();
    }
    std::uint64_t waited_behind() {
        std::lock_guard lk(m_);
        return waited_behind_;
    }
};
```

The server drops `m_` while it calls `work()`. Why can the requester safely read the result? The server locks `m_` again, clears the slot and releases the mutex when it waits for more work. The requester has to reacquire that same mutex before it can see that its request is gone. That also makes the server's writes visible to it.

Notice who shares `requester_cv_`. One thread wants its request back. The others want to install theirs. A `notify_one()` could wake a new submitter and leave the owner of the completed request asleep. The server wakes them all. There's no guarantee they'll get the slot in arrival order.

Before replacing [a mutex and a deque]({% post_url 2026-07-07-a-deep-dive-into-producer-consumer-queues %}), count how often a request arrives while another is outstanding. Include the one the consumer is working on. If you only count entries left in the deque, a busy server can look idle on every sample.

Try it under ordinary load and in a burst. If almost every arrival finds the server idle, callers can wait and you don't owe them FIFO order, try the slot. Then check `waited_behind()` against the number of submissions. If a single stalled request can hold up unrelated work, try the socket example before you trust the average.

---

[OpenJDK source at `jdk-27-ga`](https://github.com/openjdk/jdk/tree/jdk-27-ga). The timing estimates come from the linked reviews. The [C++17 stress harness and flag mailbox](https://github.com/Shubhankar-Gambhir/Shubhankar-Gambhir.github.io/blob/607af12b369206517836a1fd94c6888f03c87d9f/tools/hotspot_series/sketches/two-commits-one-day-the-queue-hotspot-added-and-the-queue-it-deleted.cpp) check that 16 callers each get 10,000 requests served exactly once and see the results. Tested with GCC 14.3.0 under ThreadSanitizer and, separately, AddressSanitizer with UBSan. No throughput benchmarks here.

**Previously:** [Pick Two: Grow, Drop, or Stall]({% post_url 2026-11-12-pick-two-what-your-queue-does-when-the-consumer-falls-behind %})

**Next:** [A Lock-Free Queue With One User]({% post_url 2026-12-23-a-lock-free-queue-with-one-user %})
