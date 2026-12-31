---
title: "Clang 23 Fixed std::visit, Up to Ten Types"
date: 2026-11-22
categories: [C++, Performance]
# Restore on real publish (tag pages only exist for posts, so htmlproofer fails on a page):
# tags: [std-variant, std-visit, llvm, clang, libcxx, libstdcxx, jump-table-to-switch, gcc, dispatch]
description: >-
  With Clang 23.1.6 and libc++, std::visit took 1.68 ns per call at ten alternatives
  and 4.46 ns at eleven. With libstdc++ the jump came at twelve.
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

With Clang 23.1.6 and libc++, my `std::visit` benchmark took 1.68 ns per call with ten alternatives and 4.46 ns with eleven.

A few weeks after [Part 3]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) went up, [Reid Kleckner](https://reidkleckner.dev) pointed me to an LLVM optimization I'd missed.

I'd been looking at why libc++ still used a table of function pointers for `std::visit`. Putting a `switch` in the header had [increased the size of debug builds](https://github.com/llvm/llvm-project/commit/9c09757bca). LLVM could turn the indirect call into a `switch` of direct calls during optimization instead. As [Reid explained in the libc++ discussion](https://github.com/llvm/llvm-project/issues/62648#issuecomment-2711610466), that leaves the compiler free to choose a different cutoff depending on whether you're optimizing for speed or size.

The LLVM pass, [JumpTableToSwitch](https://github.com/llvm/llvm-project/pull/77709), had been around since early 2024. One of the first attempts to enable it by default ran into trouble building Flang, LLVM's Fortran compiler. [David Spickett timed one source file](https://github.com/llvm/llvm-project/pull/83229#issuecomment-1969427748) with different limits on the number of table entries. With a limit of eight it compiled in a minute or two. At nine it was still compiling after 40 minutes.

An [inliner fix](https://github.com/llvm/llvm-project/pull/190092) addressed the [Flang reproducer](https://github.com/llvm/llvm-project/pull/189782#issuecomment-4194724193). Aiden Grossman [tried enabling the pass again in April 2026](https://github.com/llvm/llvm-project/pull/190674). After [two more reverts](https://github.com/llvm/llvm-project/pull/195776), the change [stuck on May 5](https://github.com/llvm/llvm-project/commit/a80d2a719374).

I promised to rerun the benchmarks once the pass shipped. [LLVM 23.1.0](https://github.com/llvm/llvm-project/releases/tag/llvmorg-23.1.0) came out on August 25.

## How many alternatives fit?

I found two [defaults in `JumpTableToSwitch.cpp`](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L29-L42). LLVM [skips the table](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L92-L105) if it has more than 10 entries or if any one function in it exceeds 50 instructions in LLVM's intermediate representation (IR). Even if the pass produces a switch, the compiler still has to decide which calls to inline.

In libstdc++ 15.2.0, `std::visit` on a single variant uses a `switch` instead of its function-pointer table when the variant has at most 11 alternatives ([see the comment](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1844)). [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) measured what that switch did for a three-alternative variant.

<span id="sizing-your-variant"></span>
Visiting two variants together is a different case. Clang 23.1.0 still [calls through libc++'s 3x3 `__fmatrix`](https://godbolt.org/z/h4hYMW5qn) with the pass on, and libstdc++ 15.2.0 [reserves its switch for single-variant visits](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1851).

For a single variant with small functions, I expected libc++ to fall back to the table at eleven alternatives and libstdc++ at twelve. Here's what I got on Compiler Explorer with Clang 23.1.0 and libc++ at ten, using a cut-down barrier without the volatile `sink` store:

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

There's still an indirect jump, but its targets are labels inside `run()`. Each label holds one alternative's `store` body. With eleven alternatives, the visitor's captures end up on the stack:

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

Clang 22.1.4 called through the table at every size I tested. The dispatcher [reads the captures back through two more pointer hops]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) before it does the one multiply-add.

## Ten, Then Eleven, on the Xeon

I used the series' write barrier example, a small function that runs when you store a value. Each alternative does a different multiply-add and writes its index to a volatile `sink`, so the compiler can't fold identical cases together. For the first test (shape S), I visited the same variant 100 million times with the last of the N alternatives active.

In both tables, `i` means the visitor was inlined and `t` means the binary calls through a function-pointer table.

| N | GCC 15.2.0 | Clang 22.1.4 libc++ | Clang 23.1.6 libc++ | Clang 23.1.6 libc++, pass off | Clang 23.1.6 libc++, limit 16 | Clang 23.1.6 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 1.579 i | 4.241 t | 1.316 i | 4.244 t |  | 1.444 i |
| 6 | 14.090 i* | 4.261 t | 1.675 i | 4.259 t |  | 1.804 i |
| 10 | 14.690 i* | 4.265 t | 1.676 i | 4.219 t |  | 1.818 i |
| 11 | 14.383 i* | 4.460 t | **4.460 t** | 4.475 t | 1.799 i | 1.914 i |
| 12 | 3.396 t | 4.279 t | 4.258 t | 4.254 t | 1.675 i | **3.786 t** |
| 16 | 3.503 t | 4.436 t | 4.445 t | 4.451 t | 1.823 i | 3.873 t |

*Nanoseconds per call, best of 3. I left N = 9 out of both tables for space. The [full results](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_table.md) include it. The starred entries include an unexpected divide.*

Going from ten to eleven alternatives also changes which `store` runs. To keep the arithmetic the same, I recompiled the eleven-alternative version with `-mllvm -jump-table-to-switch-size-threshold=16`. The time dropped from 4.46 to 1.80 ns per call. With that setting, the visitor still inlined at sixteen.

Disabling the pass with `-mllvm -enable-jump-table-to-switch=false` brought Clang 23.1.6 back to within 0.05 ns of Clang 22.1.4 at every size I tested. Switching to `-O3` alone didn't move the cutoff ([N = 10](https://godbolt.org/z/PbdavzMWx), [N = 11](https://godbolt.org/z/7xr8sEcMs)). With libstdc++ 15.2.0 the jump came one alternative later, from 1.91 ns at eleven to 3.79 ns at twelve.

## Why Was an Inlined Visit Taking 14 ns?
{: #the-column-that-looked-wrong }

At six alternatives, GCC 15.2.0 took 14.09 ns per call. Clang 23.1.6 took 1.80 ns with the same libstdc++ headers. Both had inlined the visitor. Even the indirect call at twelve alternatives took only 3.40 ns on GCC 15.2.0.

I ran `perf stat` on both binaries for 50 million iterations plus a million warmup calls. Neither had many branch misses, machine clears or store-forwarding stalls.

| [Counter](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_perf.txt) | GCC 15.2.0 | Clang 23.1.6 + libstdc++ |
|---|---:|---:|
| Instructions retired | 812M | 815M |
| Cycles | 1,482M | 193M |
| Microcode sequencer uops | 2,647M | 0.70M |

The microcode sequencer delivered about 52 extra uops per iteration in the GCC 15.2.0 build. [Agner Fog's instruction tables](https://www.agner.org/optimize/instruction_tables.pdf) list `idiv r64` on Skylake at 57 uops.

I found a 64-bit `idiv` in each switch case. GCC 15.2.0 was dividing on every iteration just to compute `i % 64`, an index into a 64-element array. The warmup used a single `and`. Even at N = 3 the timed loop kept the signed remainder calculation, but used shifts and a mask instead of a divide.

[At N = 6](https://godbolt.org/z/co887M575), I saw the divide with GCC 13.4.0 through 15.2.0 but not with the GCC 17.0.0 development build I tried. The [20-line reduction](https://godbolt.org/z/raWzGWjP9) doesn't even use `std::visit`. On that example, the December 18, 2026 build of GCC 17.0.0 still lost track of the fact that `i` can't be negative. It used extra shifts to handle negative inputs instead of a single `and`. Both Compiler Explorer links use a moving snapshot for the development compiler.

I [reported the regression and bisected it to r13-3856](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=129539#c2), a change to jump threading.

## Mixing the Types

In [Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}), visiting randomly selected alternatives on GCC 15.2.0 took 13.95 ns per call, up from 1.47 ns for a single target. For the second test (shape M), I filled an array of 4,096 variants with pseudorandom choices from all N alternatives, then visited them in order, wrapping around at the end.

| N | GCC 15.2.0 | Clang 22.1.4 libc++ | Clang 23.1.6 libc++ | Clang 23.1.6 libc++, pass off | Clang 23.1.6 libc++, limit 16 | Clang 23.1.6 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 2.031 i | 14.500 t | 5.228 i | 14.514 t |  | 5.209 i |
| 6 | 13.905 i | 16.898 t | 13.942 i | 16.873 t |  | 14.138 i |
| 10 | 15.227 i | 17.976 t | 14.881 i | 18.009 t |  | 14.992 i |
| 11 | 15.080 i | 18.212 t | **18.194 t** | 18.219 t | 14.968 i | 14.565 i |
| 12 | 17.220 t | 18.294 t | 18.285 t | 18.307 t | 15.073 i | **18.618 t** |
| 16 | 17.682 t | 18.758 t | 18.752 t | 18.757 t | 15.085 i | 19.062 t |

*ns per call, best of 3.*

At ten alternatives, Clang 23.1.6 with libc++ saved about 3 ns per call over Clang 22.1.4. Both averaged about 0.9 branch misses per call. The difference I could see in `perf stat` was the instruction count: 21 per call instead of 34. The inlined version no longer spills the captures or makes the call.

The array itself takes up 32 KiB with libc++ (8 bytes per variant), as much as this Xeon's entire L1 data cache. With libstdc++ it's 8 KiB (2 bytes per variant).

### Why only 2 ns at three alternatives?

At N = 3, the same sequence repeated every 4,096 calls. With libc++, I measured 0.66 branch misses per call on Clang 22.1.4 and 0.28 on Clang 23.1.6. GCC 15.2.0 with libstdc++ managed just 0.04.

I compared the assembly from both compilers using the same libstdc++ headers. [GCC 15.2.0](https://godbolt.org/z/nz7cq86dr) tests index 1 first. [Clang 23.1.0](https://godbolt.org/z/5x8znc5EM) tests index 2 first and shares the final store across cases. Both use two conditional branches to choose among the three alternatives.

After [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}), I tried moving each loop in four-byte steps from 0 to 60 bytes. Moving the GCC 15.2.0 loop by four bytes took it from 2.06 to 5.61 ns. Moving the Clang 23.1.6 loop by 28 bytes took it from 5.21 to 2.00 ns. The instructions in each loop stayed the same. For each compiler, just [two of the sixteen offsets](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_n3m_placement_notes.md) gave very low miss rates.

## What if you write the table yourself?

Jonathan Wakely's [libstdc++ commit](https://gcc.gnu.org/g:cfb582f62791dfadc243d97d37f0b83ef77cf480) for [PR 78113](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=78113) explains why the header uses a switch: "GCC does not do a good job of optimizing the table of function pointers used for variant visitation."

I tried a `static constexpr` array of function pointers indexed at runtime, without `<variant>`. GCC 15.2.0 called through the table at all three sizes I tried, even with just three entries. Clang 23.1.6 turned ten entries into a switch and called through the table at eleven ([N = 10](https://godbolt.org/z/4dG48qM8j) and [N = 11](https://godbolt.org/z/fh9YqnrTM), GCC 15.2.0 and Clang 23.1.0 side by side). That pattern has been open as [PR 86912](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=86912) since 2018 and again as [PR 114452](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=114452) in 2024.

## The Other Limit
{: #fifty-instructions }

I also tried [three alternatives with a larger `store`](https://godbolt.org/z/TGvT6adds). With Clang 23.1.6, the functions in libc++'s table came to 8, 13 and 54 IR instructions. The last one exceeded LLVM's limit of 50, so all three went through the table. [With libstdc++](https://godbolt.org/z/T4K958E8o) all three inlined.

That was a compile-only test. I wanted to know what the larger function cost me when I only called the smallest one. For [Part 9]({% link preview/how-a-slow-path-i-never-called-made-my-hot-path-slower.md %}), I cut the example down to two alternatives and made the fast one just `x + 1`.

### How I Measured It
{: #how-this-was-measured }

Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, perf 4.18, pinned with `taskset -c 0`. I used GCC 15.2.0 and Clang 22.1.4 / 23.1.6 with matching libc++ releases, plus Clang 23.1.6 with libstdc++ 15.2.0 via `--gcc-toolchain`. All came from conda-forge. I linked statically against the GCC 15.2.0 environment's sysroot because the host runs glibc 2.28.

Flags: `-std=c++17 -O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`. Compiler Explorer examples use Clang 23.1.0 rather than 23.1.6.

Each timing is the best of three runs of 100 million calls after a million warmup calls. Checksums matched across toolchains for each workload and N. I used a script to distinguish jumps within `main` from calls to separate functions.

I [repeated both workloads](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/main/results/jts_cliff_placement.csv) with 32-byte function and loop alignment at N = 10 and 11 for Clang 23.1.6 with libc++, and at N = 11 and 12 for both compilers with libstdc++. No timing changed by more than 1.7%.

{% include newsletter.html %}

---

*The [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark) has the benchmarks, classifier and raw results.*

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [The Alignment Cliff: When a Function Crosses a Cache Line]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %})

**Next:** [How a Slow Path I Never Called Made My Hot Path 3.5× Slower]({% link preview/how-a-slow-path-i-never-called-made-my-hot-path-slower.md %})
