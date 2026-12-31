---
title: "Clang 23 Fixed std::visit, Up to Ten Types"
date: 2026-11-22
categories: [C++, Performance]
# Restore on real publish (tag pages only exist for posts, so htmlproofer fails on a page):
# tags: [std-variant, std-visit, llvm, clang, libcxx, libstdcxx, jump-table-to-switch, gcc, dispatch]
description: >-
  With eleven types, Clang 23.1.6 took 4.265 ns per visit with libc++ and 1.915 ns
  with libstdc++. I compared the switch LLVM generates with the one in the header.
image:
  path: /assets/img/og/clang-23-fixed-std-visit-up-to-ten-types.png
  alt: "Clang 23 Fixed std::visit, Up to Ten Types"
  hero: false
# Unlisted preview: a page, not a post, so no listing, feed, search or sitemap picks it up.
# To publish for real: move to _posts/YYYY-MM-DD-clang-23-fixed-std-visit-up-to-ten-types.md,
# delete this comment and the four keys below it, and commit together with Parts 3, 4, 7 and _data/series.yml.
layout: post
permalink: /posts/clang-23-fixed-std-visit-up-to-ten-types/
sitemap: false
noindex: true
---

Can LLVM generate a `switch` for `std::visit` as good as the one libstdc++ puts in its header?

With ten types in my `std::variant`, it did. With eleven, libstdc++ was 2.23× as fast. I used Clang 23.1.6 for both libraries.

A `std::variant` stores a value and an index that says which type it holds. `std::visit` has to turn that index into a call to the right code. A library can do that with a `switch` or a table of function pointers. Compilers usually can't inline through the table, so even a one-line visitor costs a function call.

Clang can build against two standard libraries that chose differently. libstdc++, from GCC, has a switch in its header. libc++, from LLVM, uses the table. Clang 23 can now turn that table into a switch itself.

[Reid Kleckner](https://reidkleckner.dev) pointed me to that optimization after [Part 3]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}). I'd already measured [libstdc++'s header switch]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) and promised a rerun. [LLVM 23.1.0](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.0) came out on August 25.

## How many alternatives fit?

The visitor calls `store` on whichever type the variant `bs` holds:

```cpp
std::visit([&](const auto& b) { b.store(addr, value); }, bs);
```

libstdc++ 15.2.0 [switches on the active index](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1844) for up to eleven alternatives. Each case names a specific function, so the compiler can inline `store`. At twelve the header switches to a function-pointer table.

libc++ 23.1.6 uses its table even for two types. The LLVM pass that rewrites it is called [JumpTableToSwitch](https://github.com/llvm/llvm-project/pull/77709). The [default limit is ten entries](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L29-L42). LLVM also [checks the size of each function](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L92-L105).

<span id="sizing-your-variant"></span>
These limits are for a [single variant](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1851) in this test. With two three-type variants, Clang 23.1.0 [still calls through libc++'s two-dimensional table](https://godbolt.org/z/h4hYMW5qn).

## The same `store` with both libraries

In my original benchmark I always visited the last alternative. Each `store` uses a different multiply-add and writes its index to a volatile `sink`, so adding a type changed the arithmetic too. I reran [the benchmark](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/benchmarks/bench_visit_n.cpp) with `S 9`. That selects index 9 at runtime, so all the builds below do `21 * i + 9` whether the variant has ten, eleven or twelve types.

| Types | Library | Default | Pass off | Limit 16 |
|---:|---|---:|---:|---:|
| 10 | libc++ | 1.676 | 4.249 | 1.676 |
| 10 | libstdc++ | 1.796 | 1.795 | 1.795 |
| 11 | libc++ | **4.265** | 4.249 | 1.796 |
| 11 | libstdc++ | **1.915** | 1.915 | 1.915 |
| 12 | libc++ | 4.268 | 4.268 | 1.915 |
| 12 | libstdc++ | 3.776 | 3.779 | 1.916 |

*Median ns per visit, seven shuffled rounds, Clang 23.1.6 at `-O2` on a Xeon Gold 6130. Only the JumpTableToSwitch setting changes across a row.*

At ten, both visitors inlined. At eleven, only libstdc++ still had a switch by default. [The counters]({% link assets/benchmarks/dispatch-switch/perf.csv %}) showed 17 instructions per visit with libstdc++ against 33 with libc++, including one indirect call.

I disabled the pass with `-mllvm -enable-jump-table-to-switch=false`. At ten, libc++ went from 1.68 to 4.25 ns. The libstdc++ binaries for ten and eleven were byte-for-byte identical to their default builds.

Raising the limit with `-mllvm -jump-table-to-switch-size-threshold=16` let me compare the two switches at eleven. LLVM's took 1.796 ns against 1.915 ns for the header switch. The big gap came from whether I got a switch at all. The smaller difference also includes differences in variant layout and generated code.

At twelve the flag helped **both libraries**. Once libstdc++ ran out of cases, LLVM turned its fallback table into a switch too. Both visits inlined and took about 1.92 ns.

## Where does the jump land?

When the visitor inlines, you can still get an indirect jump. Here's the first case from `run` with ten alternatives and libc++, omitting the volatile store:

```nasm
; Clang 23.1.0, libc++, 10 alternatives: JumpTableToSwitch fired
    endbr64                         ; CET landing pad
    movl    4(%rdi), %eax           ; load the variant's index
    incl    %eax                    ; shift so valueless (-1) becomes case 0
    leaq    .LJTI0_0(%rip), %rcx    ; address of a local jump table
    movslq  (%rcx,%rax,4), %rax     ; load the case label's offset
    addq    %rcx, %rax              ; turn it into an address inside run()
    notrack jmpq *%rax              ; jump to the case label
    leal    (%rdx,%rdx,2), %eax     ; case BarrierSet<0>: value * 3 + 0, inlined
    movl    %eax, (%rsi)            ; *addr = result
    retq                            ; return
    ; ...nine more inlined case bodies, then the valueless case
```
[See it on Compiler Explorer →](https://godbolt.org/z/x4r7hEje8) (Clang 23.1.0, `-stdlib=libc++`)

The target of `jmpq` is a label inside `run()`. In the first case `leal` triples the value in `%edx` and `movl` stores it through `%rsi`.

At eleven alternatives the arguments arrive in the same registers but almost immediately spill to the stack:

```nasm
; Clang 23.1.0, libc++, 11 alternatives: the pass declined
    endbr64                         ; CET landing pad
    subq    $40, %rsp               ; frame for the visitor's captures
    movq    %rsi, 8(%rsp)           ; spill addr
    movl    %edx, 4(%rsp)           ; spill value
    leaq    8(%rsp), %rcx           ; build the lambda's capture block...
    movq    %rcx, 24(%rsp)          ; ...pointer to addr
    leaq    4(%rsp), %rcx           ; ...and
    movq    %rcx, 32(%rsp)          ; ...pointer to value
    movl    4(%rdi), %ecx           ; load the variant's index
    movl    $4294967295, %edx       ; valueless index (-1 as unsigned)
    cmpq    %rdx, %rcx              ; valueless?
    je      .LBB0_2                 ; yes: throw bad_variant_access
    movq    %rdi, %rax              ; variant address
    leaq    24(%rsp), %rdx          ; capture block address
    movq    %rdx, 16(%rsp)          ; wrap it for the dispatcher
    leaq    .L__const...__fmatrix(%rip), %rdx ; libc++'s function-pointer table
    leaq    16(%rsp), %rdi          ; arg 1: visitor
    movq    %rax, %rsi              ; arg 2: variant
    callq   *(%rdx,%rcx,8)          ; indirect call through the table
    addq    $40, %rsp               ; pop frame
    retq                            ; return
```
[See it on Compiler Explorer →](https://godbolt.org/z/c5dhn6MMW) (Clang 23.1.0, `-stdlib=libc++`)

Now `callq` takes us out of `run()`. The lambda captures `addr` and `value` by reference. The dispatcher [follows the pointers back to the stack]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) to do the multiply-add. Clang 22.1.4 emitted this call at every size I tested.

## The original sweep
{: #ten-then-eleven-on-the-xeon }

In the original single-target run (S), the last alternative was active. I marked inlined visits `i` and calls through the table `t` in both sweeps.

| N | GCC 15.2.0 | Clang 22.1.4 libc++ | Clang 23.1.6 libc++ | Clang 23.1.6 libc++, pass off | Clang 23.1.6 libc++, limit 16 | Clang 23.1.6 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 1.579 i | 4.241 t | 1.316 i | 4.244 t |  | 1.444 i |
| 6 | 14.090 i* | 4.261 t | 1.675 i | 4.259 t |  | 1.804 i |
| 10 | 14.690 i* | 4.265 t | 1.676 i | 4.219 t |  | 1.818 i |
| 11 | 14.383 i* | 4.460 t | **4.460 t** | 4.475 t | 1.799 i | 1.914 i |
| 12 | 3.396 t | 4.279 t | 4.258 t | 4.254 t | 1.675 i | **3.786 t** |
| 16 | 3.503 t | 4.436 t | 4.445 t | 4.451 t | 1.823 i | 3.873 t |

*Best of three, ns per call. [Full results including N = 9](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_table.md). The starred cases contain a divide.*

With the last alternative active at eleven, raising the limit took libc++ from 4.46 to 1.80 ns. It still inlined at sixteen. `-O3` alone didn't move the cutoff ([ten](https://godbolt.org/z/PbdavzMWx), [eleven](https://godbolt.org/z/7xr8sEcMs)). With the pass off, Clang 23.1.6 came within 0.05 ns of Clang 22.1.4 at every size.

## Why was an inlined visit taking 14 ns?
{: #the-column-that-looked-wrong }

At six alternatives, GCC 15.2.0 took 14.09 ns against 1.80 ns for Clang 23.1.6. Both had inlined the visitor using the same libstdc++ headers. Even the indirect call at twelve took only 3.40 ns on GCC 15.2.0.

I ran `perf stat` over 50 million iterations and a million warmup calls. Neither binary had many branch misses, machine clears or store-forwarding stalls.

| [Counter](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_perf.txt) | GCC 15.2.0 | Clang 23.1.6 + libstdc++ |
|---|---:|---:|
| Instructions retired | 812M | 815M |
| Cycles | 1,482M | 193M |
| Microcode sequencer uops | 2,647M | 0.70M |

The two binaries retired almost the same number of instructions. But the microcode sequencer delivered about 52 extra uops per iteration in the GCC 15.2.0 build. For comparison, [Agner Fog's instruction tables](https://www.agner.org/optimize/instruction_tables.pdf) list a 64-bit signed divide on Skylake at 57 uops.

I found a 64-bit `idiv` in every switch case. To cycle through a 64-element array I used `i % 64`. GCC 15.2.0 compiled it to a single `and` in the warmup and a divide on every iteration in the timed loop.

`i` is a signed `long`. Keeping just the low six bits works here because `i` starts at zero and never goes negative. Even at N = 3, where I didn't get a divide, the timed loop still used extra shifts to handle negative values.

[At N = 6](https://godbolt.org/z/co887M575), I saw the divide with GCC 13.4.0 through 15.2.0 but not with the GCC 17.0.0 development build I tried. Once I'd [reduced the example to 20 lines](https://godbolt.org/z/raWzGWjP9), there was no `std::visit` left. The December 18, 2026 build of GCC 17.0.0 still emitted the extra shifts in that example. Both Compiler Explorer links track the latest development snapshot.

I [reported the regression and bisected it to r13-3856](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=129539#c2), a change to jump threading.

## Mixing the types

In [Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}), picking alternatives at random took a visit from 1.47 to 13.95 ns on GCC 15.2.0.

For workload M, I filled 4,096 variants with pseudorandom choices from all N types and visited the array repeatedly in order.

| N | GCC 15.2.0 | Clang 22.1.4 libc++ | Clang 23.1.6 libc++ | Clang 23.1.6 libc++, pass off | Clang 23.1.6 libc++, limit 16 | Clang 23.1.6 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 2.031 i | 14.500 t | 5.228 i | 14.514 t |  | 5.209 i |
| 6 | 13.905 i | 16.898 t | 13.942 i | 16.873 t |  | 14.138 i |
| 10 | 15.227 i | 17.976 t | 14.881 i | 18.009 t |  | 14.992 i |
| 11 | 15.080 i | 18.212 t | **18.194 t** | 18.219 t | 14.968 i | 14.565 i |
| 12 | 17.220 t | 18.294 t | 18.285 t | 18.307 t | 15.073 i | **18.618 t** |
| 16 | 17.682 t | 18.758 t | 18.752 t | 18.757 t | 15.085 i | 19.062 t |

*ns per call, best of 3.*

At eleven types libstdc++ still saved 3.63 ns over libc++ with Clang 23.1.6. At ten, both versions of Clang with libc++ averaged 0.9 branch misses per call, but the newer one retired 21 instructions instead of 34 and saved about 3 ns.

With libc++ the array takes 32 KiB (eight bytes per variant), this Xeon's entire L1 data cache. With libstdc++ it takes 8 KiB (two bytes per variant).

### Why only 2 ns at three alternatives?

The sequence repeats every 4,096 calls. At three alternatives, Clang 22.1.4 with libc++ averaged 0.66 branch misses per call and Clang 23.1.6 averaged 0.28. GCC 15.2.0 with libstdc++ was down to 0.04.

I compared the two compilers using the same libstdc++ headers. Both used two conditional branches to choose among the three cases. [GCC 15.2.0](https://godbolt.org/z/nz7cq86dr) tested index 1 first. [Clang 23.1.0](https://godbolt.org/z/5x8znc5EM) tested index 2 first and shared the final store across cases.

After [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}), I tried moving each loop in four-byte steps from 0 to 60 bytes, keeping its instructions intact. Four bytes was enough to take the GCC 15.2.0 loop from 2.06 to 5.61 ns. I could also get the Clang 23.1.6 loop down from 5.21 to 2.00 ns by moving it 28 bytes. Each compiler got very low miss rates at just [two of the sixteen offsets](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_n3m_placement_notes.md).

## What if you write the table yourself?

Jonathan Wakely's [libstdc++ commit](https://gcc.gnu.org/g:cfb582f62791dfadc243d97d37f0b83ef77cf480) for [PR 78113](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=78113) explains why the header uses a switch: "GCC does not do a good job of optimizing the table of function pointers used for variant visitation."

I tried a `static constexpr` array of function pointers indexed at runtime. GCC 15.2.0 called through the table at all three sizes, even with three entries. Clang 23.1.6 produced a switch at ten and an indirect call at eleven. [Compare ten](https://godbolt.org/z/4dG48qM8j) and [eleven](https://godbolt.org/z/fh9YqnrTM) on GCC 15.2.0 and Clang 23.1.0. The same pattern came up in [PR 86912](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=86912) in 2018 and [PR 114452](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=114452) in 2024.

## Why put the switch in the compiler?

libc++ tried a switch in the header. [One unoptimized test](https://github.com/llvm/llvm-project/commit/9c09757bca) grew from 20 KB to 420 KB. As [Reid explained in the libc++ discussion](https://github.com/llvm/llvm-project/issues/62648#issuecomment-2711610466), an optimizer can choose different cutoffs for speed and size. It can also handle hand-written tables like mine.

JumpTableToSwitch landed in early 2024. When LLVM first tried enabling it by default, [David Spickett timed a file from Flang](https://github.com/llvm/llvm-project/pull/83229#issuecomment-1969427748), LLVM's Fortran compiler. With an eight-entry limit it compiled in a minute or two. At nine it was still compiling after 40 minutes.

An [inliner fix](https://github.com/llvm/llvm-project/pull/190092) addressed the [Flang reproducer](https://github.com/llvm/llvm-project/pull/189782#issuecomment-4194724193). Aiden Grossman [tried enabling the pass again in April 2026](https://github.com/llvm/llvm-project/pull/190674). After [two more reverts](https://github.com/llvm/llvm-project/pull/195776), the change [stuck on May 5](https://github.com/llvm/llvm-project/commit/a80d2a719374).

## The other limit
{: #fifty-instructions }

With [three alternatives and a larger `store`](https://godbolt.org/z/TGvT6adds), Clang 23.1.6 left the table intact. The three functions had 8, 13 and 54 instructions in LLVM's intermediate representation (IR). Just one exceeded the limit of 50, but all three went through the table. [With libstdc++](https://godbolt.org/z/T4K958E8o) all three inlined.

I'd only compiled that example. What would it cost to call the smallest function if the largest one never ran? For [Part 9]({% link preview/how-a-slow-path-i-never-called-made-my-hot-path-slower.md %}) I cut it down to two alternatives and made the fast one `x + 1`.

### How I Measured It
{: #how-this-was-measured }

Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, perf 4.18, pinned with `taskset -c 0`. I used GCC 15.2.0 and Clang 22.1.4 / 23.1.6 with matching libc++ releases, plus Clang 23.1.6 with libstdc++ 15.2.0 via `--gcc-toolchain`. All came from conda-forge. I linked statically against the GCC 15.2.0 environment's sysroot because the host runs glibc 2.28.

Flags: `-std=c++17 -O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`. Compiler Explorer examples use Clang 23.1.0 rather than 23.1.6.

Each timing covers 100 million visits after a million warmup calls. The fixed-index counter runs include warmup (101 million visits). I checked the checksums and classified dispatch from the disassembly. The [fixed-index rerun]({% link assets/benchmarks/dispatch-switch/timings.csv %}) uses medians of seven runs. At 32-byte alignment the default eleven-type medians changed by less than 0.1%. The biggest shift was 3.5% for libc++ at twelve.

For the original best-of-three sweeps I [rechecked both workloads](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_cliff_placement.csv) at 32-byte alignment around each cutoff. No timing changed by more than 1.7%.

---

*The [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark) has the original benchmarks, classifier and results.*

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [The Alignment Cliff: When a Function Crosses a Cache Line]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %})

**Next:** [How a Slow Path I Never Called Made My Hot Path 3.5× Slower]({% link preview/how-a-slow-path-i-never-called-made-my-hot-path-slower.md %})
