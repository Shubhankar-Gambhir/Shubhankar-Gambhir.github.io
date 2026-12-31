---
title: "You Took the Locks in the Right Order. Then You Called wait()"
date: 2026-12-31 23:00:00 +0530
categories: [C++, Concurrency]
tags: [concurrency, mutex, condition-variable, deadlock, lock-ordering, threadsanitizer, hotspot, debugging, benchmarks]
description: >-
  A condition variable gives your mutex back by locking it again, and that hidden lock can
  be in the wrong order. Here's how to catch it before the thread goes to sleep, and a
  deadlock that no lock order will catch.
image:
  path: /assets/img/og/you-took-the-locks-in-the-right-order-then-you-called-wait.png
  alt: "You Took the Locks in the Right Order. Then You Called wait()"
  hero: false
---

This program has one thread. It locks A, then B, and ThreadSanitizer (TSan) says it could deadlock.

```cpp
#include <chrono>
#include <condition_variable>
#include <mutex>

int main() {
    std::mutex a, b;
    std::condition_variable cv;

    std::unique_lock outer(a);
    std::unique_lock inner(b);

    cv.wait_for(outer, std::chrono::milliseconds(1), [] { return false; });
}
```

I built it with GCC 13.4.0 and `-std=c++17 -O1 -g -pthread -fsanitize=thread`. This is the report, with addresses and most of the stack frames cut:

```text
WARNING: ThreadSanitizer: lock-order-inversion (potential deadlock)
  Cycle in lock order graph: M0 => M1 => M0
  Mutex M1 acquired here while holding mutex M0 in main thread:
    ...
  Mutex M0 acquired here while holding mutex M1 in main thread:
    #0 pthread_cond_timedwait
```

M0 is A and M1 is B. No line of mine locks A while holding B, but `wait_for` does. It releases A so that another thread can change the predicate, sleeps, and has to own A again before it can return. B was held the whole time, so A gets locked second.

Pass `inner` instead of `outer` and the report goes away. Now B is the one released and retaken, and A then B is the order the program already uses.

## The check that never runs

In [an earlier post]({% post_url 2026-12-22-your-mutex-doesnt-know-it-can-deadlock %}) I wrote a `ranked_mutex` that knows its place in the lock order. Each mutex gets a rank, and a blocking `lock()` aborts unless the new mutex ranks below everything the thread already holds. With A at 20 and B at 10, A then B is fine, and B then A aborts the first time it runs.

It works with `std::condition_variable_any`, which gets your mutex back by calling its `lock()`. So if a thread holds both and waits on A, the check fires when the thread wakes up:

```text
ranked_mutex: acquiring "A" (rank 20) while holding "B" (rank 10)
```

Here the thread doesn't wake up:

```cpp
#include "locking/ranked_mutex.hpp"

#include <condition_variable>
#include <thread>

sync_bench::ranked_mutex a{20, "A"}, b{10, "B"};
std::condition_variable_any cv;
bool ready = false;

void notifier() {
    std::lock_guard la(a);
    std::lock_guard lb(b);
    ready = true;
    cv.notify_one();
}

int main() {
    std::unique_lock outer(a);
    std::unique_lock inner(b);
    std::thread t(notifier);

    cv.wait(outer, [] { return ready; });

    inner.unlock();
    outer.unlock();
    t.join();
}
```

| Waiter | Notifier |
|---|---|
| Locks A, then B | |
| `wait` releases A and sleeps, still holding B | |
| | Locks A |
| | Blocks on B |

The notifier takes the locks in the right order. It gets A, then needs B from a thread that won't wake up until the notifier has finished with B. The program hangs without printing anything, because the rank check is inside `lock()` and the waiter never gets that far.

TSan is silent as well when I swap in plain `std::mutex`. It reports orders it has seen, and the acquisition that would complete the cycle hasn't happened.

## Adding a timeout

Suppose the wait has a limit:

```cpp
cv.wait_for(outer, std::chrono::milliseconds(100), [] { return ready; });
```

The waiter now wakes up after 100 ms whether or not anyone notifies it. Before `wait_for` can return, though, it has to lock A. The notifier has A and is still blocked on B. With `std::mutex`, a call with a 100 ms timeout never comes back. The limit applies to the sleep, and getting the mutex back can take as long as it likes.

Waking up is enough for `ranked_mutex`, which finally reaches its check and aborts. For TSan it depends on which condition variable you use. In every row here the thread holds A and B and waits on A. The `ranked_mutex` column uses `condition_variable_any`, and "native" is `std::condition_variable`:

| Notifier | `ranked_mutex` | TSan, `_any` | TSan, native |
|---|---|---|---|
| Needs only A | Aborts on waking | Reports | Reports |
| Needs A, then B | **Hangs** | **Hangs, silent** | **Hangs, silent** |
| Same, 100 ms timeout | Aborts on waking | Reports, then hangs | **Hangs, silent** |

Each cell was the same in five runs with GCC 13.4.0 and five with GCC 14.3.0.

The last row comes down to who retakes the mutex. In libstdc++, `condition_variable_any` [calls your mutex's `lock()` itself](https://github.com/gcc-mirror/gcc/blob/releases/gcc-13.4.0/libstdc%2B%2B-v3/include/std/condition_variable#L254-L316). TSan sees an ordinary `pthread_mutex_lock` and checks its graph before letting the call block. A plain `std::condition_variable` leaves that job to glibc, inside `pthread_cond_timedwait`. TSan's [interceptor for that function](https://github.com/gcc-mirror/gcc/blob/releases/gcc-13.4.0/libsanitizer/tsan/tsan_interceptors_posix.cpp#L1231-L1253) updates the graph after the real call returns, and this one is stuck inside it.

## HotSpot had the same problem

I took the ranking idea from OpenJDK's HotSpot JVM, whose internal locks have worked this way for years. Until November 2020 its check for waits also ran too late. From [the pull request that moved it](https://github.com/openjdk/jdk/pull/1242):

> For the wait() case there is a similar situation, where we check that a thread waits on the Monitor with less rank from all the locks it owns after the underlying PlatformMonitor wait() call returns. Since doing those checks there might be already too late I moved them to the beginning of the respective lock/wait methods.

That shipped in JDK 16. A `Monitor` in HotSpot is a mutex and a condition variable in one object, and [JDK 27's `Monitor::wait`](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L235-L270) still checks first. Cut down to the lines that matter here:

```cpp
assert_owner(self);
check_rank(self);
// ...
wait_status = _lock.wait(timeout);
```

For a waiting thread, [`check_rank`](https://github.com/openjdk/jdk/blob/jdk-27-ga/src/hotspot/share/runtime/mutex.cpp#L434-L453) skips the monitor being waited on and finds the lowest-ranked lock among the rest. If that lock doesn't rank above the monitor, a debug build stops with "Should wait on the least ranked monitor from all owned locks." One of the [unit tests](https://github.com/openjdk/jdk/blob/jdk-27-ga/test/hotspot/gtest/runtime/test_mutex.cpp#L176-L190) is close to the program at the top of this post: a single thread locks the higher monitor, then the lower one, and waits on the higher one for a millisecond.

## Checking before the sleep

I wanted the same thing for `ranked_mutex`. `condition_variable_any` accepts any type with `lock()` and `unlock()`, so my first version passed it a small adapter whose `unlock()` checked the rank before unlocking the real mutex. The library only calls `unlock()` when the thread is about to wait. If the predicate is already true, nothing is released and nothing needs checking.

It aborted before the sleep in all three rows of that table, and the check compiled out with `NDEBUG` defined. Then I measured it. The check was cheap, but `condition_variable_any` wasn't. Since it has to work with any mutex, libstdc++ gives it [a `std::mutex` of its own](https://github.com/gcc-mirror/gcc/blob/releases/gcc-13.4.0/libstdc%2B%2B-v3/include/std/condition_variable#L251-L252), and every wait and every notify locks that one too. `NDEBUG` does nothing about it.

A `ranked_mutex` already has a `std::mutex` inside, which is all a native `std::condition_variable` needs. [The second version](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/246f3c018bb27de66c2536fb78a4926ae4e45bc7/locking/ranked_condition_variable.hpp) lends it out for one wait at a time:

```cpp
struct Lent {
    std::unique_lock<std::mutex> native;
    explicit Lent(Lock& lock) : native(checked(lock)._m, std::adopt_lock) {}
    ~Lent() { native.release(); }
};

void wait(Lock& lock) {
    Lent lent(lock);
    cv_.wait(lent.native);
}

template <class Predicate>
void wait(Lock& lock, Predicate ready) {
    while (!ready()) wait(lock);
}
```

`Lock` is `std::unique_lock<ranked_mutex>`, and `checked()` aborts if the rank is wrong. `adopt_lock` tells the second `unique_lock` that the mutex is already held, and `release()` lets go of it without unlocking. If you forget the `release()`, the mutex is unlocked twice. glibc didn't complain when I tried that. The test that caught it has a second thread check that the mutex is still locked after the wait.

`ranked_mutex` keeps a per-thread list of the locks it holds, and you might expect the wrapper to take A off that list for the duration of the wait. It doesn't have to. Only the waiting thread reads its own list, and by the time it's awake again it owns A again.

Make `cv` in the second program a `ranked_condition_variable`, and it stops before it can hang:

```text
ranked_condition_variable: waiting on "A" (rank 20) while holding "B" (rank 10)
```

There's one thing `condition_variable_any` allows that this version doesn't. Threads waiting on it at the same time must all use the same mutex, as with any `std::condition_variable`.

## What it costs

These are median nanoseconds on a Xeon Gold 6130, with no other locks held. The first three columns are release builds (`-O3 -DNDEBUG`), and the last is `-O3` with the rank check on.

| Operation | Native | `_any` | Wrapper | Wrapper, checked |
|---|---:|---:|---:|---:|
| Predicate already true | 3.67 | 4.05 | 3.65 | 3.67 |
| `notify_one`, nobody waiting | 5.74 | 32.54 | 5.74 | 6.65 |
| Timed-out wait, no sleep | 536 | 624 | 535 | 537 |
| Handoff between two threads | 4548 | 4824 | 4480 | 4533 |

The third row uses a deadline before 1970. glibc sees that it has passed and skips the sleep, which leaves the cost of releasing and retaking the mutex. In the last row two threads on separate cores take turns waking each other.

In a release build my first version ran the same instructions as `condition_variable_any`, so the second column is what it cost: 88 ns more for a wait that doesn't sleep, and about 6% more for a handoff. The second version is level with the native one. It looks 67 ns faster on the handoff, but with 15 other locks held the gap was 3 ns the other way. Two of the variants I timed compile to identical instructions, and they came out 53 ns apart.

The check itself scans the list of held locks, so it gets slower as you hold more. With 15 others held, the checked build took 557 ns for the wait that doesn't sleep, against 536 for the native one. In the handoff I couldn't see it at all.

These numbers are from one x86 machine. When I ran the first post's benchmarks on two rented ARM instances, they mostly disagreed with each other about whether the rank check cost anything, so I wouldn't carry small differences like these over to other hardware.

## Waiting on the right mutex

Go back to the program that hangs and pass `inner` to `wait`. The waiter now releases B and sleeps holding A. B ranks below A, so the check passes.

| Waiter | Notifier |
|---|---|
| Locks A, then B | |
| `wait` releases B and sleeps, still holding A | |
| | Blocks on A |

It still hangs. TSan has nothing to say and neither does the wrapper, because both threads take A before B every time, including inside `wait`. The waiter needs the notifier to run, and that isn't a lock. Nothing in the program says which thread is going to set `ready`, or which mutexes it needs to get there.

HotSpot's rule allows this too. [Another of its tests](https://github.com/openjdk/jdk/blob/jdk-27-ga/test/hotspot/gtest/runtime/test_mutex.cpp#L162-L174) holds the higher monitor, waits on the lower one, and expects that to pass.

A timeout does help here. When it expires, B is free, so the waiter gets it back, returns `false`, and can let go of A. You could also refuse to wait while holding any second lock. That would catch this hang, and it would also reject waits that are fine because the notifier only needs B. If the waiter can release A before it waits, you don't have to work out which kind you have.

---

[Companion repository and build commands](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/246f3c018bb27de66c2536fb78a4926ae4e45bc7) · [Benchmark CSV](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/blob/246f3c018bb27de66c2536fb78a4926ae4e45bc7/results/locking/xeongoldgc01-055b5d5-wait.csv)

Run `make test-locking test-locking-tsan codegen-locking` for the tests, and `make bench-wait-smoke` followed by `scripts/run_wait.sh` for the benchmark. To build the second program, add `-I` with the path to the repository. For the TSan columns, replace `ranked_mutex` with `std::mutex`. Run the hanging versions under `timeout`.

Benchmarks: Intel Xeon Gold 6130 at 2.10 GHz, Linux 4.18, glibc 2.28, GCC 13.4.0, `-std=c++17 -Wall -Wextra -pthread -static-libstdc++ -falign-functions=64 -falign-loops=64`, no `-march`. Each configuration ran in seven separate processes in shuffled order. A process does one warmup of a tenth of the iterations, then three timed runs, and reports their median; the tables show the median of the seven. Iterations per run: 5M for the first two rows, 300K for the wait that times out, 50K round trips for the handoff. Threads were pinned to CPUs 0 and 2, two cores on the same socket.

The hang and TSan experiments ran on an AMD EPYC virtual machine with Linux 5.15 and glibc 2.35.

**Previously:** [Your Mutex Doesn't Know It Can Deadlock]({% post_url 2026-12-22-your-mutex-doesnt-know-it-can-deadlock %})
