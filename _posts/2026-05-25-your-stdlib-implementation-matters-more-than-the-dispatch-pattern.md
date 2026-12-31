---
title: "Nothing Changed but the Compiler"
date: 2026-05-25
categories: [C++, Performance]
tags: [dispatch, variant, virtual, stdlib, libstdc++, libc++, benchmarks, gcc]
description: >-
  std::variant went from the slowest dispatch mechanism on GCC 11 to the
  fastest on GCC 12. Nothing changed but the compiler.
image:
  path: /assets/img/og/your-stdlib-implementation-matters-more-than-the-dispatch-pattern.png
  alt: "Nothing Changed but the Compiler"
  hero: false
---

With GCC 11.4, `std::visit` took 3.72 ns to run the right code for the type held in a `std::variant`. A virtual call took 2.39 ns. GCC 12 had optimized `std::visit`, so I rebuilt the same source with GCC 12.4. `std::visit` dropped to 1.44 ns, and the virtual call didn't change.

In the [previous post]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}), I traced the GCC 11 cost to libstdc++'s function pointer table and to lambda captures passed through the stack. "Variant is slower than virtual" turned out to be a fact about libstdc++ up to GCC 11.

The benchmark writes to memory through one of three small types, `EpsilonBS`, `SerialBS` or `G1BS`, modelled on garbage collectors. `EpsilonBS` only does the write. The other two add some of the bookkeeping a collector needs. The type is chosen at startup and stays the same for all 100 million calls.

## The Numbers

Here is the same benchmark source, 100M iterations on an Intel Xeon Gold 6130, built with seven GCC versions:

| Compiler | variant (ns/call) | virtual (ns/call) | Faster approach (speedup) |
|----------|-------------------|--------------------|--------------------|
| GCC 9.5 | 3.95 | 2.39 | virtual (1.65x) |
| GCC 10.4 | 3.59 | 2.39 | virtual (1.50x) |
| GCC 11.4 | 3.72 | 2.39 | virtual (1.56x) |
| **GCC 12.4** | **1.44** | **2.39** | **variant (1.66x)** |
| GCC 13.4 | 1.44 | 2.39 | variant (1.66x) |
| GCC 14.3 | 1.44 | 2.39 | variant (1.66x) |
| GCC 15.2 | 1.47 | 2.42 | variant (1.65x) |

All seven versions compiled with the same flags (`-O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`) and measured on the same hardware in the same session. The alignment flags eliminate code placement artifacts that can add up to 0.96 ns per call to indirect call benchmarks. One number still wobbles: GCC 11's variant time moves between two values from run to run, about 3.59 and 3.74 ns. This table caught the upper one; [Part 3]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) and [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) report 3.59.

## What GCC 12 Did

The improvement has a name in [libstdc++ 12.4's source](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-12.4.0):

```cpp
constexpr size_t __max = 11; // "These go to eleven."
```

For single-variant visits with 11 or fewer alternatives, [GCC 12 added a switch-based fast path](https://gcc.gnu.org/git/?p=gcc.git;a=blobdiff;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-12.1.0;hpb=releases/gcc-11.4.0) in `__do_visit`. Instead of building a function pointer table and calling through it, the compiler generates a `switch` on the variant's index and inlines the visitor body directly into each case.

In source form, the switch looks like this:

```cpp
// What GCC 12's __do_visit effectively generates (simplified)
switch (__v.index()) {
    case 0: return __visitor(std::get<0>(__v));  // EpsilonBS
    case 1: return __visitor(std::get<1>(__v));  // SerialBS
    case 2: return __visitor(std::get<2>(__v));  // G1BS
}
```

The optimizer then goes further. Since the variant doesn't change type inside the loop, the compiler hoists the switch above the loop and jumps directly to the matching case's loop body. The switch runs once; the loop runs 100M times with the visitor inlined. (The optimization depends on the variant staying type-stable across iterations. [Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}) measures what happens when it doesn't.)

Here's the GCC 9.5.0 hot loop. Unlike GCC 11.4.0 in the previous post, it keeps the valueless check (`cmpb` and `cmove`):

```nasm
; GCC 9 -- function pointer table dispatch
.L37:
    movzbl 23(%rsp), %eax        ; load variant discriminant
    movq   %rbp, 32(%rsp)        ; STORE 1: spill to lambda capture
    cmpb   $-1, %al              ; valueless check (can't fire, still checked)
    movq   %r13, 40(%rsp)        ; STORE 2: spill to lambda capture
    cmove  %r14, %rax            ; conditional move for valueless
    movq   %r12, %rsi            ; pass variant address
    movq   %rbx, %rdi            ; pass lambda capture address
    call   *(%r15,%rax,8)        ; indirect call through _S_vtable
    ; ... loop counter update ...
    jle    .L37                  ; loop
```
[See it on Compiler Explorer →](https://godbolt.org/z/nf93T6nTx) (GCC 9.5 and GCC 12.4 side by side)

Seven instructions before the call. Two stack stores, a valueless check, and an indirect call through a function pointer table. The called function then reads those captures back from the stack.

Here's the GCC 12 hot loop for the same source code, same variant alternative (SerialBS, index 1):

```nasm
; GCC 12 -- switch optimization + loop hoisting
.L28:
    movq   %rdx, %rax             ; i
    andl   $63, %eax              ; i % 64
    movl   %edx, -288(%rbp,%rax,4) ; store directly into heap array
    incq   %rdx                   ; ++i
    movl   $1, sink(%rip)         ; side effect (volatile write)
    cmpq   $100000000, %rdx       ; done 100M iterations?
    jne    .L28                   ; loop
```
[See it on Compiler Explorer →](https://godbolt.org/z/nf93T6nTx) (GCC 9.5 and GCC 12.4 side by side)

Seven instructions total, including the loop counter and branch. There's no call left at all; the visitor body is inlined into the loop.

The compiler checked the variant index once before entering the loop (`cmpb $1, %bl` earlier in the function), then jumped to the matching loop body. What's left is a tight loop indistinguishable from hand-written code.

The table machinery is gone from the binary too. GCC 9 emits eight symbols for visit dispatch (two `_S_vtable` tables and six `__visit_invoke` functions, three for each `std::visit` call site); GCC 12 emits none.

Compare that to the virtual dispatch loop as GCC 9 through GCC 11 compile it:

```nasm
; Virtual dispatch -- GCC 9 through GCC 11 (GCC 12+ keeps the object pointer in %r12)
.L34:
    movq   8(%rsp), %rdi          ; reload object pointer from the stack
    movq   %rbx, %rax             ; i
    andl   $63, %eax              ; i % 64
    leaq   0(%rbp,%rax,4), %rsi   ; addr = &heap[i % 64]
    movq   (%rdi), %rax           ; load vptr (dependent load 1)
    movl   %ebx, %edx             ; value argument
    call   *16(%rax)              ; vtable entry (dependent load 2) + indirect call
    incq   %rbx                   ; ++i
    cmpq   $100000000, %rbx       ; done 100M iterations?
    jne    .L34                   ; loop
```
[See it on Compiler Explorer →](https://godbolt.org/z/oK56MKco8) (GCC 11.4 and GCC 12.4 side by side)

Virtual dispatch can't be optimized away the same way. The compiler can't hoist the vtable lookup out of the loop: the call is opaque, so as far as the compiler knows, the callee could change the object's dynamic type between iterations (even though it doesn't in this benchmark). The indirect call through the vtable prevents inlining. The two dependent loads are the structural cost of the mechanism, and they survive on every GCC version.

GCC 12 does improve the loop, with the same codegen change [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) measured at 0.01 ns. It keeps the object pointer in `%r12` instead of reloading it from the stack, and `perf stat` on the Xeon shows loads dropping from five to four per call. The time doesn't move, because the loop issues the same 18 micro-ops per call either way. At Skylake's four per cycle that is 4.5 cycles, and with the front end leaving about one issue slot in ten empty, each call lands at five cycles whichever compiler built it.

## The Timeline: How Three Stdlibs Diverged

The switch optimization didn't appear everywhere at once. Each major standard library took a different path:

| Year | libstdc++ (GCC) | libc++ (Clang) | MSVC STL |
|------|-----------------|----------------|----------|
| 2017 | Function pointer table only | Function pointer table only | Graduated switches (internal, pre-open-source) |
| 2019 | + `__never_valueless` | -- | Open-sourced with switches already in place |
| 2020 | -- | Switch upstreamed, reverted twice (binary size) | -- |
| **2022** | **+ switch for <= 11 alternatives** | Still table-only | -- |
| 2025 | + C++26 member visit | Still table-only | -- |
| **2026** | -- | **LLVM JumpTableToSwitch pass (optimizer-level fix)** | -- |

**libstdc++ (GCC):** Five years of table-only dispatch (GCC 7 through 11), then a single commit in GCC 12 added the switch path with a threshold of 11 alternatives. The threshold hasn't changed since. Earlier versions weren't idle. GCC 8 added compact index types (smaller variant objects), GCC 9 added the [`_Never_valueless_alt`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-9.1.0#l370) optimization that eliminates the valueless check for trivially copyable types. None of those touched the dispatch path.

**libc++ (Clang/LLVM):** The switch optimization was [upstreamed in August 2020](https://github.com/llvm/llvm-project/commit/a175a96) based on the mpark::variant implementation, then [reverted](https://github.com/llvm/llvm-project/commit/057028e) due to internal failures at Google. It was [re-applied in October 2020](https://github.com/llvm/llvm-project/commit/35d2269), then [reverted again in November 2020](https://github.com/llvm/llvm-project/commit/9c09757bca) due to substantial binary size increases in non-optimized builds. As of [LLVM 23.1](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.0/libcxx/include/variant), the switch path has not been re-applied to the headers. Instead, LLVM added a mid-level optimizer pass ([JumpTableToSwitch](https://github.com/llvm/llvm-project/pull/190674), [enabled by default](https://github.com/llvm/llvm-project/commit/a80d2a719374) in May 2026) that recognizes the function-pointer-table pattern and transforms it to a switch at `-O2`. libc++ keeps its compact headers and small debug builds; the optimizer recovers the switch form. It shipped in LLVM 23.1.0.

**MSVC STL:** Had graduated switches before the STL was even [open-sourced in September 2019](https://github.com/microsoft/STL). The [visit implementation](https://github.com/microsoft/STL/blob/vs-2022-17.14/stl/inc/variant) uses `_STL_STAMP` macros to generate switch cases in powers of four: 4 cases, 16, 64, and 256. Beyond 256 total states (the product of all variant sizes for a multi-variant visit), it falls back to a function pointer table. It also flattens all variant indices into a single canonical integer biased by +1, so the valueless state maps to case 0 rather than requiring a separate check. I haven't benchmarked MSVC here (the series focuses on GCC/Linux), but the approach is the most sophisticated of the three from a design perspective.

## Michael Park's Own Benchmark

Michael Park [wrote libc++'s variant implementation](https://github.com/llvm/llvm-project/commit/0d3d8de014f1012dd0b2c2c077099cf6face44e5) in 2016. He then created the standalone [mpark::variant](https://github.com/mpark/variant) library as a C++11/14 backport, where he implemented *both* dispatch strategies (table and switch) and benchmarked them head-to-head.

His [January 2019 results](https://mpark.github.io/programming/2019/01/22/variant-visitation-v2/) were unambiguous:

| Alternatives | Table (ns) | Switch (ns) | Speedup |
|---|---|---|---|
| 5 | 10,607 | 3,815 | 2.8x |
| 15 | 12,432 | 2,950 | 4.2x |
| 32 | 10,590 | 2,927 | 3.6x |

The switch approach was 2-4x faster across the board. libstdc++ added a switch path of its own in GCC 12, three years later; libc++, as the timeline shows, still hasn't.

Park is also the author of the C++20 `visit<R>()` overload ([P0655](https://wg21.link/P0655)) and the pattern matching proposal ([P2688](https://wg21.link/P2688)), which missed C++26 and now targets C++29 with a `match` expression that could replace `std::visit` entirely.

## What's Coming

**C++26 member visit** ([P2637](https://wg21.link/P2637)): `v.visit(f)` instead of `std::visit(f, v)`, written with deducing `this`. It's a convenience: [libstdc++ 15.1's version](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.1.0#l1751) casts `*this` to the variant and calls `std::visit`, so it compiles to the same dispatch.

**Pattern matching** ([P2688](https://wg21.link/P2688)): A `match` expression, now aimed at C++29, that would move dispatch from a library mechanism (where the optimizer has to reverse-engineer the intent from template metaprogramming) to a language construct (where the compiler knows exactly what's happening from the start). The entire `std::visit` implementation strategy (table vs switch, valueless checks, lambda captures) becomes irrelevant.

## Checking Your Own Toolchain

If you're on GCC 11 or earlier, `std::visit` dispatches through a function pointer table, and moving to GCC 12 or later makes a type-stable loop like this one about 2.6x faster for small variants ([Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}) covers what happens when the type changes every call). On Linux, Clang can link either libc++ or libstdc++. To find out which:

```bash
echo '#include <variant>' | clang++ -xc++ -dM -E - | grep _LIBCPP
```

If that prints a define, you're on libc++ and get no switch path from the headers. If it prints nothing, you're on libstdc++, and version 12 or later has the switch. On macOS, Clang defaults to libc++. If you're stuck on an older compiler and the dispatch is hot, the [lazy resolution pattern]({% post_url 2026-05-12-lazy-resolution-resolve-once-dispatch-forever %}) from Part 2 doesn't depend on the stdlib at all.

[Part 1]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}) and [Part 3]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}) of this series both reported "std::variant is slower than virtual dispatch," and that was only true through GCC 11. A benchmark that says "GCC" without a version number is incomplete, and that includes mine.

## Why the Alignment Flags?

You might have noticed `-falign-functions=64 -falign-loops=64` in the benchmark methodology. Without those flags, virtual dispatch measured anywhere from 2.39 ns to 2.87 ns depending on the GCC version, and the spread came from where the hot code landed in the binary rather than from what the compiler generated. [Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) traces how I found that 0.48 ns ghost, and [Part 7]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %}) pins the mechanism on the micro-op cache: at some code offsets, the front end leaves delivery slots empty.

---

*All benchmarks and source code are in the [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark). Measured on Intel Xeon Gold 6130, `-O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`, pinned to a single core with `taskset -c 0`. GCC versions: 9.5.0, 10.4.0, 11.4.0, 12.4.0, 13.4.0, 14.3.0 (all via conda-forge); 15.2 conda-forge binary, statically linked (Xeon host glibc 2.28 predates GCC 15's glibc 2.34 requirement). 100M timed iterations after 1M warmup; best of 3 runs reported. Stdlib source: [libstdc++ 12.4 `<variant>`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-12.4.0). Load and micro-op counts from `perf stat -r 5 -e mem_inst_retired.all_loads,uops_issued.any` (perf 4.18) on the GCC 11.4, 12.4 and 13.4 virtual binaries ([results](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark/blob/52302039099976fab02962a4165cac32499361bb/results/perf_ports_table.md)).*

---

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}). The head-to-head comparison that started this investigation.

**Previously:** [Why std::visit May Be Slower Than a Vtable]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}). The assembly-level explanation of where the overhead comes from on GCC 11.

**Next:** [What Happens When a C++ Call Site Sees Three Types]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}). What happens when you mix multiple plugin types in the same hot loop, and which dispatch mechanism degrades most gracefully.
