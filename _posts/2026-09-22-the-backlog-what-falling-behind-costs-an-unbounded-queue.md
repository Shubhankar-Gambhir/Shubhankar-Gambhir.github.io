---
title: "The Backlog: What Falling Behind Costs an Unbounded Queue"
date: 2026-09-22
categories: [C++, Performance]
tags: [concurrency, queue, payload, memcpy, glibc, malloc, page-faults, ring-buffer, benchmarks, arm]
description: >-
  A queue benchmark consumed 64.6 GB in 38 seconds before Linux killed the process.
  A version that copied each 4 KB item after unlocking completed on a third ARM instance.
image:
  path: /assets/img/og/the-backlog-what-falling-behind-costs-an-unbounded-queue.png
  alt: "The Backlog: What Falling Behind Costs an Unbounded Queue"
  hero: false
---

One configuration failed to finish on both of my first two ARM instances.

With sixteen producers, sixteen consumers and 4 KB items, `TwoLockQueue` ran out of memory with glibc configured to retain more unused heap memory. In a manual reproduction the process reached 64.6 GB of resident memory in 38 seconds before Linux killed it.

I used a [third Neoverse-N1 instance](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de/results/arm/w3) to finish the missing measurements. The version that copied each item after releasing the head lock finished at 889 ns per item.

For `std::array<char, N>`, all five queues copy each item twice: into storage the queue owns on push, and out to the consumer on pop. They differ in what they hold while they copy. `TwoLockQueue` moves the value out while it holds the head lock, so every other consumer waits through the copy; `TwoLockQueueDeferred` moves the value after unlocking and uses a reference count to keep the node alive during the copy. That also changes the node size and adds two atomic decrements per successful pop. The other three are a `std::deque` behind one mutex (`MutexQueue`), a linked list behind one mutex (`MutexLinkedQueue`), and a bounded ring buffer.

On a two-socket Xeon, [moving that one copy out of the lock]({% post_url 2026-09-10-the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue %}) gave a 1.54x speedup at 4 KB with four producers and four consumers in the “trimming off” runs. Heap trimming lets glibc return unused memory at the top of a heap to the kernel. For the 8-byte to 4 KB sweep, “trimming off” means I set `glibc.malloc.trim_threshold` to 16 GiB and `glibc.malloc.top_pad` to 1 GiB together. I didn't isolate their individual effects. With glibc 2.28's defaults, the same queue could take seven times as long in another process.

## What the Copy Compiles To

On the Xeon, GCC 13.4.0 without `-march` copied a 64-byte array with four pairs of 16-byte SSE2 loads and stores:

```nasm
move64(std::array<char, 64>&, std::array<char, 64>&):
        movdqu  (%rsi), %xmm0        # load bytes 0-15 of the source (unaligned)
        movups  %xmm0, (%rdi)        # store them to the destination
        movdqu  16(%rsi), %xmm1      # load bytes 16-31
        movups  %xmm1, 16(%rdi)      # store bytes 16-31
        movdqu  32(%rsi), %xmm2      # load bytes 32-47
        movups  %xmm2, 32(%rdi)      # store bytes 32-47
        movdqu  48(%rsi), %xmm3      # load bytes 48-63
        movups  %xmm3, 48(%rdi)      # store bytes 48-63
        ret                          # return to caller
```

The unrolling continues to 256 bytes (sixteen pairs). From 512 bytes up, GCC 13.4.0 switches to a string instruction for the middle and patches the ends by hand:

```nasm
move4096(std::array<char, 4096>&, std::array<char, 4096>&):
        movq    (%rsi), %rax         # load the first 8 bytes of the source
        movq    %rdi, %rcx           # remember the original destination
        leaq    8(%rdi), %rdi        # destination + 8
        movq    %rax, -8(%rdi)       # store the first 8 bytes
        movq    4088(%rsi), %rax     # load the last 8 bytes of the source
        movq    %rax, 4080(%rdi)     # store the last 8 bytes
        andq    $-8, %rdi            # round the destination down to 8-byte alignment
        subq    %rdi, %rcx           # rcx = how far the alignment moved it (negative)
        subq    %rcx, %rsi           # move the source pointer by the same amount
        addl    $4096, %ecx          # bytes left for the bulk copy
        shrl    $3, %ecx             # convert to 8-byte words
        rep movsq                    # copy rcx words from (%rsi) to (%rdi)
        ret                          # return to caller
```

[See all five sizes on Compiler Explorer](https://godbolt.org/z/Pc6j9bbTq) (GCC 13.4.0, `-std=c++17 -O2`). The benchmark binary contains the same inlined `rep movsq` in its producer and consumer loops. `-O3` produces identical code for these functions.

The switch lands at 512 bytes, the same size at which libstdc++'s `std::deque` starts giving every element its own chunk (`__deque_buf_size` in [`stl_deque.h`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/bits/stl_deque.h;hb=releases/gcc-13.4.0#l91), 512-byte threshold), so `MutexQueue` changes two things at once there. I expected a cliff and didn't get one: at 4P x 4C on the Xeon, `MutexQueue` goes 1,053, 2,040, 2,896, 3,181 ns from 64 to 1024 bytes, with no jump at 512.

## Falling Behind

On the ARM instances running Ubuntu 24.04 with glibc 2.39, the results were more consistent: only 13 of 170 cells at 2 KB and up have a wide spread between runs. The allocator settings still mattered. At 4 KB, default glibc makes `TwoLockQueue` 2.4 to 3.2x slower than with trimming off, and the deferred variant up to 4.4x. The two primary instances agree closely (a median difference of 4.5 percent across all cells, 86 percent of cells within 10):

| ARM workload | TwoLock / Deferred, default | TwoLock / Deferred, trimming off |
|---|---:|---:|
| 4P x 4C at 4 KB (instance 1 / 2) | 1.42x / 1.40x | 2.64x / 2.55x |
| 8P x 8C at 4 KB (instance 1 / 2) | 1.34x / 1.32x | 2.22x / 1.91x |
| 15P x 1C at 2 KB (instance 1 / 2) | 1.12x / 1.01x | 1.04x / 1.11x |

Some of the ARM gap is present at 8 bytes already (1.41x and 1.18x at 4P x 4C on the two instances), so not all of it is the copy. The growth with N shows up with trimming off, where 4P x 4C goes from 1.41x at 8 bytes to 2.64x at 4 KB on instance 1; under default glibc, instance 1's 4 KB ratio (1.42x) is no bigger than its 8-byte one. I cannot tell you whether the difference between the two machines comes from the architecture or from glibc 2.28 against 2.39; they changed together, and I did not separate them.

The 16P x 16C run put 32 threads on 16 cores. Even with sixteen consumers, only one could copy a 4 KB item out of `TwoLockQueue` at a time. While it held the head lock, producers could keep adding nodes at the tail. Each item they got ahead cost the queue another node.

With glibc's default settings, that run finished on both ARM instances at 4.0 and 4.6 microseconds per item. My guess is that disabling trimming saved producers enough page faults to let them pull further ahead. I haven't confirmed that explanation.

I also left out the 4 KB run with fifteen producers and one consumer on ARM because of the memory the backlog could require. On the Xeon, a single run peaked at 52 GB for `MutexQueue`, and `MutexLinkedQueue` had reached at least 57 GB when I stopped measuring. The Xeon had 187 GB of RAM. Each ARM instance had 62 GB.

## What Happens When the Ring Fills
{: #the-ring-does-not-care }

[Part 4]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}#where-that-leaves-the-pool) said a big payload would penalize the ring. At 4 KB it is the fastest queue in every Xeon mix in every mode, 486 to 1,437 ns, and its cost at four consumers rises from 344 ns at 8 bytes to 488 at 4 KB while `MutexQueue` goes up ninefold. On ARM it wins every 4 KB mix but one.

The ring copies just as many bytes as the other queues, but it allocates its cells up front. When all 1,024 are occupied, `push` returns `false`. The benchmark retries until a slot opens up. If the consumers fall behind, the producers spend more time spinning instead of allocating more nodes. A logger might drop messages instead of waiting. OpenJDK has tried both policies in its [asynchronous logger]({% post_url 2026-11-12-pick-two-what-your-queue-does-when-the-consumer-falls-behind %}).

The exception was 16P x 16C on 16 ARM cores. On the third instance with trimming off, the ring took 1,423 ns against the deferred variant's 889. One possible explanation is that a producer was preempted after claiming a cell. Consumers can't skip that cell, even if later ones are ready. The 1,024-slot ring also trailed the deque in [Part 4's ARM table]({% post_url 2026-08-25-the-ring-that-doesnt-allocate-benchmarking-a-bounded-mpmc-queue %}#the-ring) with `int64_t`: 763 ns at 16P x 16C, against 486 for the deque.

<span id="two-layers"></span>

At 4 KB with trimming off, the deferred version was roughly 1.4 to 2.6x faster in the balanced 4P x 4C and 8P x 8C runs across the Xeon and ARM machines. With one producer feeding eight or fifteen consumers, the ratios ranged from 0.85x to 1.07x. At 16P x 16C on ARM, the difference I cared about was whether I got a result at all.

For allocation-heavy benchmarks I'd run each variant in its own process and record page faults alongside throughput. A fresh process kept one queue from inheriting the allocator state left by another. On glibc 2.28 I still had to repeat those fresh processes to see both performance ranges.

---

Companion repo: [current version](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp) · [benchmark revision](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de)

**Memory warning:** The full sweep can exhaust RAM. Start with a short run at 64 bytes, not the 4 KB workload. From a fresh checkout of `1dd1b6d`:

```bash
make build/bench_queue
ITERS=1000 RUNS=1 SIZES=64 SOLO=1 bash scripts/run_part3.sh array
```

For the second allocator configuration, set `GLIBC_TUNABLES` as shown in the methodology before running the script. The script accepts `SKIP` for individual mixes, for example `SKIP="15x1@4096 16x16@4096"`. Skipping those two cases does not bound memory use.

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake, two NUMA nodes, 187 GB, glibc 2.28 from the machine's stock OS, the same box as Parts 1 to 4); [two primary ARM instances and one follow-up](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp/tree/1dd1b6d5f3c04410952e03f637e74829a93751de/results/arm) (Neoverse-N1, 16 cores, single NUMA node, 62 GB, Ubuntu 24.04). The first two used glibc 2.39-0ubuntu8.3 and the third used 2.39-0ubuntu8.9. 16P x 16C is 32 threads on both, which oversubscribes ARM's 16 cores.
Compilers: GCC 13.4.0 (x86), GCC 13.3.0 (ARM). Flags: `-std=c++17 -O2 -Wall -Wextra -pthread`, no `-march`, identical on both architectures, linked with `-static-libstdc++` so `std::string` runs each compiler's own runtime. No code-alignment flags, to match Parts 1 to 4. An `-O3` spot check (4P x 4C and 15P x 1C at 8, 512 and 4096 bytes) agreed with `-O2` within run-to-run spread.
Methodology: 1M items per producer, 5 runs after warmup, median reported, synchronized start, count and checksum checks. The harness requests consecutive logical CPU IDs (alternating sockets on the Xeon), skips out-of-range IDs and doesn't verify affinity. On the Xeon, payloads up to 512 bytes come from a sweep with all variants in one process; from 1 KB up, every variant ran in its own process, with default glibc and with `GLIBC_TUNABLES=glibc.malloc.trim_threshold=17179869184:glibc.malloc.top_pad=1073741824`. An `int64_t` baseline through the new harness matched Part 4's Xeon table within about 10 percent except the 1P x 1C cells, which are noisy on this machine. ARM ran arrays only, one process per variant. Missing ARM cells: 15P x 1C at 4 KB (skipped) and `TwoLockQueue` at 16P x 16C, 4 KB, trimming off (out of memory).

**Previously:** [The Copy: What a Bigger Payload Does to a Concurrent Queue]({% post_url 2026-09-10-the-copy-and-the-backlog-what-a-bigger-payload-does-to-a-concurrent-queue %})
