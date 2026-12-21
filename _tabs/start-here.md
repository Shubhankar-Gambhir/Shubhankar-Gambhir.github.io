---
title: Start Here
layout: archives
icon: fas fa-compass
order: 0
---

I write about C++, performance, and the engineering decisions inside OpenJDK. If you're new here, pick a question that interests you.

[Browse all posts ↓](#all-posts)

**If you only read one post**, try [The 0.48 ns Ghost]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}). I thought a compiler upgrade had made virtual dispatch faster. Then I checked where the linker had put the function.

## Why is my benchmark lying to me?

1. [The 0.48 ns Ghost]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}): Why the same timing gap kept showing up no matter how often I ran the benchmark.
2. [The Alignment Cliff]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %}): Moving a 38-byte function four bytes was enough to slow it down, but the hardware counters ruled out my first explanation.
3. [What `dynamic_cast` Costs]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}): I blamed the difference between two machines on their CPUs until I checked which version of libstdc++ each had loaded.

## Should I replace my mutex with atomics?

1. [What Does a Lock Actually Cost?]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}) Start with a shared counter on x86 and ARM and see what happens when a second thread joins in.
2. [Lock-Free Is Not Free]({% post_url 2026-07-16-lock-free-is-not-free-aba-tagged-pointers-and-a-bounded-ring %}): My lock-free free list passed its tests, then one run delivered just 8,815 of 800,000 items.
3. [Taking the Lock Out of the Pool]({% post_url 2026-08-04-taking-the-lock-out-of-the-pool-and-building-a-ring-instead %}): The lock-free pool beat the single-mutex pool in all nine thread mixes on one machine and only two on the other.

## How does a million-line C++ project solve these problems?

1. [A Million Lines, No `std::mutex`]({% post_url 2026-10-13-hotspot-for-cpp-programmers-a-million-lines-without-std-mutex %}): Why HotSpot, the C++ virtual machine inside OpenJDK, needs to know when a thread is waiting for a lock.
2. [The Queue in a Pointer Store]({% post_url 2026-10-28-hotspot-for-cpp-programmers-the-queue-inside-a-java-pointer-store %}): Follow a single Java assignment down to the instructions that save the old pointer for the garbage collector.
3. [Pick Two: Grow, Drop, or Stall]({% post_url 2026-11-12-pick-two-what-your-queue-does-when-the-consumer-falls-behind %}): Five years of review threads show why HotSpot's logging team changed its mind about which messages to lose when the buffer fills up.

## What does disabling a C++ language feature actually buy?

1. [The Null Slot]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}): If turning off run-time type information with `-fno-rtti` leaves the vtable the same size, where do the savings come from?
2. [What `dynamic_cast` Costs]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}): Compare a checked cast with the single bit test HotSpot uses in its garbage collector hierarchy.
3. [Life After `-fno-rtti`]({% post_url 2026-09-02-what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti %}): Turning off RTTI on Windows made OpenJDK's debugger mistake one kind of thread for another.
