---
title: "Clang 23 Fixed std::visit, Up to Ten Types"
date: 2026-11-22
categories: [C++, Performance]
# Restore on real publish (tag pages only exist for posts, so htmlproofer fails on a page):
# tags: [std-variant, std-visit, llvm, clang, libcxx, libstdcxx, jump-table-to-switch, gcc, dispatch]
description: >-
  LLVM 23's JumpTableToSwitch pass inlines std::visit through libc++'s dispatch table,
  for up to ten alternatives. libstdc++'s header switch stops at eleven. Past that, everyone
  calls through a table.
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

Clang 23 now inlines `std::visit` through libc++'s dispatch table, as long as your variant has ten alternatives or fewer.

A few weeks after [Part 3]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) went up, [Reid Kleckner](https://reidkleckner.dev) from the LLVM project wrote to tell me the post was missing half the story. Since early 2024, LLVM has had a mid-level transform that recognizes an indirect call through a constant table of function pointers and rewrites it as a `switch` of direct calls. Nobody had done the work of testing it at scale to turn it on by default, so it sat behind a flag. Aiden Grossman finally did: the pass was enabled on April 17, reverted, re-enabled, reverted again, and [stuck on May 5](https://github.com/llvm/llvm-project/commit/a80d2a719374) ([#195776](https://github.com/llvm/llvm-project/pull/195776)). Reid's point was that this fixes the problem in the optimizer, so the library doesn't have to bake a `switch` into its headers and bloat debug builds. I added a note to Part 3 and promised a benchmark once it shipped in a released Clang.

I was happy to see someone from the LLVM community reach out and point out that a fix was already in place. It shipped in LLVM 23.1.0 on August 25, and this is that benchmark.

## Reading the Pass Before Running It

Before building anything, I read the pass. [`JumpTableToSwitch.cpp`](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L29-L42) has two hidden options, and their defaults decide everything that follows:

- `jump-table-to-switch-size-threshold = 10`: tables with more than 10 entries are left alone.
- `jump-table-to-switch-function-size-threshold = 50`: so is any table where one of the functions is longer than 50 IR instructions.

libstdc++ has its own number. Since GCC 12, `std::visit` on a single variant [uses a `switch`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1844) instead of its function-pointer table when the variant has at most `__max = 11` alternatives (the source comment reads "These go to eleven."). [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) measured what that switch did for a three-alternative variant.

So the prediction was two cliffs, one alternative apart. A quick Compiler Explorer sweep agreed. Here's Clang 23 with libc++ at ten alternatives, on a cut-down version of the benchmark's barrier (no volatile `sink` store):

```nasm
; Clang 23.1, libc++, 10 alternatives: JumpTableToSwitch fired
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

The jump goes to a label inside `run()`, and each label holds that alternative's `store` body. Add one alternative and the table has 11 entries:

```nasm
; Clang 23.1, libc++, 11 alternatives: the pass declined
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

That's the same shape of code Clang 22 emits at every N. The called dispatcher then [reads the captures back through two more pointer hops]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) before it does the one multiply-add.

## Ten, Then Eleven, on the Xeon

The benchmark is the series' barrier example widened to N alternatives: `BarrierSet<I>::store` writes `value * (2I + 3) + I` and a volatile `sink`, so no two bodies are identical and identical-code folding can't shrink the table. Shape S visits one variant 100M times, the shape every earlier part used, holding the last alternative (index N-1). Each binary's disassembly was classified by a script: `i` means the visitor ended up inlined behind a local switch, `t` means a call through a function-pointer table.

| N | GCC 15.2 | Clang 22 libc++ | Clang 23 libc++ | Clang 23 libc++, pass off | Clang 23 libc++, threshold 16 | Clang 23 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 1.579 i | 4.241 t | 1.316 i | 4.244 t |  | 1.444 i |
| 6 | 14.090 i* | 4.261 t | 1.675 i | 4.259 t |  | 1.804 i |
| 10 | 14.690 i* | 4.265 t | 1.676 i | 4.219 t |  | 1.818 i |
| 11 | 14.383 i* | 4.460 t | **4.460 t** | 4.475 t | 1.799 i | 1.914 i |
| 12 | 3.396 t | 4.279 t | 4.258 t | 4.254 t | 1.675 i | **3.786 t** |
| 16 | 3.503 t | 4.436 t | 4.445 t | 4.451 t | 1.823 i | 3.873 t |

*ns per call, best of 3. N = 9 is in the companion repo and matches N = 10. \* see the next section.*

Clang 23 with libc++ runs at 1.3 to 1.7 ns through ten alternatives and jumps to 4.46 ns at eleven, the same as Clang 22. Turning the pass off with `-mllvm -enable-jump-table-to-switch=false` reproduces Clang 22 at every N, so the pass is the whole difference. Raising the threshold to 16 moves the cliff past the end of the sweep; `-O3` leaves it where it is ([N = 10](https://godbolt.org/z/PbdavzMWx), [N = 11](https://godbolt.org/z/7xr8sEcMs)). Clang 23 compiling against GCC 15.2's libstdc++ headers stays between 1.44 and 1.91 ns through eleven and jumps to 3.79 ns at twelve, where the header switch gives up.

## The Column That Looked Wrong

The starred GCC cells stopped me. GCC 15.2 with its own libstdc++ should behave like Clang 23 with the same headers, and at N = 3 it does. At N = 6 through 11 it takes 14 ns, four times slower than its own pointer-table path at N = 12.

In a 50M-iteration `perf stat` run, both binaries retired about 812 million instructions, with negligible branch misses, machine clears and store-forwarding stalls in both. GCC needed 7.7 times the cycles. The front-end counters gave it away: `idq.ms_uops`, the uops delivered by the microcode sequencer, was 2.65 billion for GCC and 0.70 million for Clang. About 52 microcoded uops per iteration is one 64-bit signed divide: [Agner Fog's instruction tables](https://www.agner.org/optimize/instruction_tables.pdf) list `idiv r64` on Skylake at 57 uops.

GCC keeps the switch at the top of the timed loop, unrolls each case's body twice, and jumps back to the switch every second iteration. In those case bodies, `i % 64` is compiled as `mov $0x40,%esi` once and `cqto; idiv %rsi` on every iteration, while the warmup loop in the same function uses `and $0x3f`. The same source on Compiler Explorer emits the `idiv` with GCC 13.4, 14.3 and 15.2, and not with GCC 11.4, 12.4 or trunk at the time of writing ([GCC 12.4, 13.4, 15.2 and trunk at N = 6](https://godbolt.org/z/co887M575)). It's a codegen problem in the loop body, not in the dispatch, and it only touches GCC's shape S column. Trunk is clean only by luck: in a [20-line reduction](https://godbolt.org/z/raWzGWjP9), GCC 12.4 compiles `% 64` on the counter to an `and`, and trunk still emits a signed remainder.

## When Every Call Picks a Different Type

[Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}) showed that a type-stable loop flatters every mechanism. Shape M visits a 4096-element array of variants whose alternatives are drawn at random from all N types, so each call really dispatches. The 4096-entry sequence repeats, but from N = 6 up it is too long and too random for the predictor to learn.

| N | GCC 15.2 | Clang 22 libc++ | Clang 23 libc++ | Clang 23 libc++, pass off | Clang 23 libc++, threshold 16 | Clang 23 libstdc++ |
|---|---|---|---|---|---|---|
| 3 | 2.031 i | 14.500 t | 5.228 i | 14.514 t |  | 5.209 i |
| 6 | 13.905 i | 16.898 t | 13.942 i | 16.873 t |  | 14.138 i |
| 10 | 15.227 i | 17.976 t | 14.881 i | 18.009 t |  | 14.992 i |
| 11 | 15.080 i | 18.212 t | **18.194 t** | 18.219 t | 14.968 i | 14.565 i |
| 12 | 17.220 t | 18.294 t | 18.285 t | 18.307 t | 15.073 i | **18.618 t** |
| 16 | 17.682 t | 18.758 t | 18.752 t | 18.757 t | 15.085 i | 19.062 t |

*ns per call, best of 3.*

Mispredicted branches dominate here: every mechanism lands between 13.9 and 19.1 ns from N = 6 up. The cliffs are still there, 2 to 4 ns each, and `perf stat` says they aren't about prediction. At N = 10, Clang 23 and Clang 22 both mispredict about 0.9 times per call, which is what ten equally likely targets should cost. The inlined version runs 21 instructions per call against 34, because the capture spills, the call and the return are gone. At N = 3 the predictor gets a real chance and the counters split: 0.66 mispredictions per call for Clang 22, 0.28 for Clang 23 and 0.04 for GCC 15.2. GCC 15.2's 2.0 ns is [placement luck]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}): both compilers emit the same two `cmp`/`jcc` pairs per call ([GCC 15.2](https://godbolt.org/z/nz7cq86dr), [Clang 23.1](https://godbolt.org/z/5x8znc5EM)), and when I shifted the identical loop by 0 to 60 bytes, each learned the repeating 4096-entry sequence at only 2 of 16 offsets. GCC's default build landed on one; Clang 23's didn't. (One more difference across libraries: libc++'s variant is 8 bytes against libstdc++'s 2, so the 4096-element array fills the whole 32 KiB L1 data cache in the libc++ columns.)

## Fifty Instructions

The size threshold is the other limit, and it doesn't care about N. I wrote a three-alternative variant whose third alternative is a G1-style barrier: an SATB pre-barrier, then a card-marking post-barrier with a region-crossing check, each with a slow path. libc++'s dispatcher for that alternative is 54 IR instructions, which I confirmed by moving the limit: with `-mllvm -jump-table-to-switch-function-size-threshold=53` the table stays, at 54 it becomes a switch. At the default of 50 the pass skips the whole table, and the assembly is identical with it on or off: `callq *(%rdx,%rcx,8)` through `__fmatrix` at N = 3 ([Clang 23.1 on Compiler Explorer](https://godbolt.org/z/TGvT6adds)). GCC 15.2 and Clang 23 with libstdc++ inline all three bodies behind the header switch ([GCC 15.2 on Compiler Explorer](https://godbolt.org/z/T4K958E8o)), because the header has no size limit. The barriers in the sweep are deliberately tiny, so this limit never shows up in the sweep.

## Where GCC Stands

libstdc++ solved this at the header level. Jonathan Wakely's [GCC 12 commit](https://gcc.gnu.org/g:cfb582f62791dfadc243d97d37f0b83ef77cf480) for [PR 78113](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=78113) says it plainly: "GCC does not do a good job of optimizing the table of function pointers used for variant visitation." The header avoids the table for the common case.

The compiler-side fix is still pending. Strip `<variant>` away and index a hand-written `static constexpr` array of function pointers at runtime, and GCC 15.2 calls through the table at all three sizes I tried, including three entries; Clang 23 turns ten entries into a switch and calls through the table at eleven ([N = 10](https://godbolt.org/z/4dG48qM8j) and [N = 11](https://godbolt.org/z/fh9YqnrTM), GCC 15.2 and Clang 23.1 side by side). That pattern has been open as [PR 86912](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=86912) since 2018 and again as [PR 114452](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=114452) in 2024.

## Sizing Your Variant

If you visit a single variant of up to ten small alternatives, both standard libraries now give you inlined dispatch on their current compilers. At eleven, only libstdc++ does. From twelve on, nobody does unless you raise LLVM's threshold yourself, and a large visitor body takes libc++ out of the running at any N. Visiting two variants at once gets none of this: Clang 23.1 still [calls through libc++'s 3x3 `__fmatrix`](https://godbolt.org/z/h4hYMW5qn) with the pass on, and libstdc++ 15.2 [keeps its switch for single-variant visits](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1851). Reid's argument for putting the fix in the optimizer holds up; the optimizer and the header just picked cutoffs one alternative apart.

### How this was measured

Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, one core via `taskset -c 0`. `-std=c++17 -O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`. 100M iterations after 1M of warmup, best of 3 runs; every (N, shape) pair produced the same checksum on every toolchain, and one cell with a 5.4% outlier run agreed with its best on five more runs. Because [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) showed how much code placement alone can move these numbers, every cell on either side of a cliff was also rebuilt with 32-byte instead of 64-byte alignment, which moves the code; none changed by more than 1.7%. The mechanism tags come from a script that resolves every indirect branch in `main` to its table and checks whether the entries land inside `main` (a switch) or in other functions (a pointer table).

{% include newsletter.html %}

---

*Benchmarks, the classifier script and every raw run are in the [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark). Measured on Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, perf 4.18. GCC 15.2.0 and Clang 22.1.4 / 23.1.6 with libc++ 22.1.4 / 23.1.6, all from conda-forge via micromamba; every binary is linked fully static (libc++ and libc++abi included) against the GCC 15.2 environment's sysroot because the host's glibc 2.28 is older than the toolchains'. Clang 23 + libstdc++ builds use GCC 15.2's headers via `--gcc-toolchain`. Compiler Explorer links use Clang 23.1.0, the newest Clang 23 there, which produces the same dispatch code. Sources: [`JumpTableToSwitch.cpp` at llvmorg-23.1.6](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp), [libstdc++ 15.2 `<variant>`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0).*

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [The Alignment Cliff: When a Function Crosses a Cache Line]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %})

**Next:** The dispatch series ends here. The concurrency series began back in June with [What Does a Lock Actually Cost? Concurrent Counters in C++]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}).
