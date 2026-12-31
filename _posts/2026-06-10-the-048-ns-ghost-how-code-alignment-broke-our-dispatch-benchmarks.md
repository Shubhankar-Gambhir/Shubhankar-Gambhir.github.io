---
title: "The 0.48 ns Ghost: Code Alignment Broke My Benchmarks"
date: 2026-06-10
categories: [C++, Performance]
tags: [dispatch, alignment, benchmarks, perf-stat, cache-line, dsb, microbenchmark]
description: >-
  Virtual dispatch measured 2.87 ns on GCC 11 and 2.39 ns on GCC 13 with the same source,
  flags, and hardware. Tracing a phantom 20% swing to code alignment.
image:
  path: /assets/img/og/the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks.png
  alt: "The 0.48 ns Ghost: Code Alignment Broke My Benchmarks"
  hero: false
---

The same virtual-call benchmark took 2.87 ns with GCC 11 and 2.39 ns with GCC 13. The source, flags and hardware were identical. The generated code had changed slightly, but not enough to explain a 20% gap. I'd run into it while [comparing GCC versions for `std::visit`]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}).

## Reproducing the Ghost

The benchmark calls a small `store()` function 100 million times. I had four ways of making that call: virtual, a function pointer (`fnptr`), `std::variant`, and decoupled CRTP (`crtp`), a template technique from [Part 1]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}).

The first step was a systematic matrix: those four across three GCC versions and three alignment settings, for thirty-six combinations in total. Each cell was measured best-of-3 on a single Xeon Gold 6130 core.

| GCC    | virtual | fnptr | variant | crtp |
|--------|---------|-------|---------|------|
| GCC 11 | 2.87    | 2.39  | 3.62    | 2.87 |
| GCC 13 | 2.39    | 3.35  | 1.44    | 3.35 |
| GCC 15 | 2.87    | 3.35  | 1.44    | 2.39 |

GCC 13 was the fastest for virtual calls, at 2.39 ns against 2.87 for the other two. With function pointers it tied for the slowest, at 3.35 ns against 2.39 for GCC 11. The crtp column shows yet another pattern: GCC 11 and GCC 13 are both slow (2.87 and 3.35), and only GCC 15 lands at the fast 2.39 number.

Nothing here follows a consistent story. GCC 13 isn't uniformly faster or slower. The same compiler version that cuts virtual dispatch time by 17% inflates function pointer dispatch by 40%.

The variant column is different. 3.62 ns on GCC 11, 1.44 ns on GCC 13 and GCC 15. That 60% improvement is real: it comes from the switch-based `std::visit` optimization in GCC 12, which I covered in [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}). For the other three mechanisms, the numbers jump around with no pattern that maps to assembly changes.

### Where the Functions Actually Land

Each binary has three versions of `store()`, named after the garbage collectors they imitate. I dumped their addresses from the default and aligned binaries. Here's GCC 13:

| Binary | `G1BS::store` | `SerialBS::store` | `EpsilonBS::store` |
|--------|---------------|-------------------|--------------------|
| Default | 0x1690 (offset 16) | 0x1670 (offset 48) | 0x1660 (offset 32) |
| align=64 | 0x1740 (offset 0) | 0x1700 (offset 0) | 0x16c0 (offset 0) |

The "offset" is the position within the 64-byte cache line. With `-falign-functions=64`, every function starts at byte 0, because the compiler pads the space before it with NOPs.

That made alignment the lead suspect, but these addresses can't explain the virtual result. The benchmark calls `G1BS::store`, and GCC 11's default build puts it at 0x1690 too. The function is 25 bytes long, so it fits inside its cache line in both builds. The difference was in the loop calling it.

*Update (December 2026): this post originally had the G1 and Epsilon addresses swapped and blamed the function's entry point. The timings haven't changed. I've corrected the explanation and added the loop measurements below.*

## What the Counters Showed
{: #finding-the-culprit }

I ran `perf stat` with Intel PMU events on three virtual-dispatch builds: GCC 13 with default alignment (fast), GCC 13 with align64 (also fast), and GCC 11 with default alignment (the slow one).

| Specimen | DSB uops | MITE uops | DSB miss | L1i miss | ITLB walk | ns/call |
|----------|----------|-----------|----------|----------|-----------|---------|
| virtual gcc13 default | 1,823M | 2.6M | 155K | 138K | 806 | 2.41 |
| virtual gcc13 align64 | 1,826M | 2.6M | 157K | 120K | 630 | 2.41 |
| virtual gcc11 default | 1,824M | 2.6M | 175K | 132K | 586 | 2.89 |

The DSB (decoded stream buffer) is Intel's micro-op cache, which holds instructions the CPU has already decoded. MITE is the slower legacy decoder. Both deliver nearly the same number of uops in all three builds. The slow GCC 11 build has about 20K more DSB misses than the GCC 13 builds, but that's across 100 million calls, far too few to add a cycle to each one. The same goes for the instruction cache misses.

My working guess at the time was that misaligned code was falling out of the DSB and going through MITE, even though the flat MITE column already argued against it. [Part 7]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %}) tested that with a controlled offset sweep, and it didn't hold. The DSB still delivers essentially every uop at the slow offsets; the front end just leaves more delivery slots empty.

## What's Actually Happening

### Cache Line Straddling

Two pieces of code run on every call: the benchmark loop and `store()`. Each one that crosses a 64-byte line costs one extra cycle, 0.478 ns at 2.1 GHz. Here are the nine default builds, with the positions read from `objdump`:

| Default builds | Loop crosses a line | `store()` crosses a line | ns/call |
|---|---|---|---|
| virtual GCC 13, fnptr GCC 11, crtp GCC 15 | no | no | 2.39 |
| virtual GCC 11, virtual GCC 15 | yes | no | 2.87 |
| crtp GCC 11 | no | yes | 2.87 |
| fnptr GCC 13, fnptr GCC 15, crtp GCC 13 | yes | yes | 3.35 |

I then aligned functions and loops separately, which made 36 builds in all. Counting the crossings gave the right time for every one of them (`scripts/loop_alignment.sh` in the companion repo).

For virtual dispatch, the ghost is the loop:

```
           64-byte line                    next line
          |0x00                           |0x40
GCC 13    |            [=== 35 bytes ===] |                 fits: 2.39 ns
GCC 11    |                        [=== 36 bytes ===]       crosses: 2.87 ns
```

### The Two-Effect Confound

GCC 13 also generates a slightly better loop for virtual calls, which makes the ghost easy to misread. It keeps the object pointer in a callee-saved register across the loop. GCC 11 reloads it from the stack on every iteration. From `objdump -d` of the hot loop:

```nasm
; GCC 11 (per-iteration reload)
  mov    0x8(%rsp),%rdi          ; reload object pointer from stack
  mov    (%rdi),%rax              ; load vtable pointer
  callq  *0x10(%rax)              ; indirect call through vtable slot 2

; GCC 13 (object pointer hoisted)
  mov    %r12,%rdi                ; object pointer in callee-saved r12
  mov    (%r12),%rax              ; load vtable pointer
  callq  *0x10(%rax)              ; indirect call through vtable slot 2
```
[See it on Compiler Explorer →](https://godbolt.org/z/EcqGKa4Ta) (GCC 11.4 and GCC 13.4 side by side)

That's a real codegen improvement: one fewer memory access per call. But with functions and loops both aligned to 64 bytes, GCC 11 measures 2.40 ns and GCC 13 measures 2.39 ns, and 0.01 ns is within measurement noise. Without controlling alignment, you'd credit the optimizer with a win that came from code placement.

The full source for these benchmarks is in the [companion repo](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark); paste `bench_virtual.cpp` and the barrier headers into Compiler Explorer to inspect the assembly for any GCC version.

## The Fix and the Flag Matrix

GCC provides four alignment flags:

| Flag | What it does | GCC default | For microbenchmarks |
|------|-------------|-------------|---------------------|
| `-falign-functions=N` | Pad function entry to N-byte boundary | 16 | 64 |
| `-falign-loops=N` | Pad loop headers to N-byte boundary | 16 | 64 |
| `-falign-jumps=N` | Pad jump targets | 16 | usually unnecessary |
| `-falign-labels=N` | Pad all labels | none | usually unnecessary |

Those are the `-O2` defaults on x86-64 for all three GCC versions. For loops and jumps, 16 is a preference: GCC settles for 8 when reaching 16 would take more than 10 bytes of padding, which is how a loop ends up at offset 24.

Here's what setting the function and loop flags to 32 and 64 does to the numbers:

<table>
  <thead>
    <tr>
      <th rowspan="2">GCC \ align</th>
      <th colspan="2">virt</th>
      <th colspan="2">fnptr</th>
      <th colspan="2">var</th>
      <th colspan="2">crtp</th>
    </tr>
    <tr>
      <th>32</th><th>64</th>
      <th>32</th><th>64</th>
      <th>32</th><th>64</th>
      <th>32</th><th>64</th>
    </tr>
  </thead>
  <tbody>
    <tr><td>GCC 11</td><td>2.42</td><td>2.40</td><td>2.39</td><td>2.39</td><td>3.63</td><td>3.59</td><td>2.39</td><td>2.39</td></tr>
    <tr><td>GCC 13</td><td>2.39</td><td>2.39</td><td>2.39</td><td>2.39</td><td>1.44</td><td>1.44</td><td>2.39</td><td>2.39</td></tr>
    <tr><td>GCC 15</td><td>2.39</td><td>2.39</td><td>2.39</td><td>2.39</td><td>1.44</td><td>1.44</td><td>2.39</td><td>2.39</td></tr>
  </tbody>
</table>

Every non-variant mechanism converges to 2.39-2.40 ns regardless of GCC version. The 20% difference between GCC 11 and GCC 13 for virtual dispatch evaporates. The 40% swing for function pointer disappears. The optimizer had little to do with it.

You need both flags. With only functions aligned, virtual on GCC 11 stayed at 2.87 ns, because the loop hadn't moved. With only loops aligned, virtual on GCC 15 stayed at 2.87 ns, because `store()` crossed a line instead.

Aligning to 32 bytes gave the same times as 64 here, but it isn't a guarantee: a 36-byte loop that starts at offset 32 still crosses.

### What the Padding Looks Like

From `objdump -d` on the aligned GCC 13 binary:

```nasm
1710:  ret                            ; end of SerialBS::store
1711:  cs nopw 0x0(%rax,%rax,1)       ; }
171b:  cs nopw 0x0(%rax,%rax,1)       ; }
1725:  cs nopw 0x0(%rax,%rax,1)       ; } 47 bytes of padding
172f:  cs nopw 0x0(%rax,%rax,1)       ; }
1739:  nopl   0x0(%rax)               ; }
                                      ; G1BS::store, 64-byte aligned
1740:  endbr64                        ; valid indirect-call target
1744:  mov    (%rsi),%eax             ; pre-barrier: read the old value
1746:  mov    %edx,(%rsi)             ; the store itself
1748:  mov    %eax,0x293e(%rip)       ; record the old value in sink
174e:  movl   $0x1,0x2934(%rip)       ; post-barrier: write to sink
1758:  ret
```

These NOPs are dead code. Execution flows from the previous function's `ret` back to whoever called it; it never falls through the NOP sled. The padding exists purely to position the next function's entry point at a favorable address.

### The Binary Size Cost

NOP padding increases code section size. Each function wastes up to 63 bytes (on average, 31 bytes) of NOP padding. For a microbenchmark with a handful of functions, this is negligible. For a production binary with thousands of functions, the cumulative padding shows up as I-cache and TLB pressure.

For production code, don't use `-falign-functions=64` globally. Instead, apply `__attribute__((aligned(64)))` selectively to the specific hot functions you've measured:

```cpp
__attribute__((aligned(64)))
void G1BS::store(void* addr, int value) {
    // hot path
}
```

That only moves the function. If the loop calling it is what crosses a line, as on GCC 11 here, it won't help.

For microbenchmarks, use `-falign-functions=64 -falign-loops=64` globally. The binary size cost is irrelevant, and you need the functions and the loops aligned to get clean measurements.

## Checking Your Own Numbers

In a measurement range of 1-3 ns per call, a 0.48-0.96 ns alignment artifact is 16-50% of the signal, and because it biases every run of a given binary in the same direction, averaging won't remove it. Rebuild with a different compiler version, link order, or even an extra `#include`, and the code lands somewhere else. Your "regression" might just be a cache line boundary that moved.

So when a compiler upgrade moves a nanosecond-scale number, rebuild with `-falign-functions=64 -falign-loops=64` before blaming the optimizer; if the difference vanishes, it was layout. The whole matrix here took about an hour of wall time. When someone else's methodology section doesn't list alignment flags, treat their sub-nanosecond differences between compiler versions as unverified. That applies to any function measured in the low nanoseconds, sorting and hashing included.

In [Part 7]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %}), I moved a single function through a cache line a few bytes at a time. Once it crossed into the next line, every call took one extra cycle. That post also lists the alignment options for GCC, Clang and MSVC.

---

*Benchmarks run on Intel Xeon Gold 6130 @ 2.10 GHz, single core via `taskset -c 0`. GCC 11.4.0, 13.4.0, 15.2.0 (conda-forge). GCC 15 required `-static` due to glibc version mismatch on the benchmark host. Baseline: `-O2 -march=skylake-avx512 -fcf-protection`; alignment flags varied as the experimental variable. Function offsets within each binary are deterministic; what changes across compiler versions and alignment flags is the relative placement chosen by the linker, not run-to-run randomization from ASLR. 100M iterations, 1M warmup, best of 3 runs. `perf stat` on Linux 4.18.0, perf 4.18. Benchmark source: [cpp-dispatch-benchmark](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark).*

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [What Happens When a C++ Call Site Sees Three Types]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %})

**Next:** [The Alignment Cliff: When a Function Crosses a Cache Line]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %})
