---
title: "How a Slow Path I Never Called Made My Hot Path 3.5× Slower"
date: 2026-12-31
categories: [C++, Performance]
# tags: [std-variant, std-visit, llvm, clang, libcxx, libstdcxx, dispatch]
description: >-
  Changing an unused alternative made std::visit 3.5× slower with libc++. With
  the same Clang 23.1.6 compiler, libstdc++ kept the fast path inlined.
# Unlisted preview. On publication, restore tags, replace both previews' mutual
# link tags with post_url tags, and register the dated post in _data/series.yml.
layout: post
permalink: /posts/how-a-slow-path-i-never-called-made-my-hot-path-slower/
sitemap: false
noindex: true
---

I changed a loop from 23 iterations to 24 and my `std::visit` benchmark went from 0.72 to 2.54 ns per call with libc++, but stayed at 0.96 ns with libstdc++.

The benchmark never executes that loop.

```cpp
struct FastPath {
    unsigned operator()(unsigned x) const { return x + 1; }
};

struct SlowPath {
    unsigned operator()(unsigned x) const {
        for (int i = 0; i < STEPS; ++i)
            x -= x >> 4;
        return x;
    }
};

using Op = std::variant<FastPath, SlowPath>;
```

`std::visit` checks which type a variant holds and calls your function with it. libc++ (LLVM's) and libstdc++ (GCC's) are two standard libraries that implement it, and Clang can build against either.

I compiled this twice, with `-DSTEPS=23` and `-DSTEPS=24`. In both runs every `Op` held a `FastPath`. Here's the loop I timed:

```cpp
using Batch = std::array<Op, 256>;

extern "C" [[gnu::noinline]]
unsigned run(const Batch& ops, unsigned n, unsigned x) {
    for (unsigned i = 0; i < n; ++i)
        x = std::visit([x](const auto& f) { return f(x); }, ops[i & 255]);
    return x;
}
```

An array of 256 variants is a roundabout way to add one to an integer. But if I just put `Op op = FastPath{};` next to the loop and visited `op` every time, the compiler could replace the whole loop with `return x + n`.

Here `main` chooses the alternative at runtime. I kept `run` out of line and checked that both binaries load the active index on every iteration. The command-line argument was `hot` for every timed run. I used `slow` in a separate process to check the arithmetic once.

I started `x` at 1,234,567. After a million warmup visits and 100 million timed visits, both builds returned 102,234,567.

| Clang 23.1.6 on a Xeon Gold 6130 | `-O3` | `-O2` |
|---|---:|---:|
| libc++ 23.1.6, 23 steps | 0.718 | 0.718 |
| libc++ 23.1.6, 24 steps | **2.536** | **2.535** |
| libstdc++ 15.2.0, 23 steps | 0.958 | 0.958 |
| libstdc++ 15.2.0, 24 steps | 0.961 | 0.958 |

*Nanoseconds per visit, median of seven runs. Same compiler in all four rows.*

The 3.5× slowdown is within libc++, on a chain of visits where each call needs the previous result. Independent inputs may let the processor overlap more work.

## Why 23 and 24?

In [Part 8]({% link preview/clang-23-fixed-std-visit-up-to-ten-types.md %}), one large alternative stopped LLVM from inlining either of the two small ones into the caller. I picked the loop here so I could cross the same boundary by changing a single number.

With libc++, Clang 23.1.6 inlined `x + 1` in both builds. At 23 steps it ended up in my loop. At 24 it ended up in a library function that my loop called.

[libc++ 23.1.6](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/libcxx/include/variant#L513-L515) builds a table of function pointers for this visit. The first entry points to a function that always calls `FastPath::operator()`. The second points to one that always calls `SlowPath::operator()`. I'll call these functions the dispatchers.

The compiler can inline the increment into the first dispatcher without knowing which alternative `ops[i & 255]` holds. At that point `run` still calls the dispatcher through a function pointer.

LLVM's [JumpTableToSwitch](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L29-L42) pass can give the inliner another chance. It turns the indirect call into a `switch` on the active index. Case zero calls the first dispatcher directly. If that call inlines, the increment ends up right in the loop.

Before it does any of this, the pass [looks at every function in the table](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L92-L105). One function over 50 instructions in LLVM's intermediate representation (IR) is enough to rule out the switch.

I disabled JumpTableToSwitch and compiled with `-S -emit-llvm` so I could see the dispatchers separately. The fast one had four instructions: two loads to get at the captured `x`, the increment and a return. In the slow one, Clang 23.1.6 had completely unrolled the loop. Each copy of `x -= x >> 4` contributed one shift and one subtraction.

| Instructions in the slow dispatcher | 23 steps | 24 steps |
|---|---:|---:|
| Loads | 2 | 2 |
| Shifts and subtractions | 46 | 48 |
| Return | 1 | 1 |
| **Total** | **49** | **51** |

I couldn't tell from the final IR alone whether those were the sizes JumpTableToSwitch saw earlier in the optimizer. So I enabled the pass again and varied the limit one instruction at a time.

At 48, the 23-step build called through the table. At 49, the increment appeared in `run`. The 24-step build still had an indirect call at 50 and lost it at 51.

I could now swap the timings without touching the C++. In the 24-step build, [raising the limit to 51][ce-limit] with `-mllvm -jump-table-to-switch-function-size-threshold=51` brought the time down to **0.718 ns** at `-O3`. Disabling the pass with `-mllvm -enable-jump-table-to-switch=false` took the 23-step version up to **2.540 ns**.

If you try this on another compiler, check the unrolling first. Leave the loop intact and there's only one shift and one subtraction to count, however many times they execute.

### Why check the largest function?

In the [original review](https://github.com/llvm/llvm-project/pull/77709#issuecomment-1930702851), Nikita Popov pointed out that you could end up inlining several large functions into one even larger function with a switch, with little opportunity to simplify it. Alexander Shaposhnikov added the size check and [reported results from a build](https://github.com/llvm/llvm-project/pull/77709#issuecomment-1931167272) where the pass fired about 10,000 times. The largest function in the table had fewer than 25 IR instructions in 80% of those cases and fewer than 37 in 90%. LLVM 23.1.6 still has a [TODO for a better cost model](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L35-L37).

## What libstdc++ emits for the same visitor

[libstdc++ 15.2.0](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1844) already has the `switch` in `<variant>` for a single variant with up to eleven alternatives. With only two cases here, Clang 23.1.6 reduced it to a byte comparison and a branch. I got the same seven instructions on the fast path with 23 and 24 steps:

```nasm
.LBB0_2:
    movzbl  %cl, %edx              ; i & 255
    cmpb    $0, 1(%rdi,%rdx,2)     ; is the active index zero?
    jne     .LBB0_4                ; nonzero: take the slow path
    incl    %eax                   ; x + 1
    incl    %ecx                   ; ++i
    cmpl    %ecx, %esi             ; compare n with i
    jne     .LBB0_2                ; visit the next element
```

[Compare both libraries on Compiler Explorer][ce-library] (Clang 23.1.0, `-O3`, 24 steps).

I reran both libraries with JumpTableToSwitch enabled and disabled. Here's the [direct comparison]({% link assets/benchmarks/dispatch-switch/timings.csv %}) at `-O3`:

| Steps in `SlowPath` | libc++ | libc++, pass off | libstdc++ | libstdc++, pass off |
|---:|---:|---:|---:|---:|
| 23 | 0.719 | 2.538 | 0.958 | 0.958 |
| 24 | 2.542 | 2.538 | 0.962 | 0.962 |

*Median ns per visit, seven new runs per build.*

Turning the pass off made the 23-step libc++ build as slow as the 24-step one. With libstdc++, disabling the pass produced byte-for-byte identical executables at each step count. The header had already done the work.

## The extra ten instructions in libc++
{: #the-extra-ten-instructions }

With libc++ and 23 steps, `x` stays in `%edx` from one visit to the next. Execution enters the loop at `.LBB0_2`, near the bottom of this listing. Every index is zero, so the last `je` jumps straight to `incl %edx`.

```nasm
.LBB0_5:
    incl    %edx                   ; x + 1, the entire fast path
    incl    %eax                   ; ++i
    cmpl    %eax, %esi             ; compare n with i
    je      .LBB0_8                ; done: return x
.LBB0_2:
    movzbl  %al, %ecx              ; i & 255
    movl    4(%rdi,%rcx,8), %ecx   ; load ops[i & 255]'s active index
    testl   %ecx, %ecx             ; index zero means FastPath
    je      .LBB0_5                ; go straight to the increment
```

In the 24-step build, `x` arrives in `%eax`. The first instruction saves it on the stack. The dispatcher at the bottom of the listing needs two loads to get it back. Here `%r12` points to the table, `%r13` to the lambda and `%r15` to the visitor wrapper.

```nasm
.LBB0_2:
    movl    %eax, 12(%rsp)         ; save x in the lambda
    movzbl  %bpl, %ecx             ; i & 255
    movl    4(%r14,%rcx,8), %eax   ; load the variant index
    movl    $4294967295, %edx      ; valueless index (unsigned -1)
    cmpq    %rdx, %rax             ; is the variant valueless?
    je      .LBB0_5                ; if so, throw bad_variant_access
    leaq    (%r14,%rcx,8), %rsi    ; address of the current variant
    movq    %r13, 16(%rsp)         ; store the address of the lambda
    movq    %r15, %rdi             ; pass the visitor wrapper
    callq   *(%r12,%rax,8)         ; call the dispatcher for this index
    incl    %ebp                   ; ++i
    cmpl    %ebp, %ebx             ; compare n with i
    jne     .LBB0_2                ; visit the next element

    ; FastPath dispatcher
    endbr64                        ; indirect branch landing pad
    movq    (%rdi), %rax           ; load the address of the lambda
    movl    (%rax), %eax           ; read the captured x back
    incl    %eax                   ; x + 1
    retq                           ; return to the loop
```

*All listings are from local Clang 23.1.6 builds. [Compare 23 and 24 steps in Compiler Explorer][ce-steps] with Clang 23.1.0. Look for `run`.*

I counted eight instructions per visit in the first loop. In the second I got thirteen in `run` and another five in the dispatcher. I ran `perf stat` to check the counts and see how often the processor mispredicted an indirect call that went to the same address 101 million times.

| `perf stat`, `-O3` with libc++ | 23 steps | 24 steps |
|---|---:|---:|
| Instructions per visit | 8.00 | 18.00 |
| Cycles per visit | 1.50 | 5.31 |
| Branches per visit | 2.00 | 4.00 |
| Near calls retired, total | 4,203 | 101,004,207 |
| Near calls mispredicted, total | 41 | 42 |

The [libstdc++ rerun]({% link assets/benchmarks/dispatch-switch/perf.csv %}) measured **seven instructions and two cycles** per visit at both step counts. At 23 steps that was one fewer instruction than libc++ but half a cycle more. Counting instructions alone would have put the libraries in the wrong order.

The near-call counters include direct and indirect calls across the whole process, including startup and warmup. I can't tell which calls the processor mispredicted. But even if all 42 misses were in the loop, that wouldn't explain an extra 3.8 cycles on every visit.

With libc++ at 23 steps, the next increment can use the previous result directly in `%edx`. At 24, even a correctly predicted call leaves the work of passing `x` to the dispatcher. The caller writes `x` to the stack, and the dispatcher reads it back through a pointer before it can add one.

## Moving the loop

After [an earlier run-in with code alignment]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}), I rebuilt the libc++ versions with 32-byte alignment instead of 64. The 23-step loop shifted by 32 bytes, but the 24-step loop started at `0x402c00` in both binaries.

I put padding immediately before the label the loop jumps back to. That way I could move the code by four bytes at a time without running through the padding on each visit. At `-O3` the inlined loop took 0.72 ns at its original address, 0.96 ns twenty bytes further along, and 0.72 ns again just eight bytes after that.

I compared the two builds at each of the [sixteen matching offsets]({% link assets/benchmarks/dispatch-9/placements.csv %}) from 0 to 60 bytes. The 24-step build was slower at every one. The ratio ranged from 2.99× to 4.00× at `-O3` and from 3.00× to 4.00× at `-O2`.

I [moved the libstdc++ hot loop]({% link assets/benchmarks/dispatch-switch/header-placement.csv %}) through the same offsets at `-O3`. Across both step counts the medians stayed between 0.957 and 0.974 ns. At some addresses the two inlined loops were effectively tied. At no address did I see the large slowdown with the header switch.

## The function I stopped inlining

Could I get the increment back into the libc++ loop without changing an LLVM setting for the whole project? The slow dispatcher had grown to 51 instructions because the compiler had already inlined `SlowPath::operator()` into it. I kept the 24 iterations and put the GNU `noinline` attribute on that function:

```cpp
struct SlowPath {
    [[gnu::noinline]]
    unsigned operator()(unsigned x) const {
        for (int i = 0; i < 24; ++i)
            x -= x >> 4;
        return x;
    }
};
```

In the [new assembly][ce-outline] there's still a call to `SlowPath::operator()`. It's a direct call on the branch I never take. Keeping the loop out of the dispatcher made it small enough for JumpTableToSwitch, and the increment was back in the hot loop.

With libc++ I measured **0.719 ns per visit** at both optimization levels. `perf stat` was back to eight instructions per visit. In the separate `-O3` comparison, `noinline` took libc++ from 2.542 to 0.720 ns and barely moved libstdc++ (0.962 to 0.959 ns).

I haven't measured the cost of that direct call when the slow path runs. Before keeping the attribute, I'd rerun the benchmark with the mix of alternatives the application actually sees.

### How I measured it

Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, CPU 0. Clang 23.1.6 with libc++ 23.1.6 or the libstdc++ headers from GCC 15.2.0, statically linked. For the assembly I used `-std=c++17 -O3 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64` with `-stdlib=libc++` or `-stdlib=libstdc++`. I also timed `-O2`. The Compiler Explorer comparisons use Clang 23.1.0; the timings are all from 23.1.6.

The original sweep covered 88 binaries in seven shuffled rounds (616 runs). I used seven more rounds for the library comparison and the libstdc++ placement sweep. Every result matched the expected checksum. I collected `perf stat` separately at `-O3` with 64-byte alignment, seven runs with six user-space events and no multiplexing. Per-visit counts divide the medians by 101 million, including warmup.

[Benchmark source]({% link assets/benchmarks/dispatch-9/visit.cpp %}) (`hot` for timing, `-DOUTLINE` to keep the slow path out of line), [timings]({% link assets/benchmarks/dispatch-9/timings.csv %}), [counter readings]({% link assets/benchmarks/dispatch-9/perf.csv %}) and the [series companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark).

---

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [Clang 23 Fixed std::visit, Up to Ten Types]({% link preview/clang-23-fixed-std-visit-up-to-ten-types.md %})

**Next:** The concurrency series starts with [What Does a Lock Actually Cost? Concurrent Counters in C++]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}).

[ce-steps]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLM7ORzECkTCZSpGhZZSZPwENjl6GzTTfqC2uE5t9z2oDNZp7yFsVc3HW6um6nuo6JY-ek0S7J58dElkk-TBMl9DqINSd5UgwGSZo4E2wRxQ8f6MULXQplNBPXO7Zyy9rnVAhN-AYdHJcklGerhZd7pmIDc0x-w7QxnpQxu58W-gepCxVKpkdhrThMr5FiY40230POl1L799g7NSv1-jtsL6wUzdGIVrrkil5en7-8QMRaIpFGpNE9ENalrKIqLIXC06_C-S_Cb-i40IQnaCfXGika5C68sb1-r8XqPhWopacjWfbBaqppQMMxvS302_jK6osy3y5WEVMMafbn6--_fX4-eZnP1zrkuTZSKwS4XHaR_YsgTsrxAW9_8I6F51IdEFsZCkZsqwNFHp2sPYPFTUrWBLjRaxKeeM_2QM7z7razVBlLPTBBkib0cYzX46l8YxoMZL9TjE9N2QR_0yndj7udS2nOUFub4KLj2Q6GwWyen4l7vFCQtmWbji_aPwtfbC4Hmk56nO1SGj18mjY2kfizgMZeOunhWZSOBNmgPfo2c6y4QE3Ii_UtfTaEcmYnVezDfkra0N4odLLixppDtRk2dBm3CrPdYcfSCr4l3lI3jR6b_JZesYJyUJ4qZniOW5prj9uiFIqKJa4JLZKnRfKe845mxNs7cdrkewPeXdpt66s12D_z3jDV4ld06X9SVbcVj6n35vXy7E0Eb26o6nf9XPXqPto5jRHMJd2g0g_L_pnJK2JBKubGpTzddEmKOFxGd8OP2DY7fxo9SQb3E8ya4Y-Uze4o2wpbbCbu60GJr5yJff0wHFFWFVW2s8aDM5yDLBSSy6qgG8BNPt23YGTgBMC0kqsJfnBA2S9Nt05GdwigknFOIYBjspJa2EOS47jj9CzOVn_BVwsinTjsZlpBERcZUMlb5KO4laWN0e3ZXRCuuQieWyO4O6xaSYkVq1YXMVq4fTJlp4-Btm2Fkldh_YTmcWforTkU67t8S_9rJb7_35U4fv4GqzZtdg==
[ce-limit]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLO7ORYCBSJhMpUrSsMpMn4KGxy7h3m26rL6wJmn_PaQOGzTzlLYq5uOt0dd1OdR0Sx85Jo10yXhwSWSTjYZoooTdBbDgZJ_lgkKSJM8HmUXz3jp690IVQRjNxU7OVW9Z-TLnQhG_QwXFBQnm2Wni5Y8ormGPyFVNlPClj6p-W-gepcxUKpgdhrdjPrpG8skab7yHnC6n9W-yNmpV68x22E1aK9mhES11wSc8vT5-fIWItkUgr0ugOCOtCllEVlkLu6Vfh_GfhKzosNeEJ2smNRooGuQtvbK_f67CmTzlq6elAln2wmhoa0HBCr0v9Ormy-qzMt7NVxBRDmv_58vtvn56OXhaLjQ7jsTZSKwS4Wl0i-xdBHJXjA97-4JqF50LtEVsRckZs6z1FHp1sPIPFKiVrAtzoDQlPvGO7J-e5vr1YKo2lHpggSVN6P8Hr4Vi-CQ0Gsn9RjE9D2RR_sxndTS4759KcoK42wUXH8xqGwex4fCLu4UxB2pVtNjlr_yx8Xp0PtJ30MK9TGt1_nLU2kfiTgMZOOunhWRSOBNmgPfo2c6w4R03Ii80tfTKEcmZHVezDfkra0M4odLLi1ppDtRk2dBG3crOtsWNpDd8Sb6nbRo9NfksvWEE5KE8lMzzHLc2Nx21RCkXFEteElsnjMnnL-YVmxNs7ctrmewPeXXrZ1ldrsH_ivWWqw6_o0v-kqukqHlPvLZrVyZsI3txQ2b_0c9lr-mjnNEawkHSDSt-v-icmr4gFqZgb5_JcpkuSx-Ey-jB8j21T--PoSTK4n2LWDH-kbP6Bsq2weTV1X_dKfOVM7Jr74YiyMi-z2hoPznAOslBILiuDbgE3_XjXgZGBIwDTSq6n-MEBZb-03Tod3SGAUsY5hQAOyVpqYffJGMcdpydxvv4CXx2IdOKwm2sFRVxkQAVvkY_iTpY2Rrdjd0a44Tx47ozg7rDqJCXWrDpdxGjh9tEUF30MtG0nFLwOm0c0jztBr-2hWN_Va_qfKzG8KLXbUvYlbOvMi7XizJvMfZPo4s5o5uRfwCtclcqoYno__N9REz9_A4dSghE=
[ce-library]: https://godbolt.org/clientstate/eNrdVV2P2jgU_StXqTQCkcBAZ1opDKy006lUaVWqndkn4MEkN-CtsZHt0CA0_32PAyS087Rvqw1fvsfX9-tcX46RY-ek0S5K58dI5lE6jCMl9LoUa47SKOv1ojhyprRZEAcDevZC50IZzcTVjq3csvYpZUIT3qUuHecklGerhZd7pmwDc0x-w7QxnpQxu98W-p3UmSpzpgdhrThMr5FsY402P0PO51L7t9gbNSv1-idsL6wU9dGAFjrngp5fnr49Q8RaIpFapNEdENa5LIIqLJWZp8_C-W_Cb-i40ISn1E6uNVI0yF14YzvdToNVXcpQS09HsuxLq6miHg3H9LrQr-Mrq8_K_LhYRUwhpNlfL398-fp08jKfr3WZptpIrRDgctlG9i-COCmHB7z9yTsWnnN1QGx5mTFiWx0o8Ohk5RksbmKypoQbvSbhifdsD-Q87_qtpcJY6oAJkjSh2zF-Hk7lG1OvJ7utYngqSib4mk7pbtzuXEpzhpralC44nu1gGMym6Zm4hwsFcVO26fii_bvw2eZyoO6kh9kuptH9h2ltE4k_CWjspZMenkXuSJAttUffJo4VZ6gJebHu01dDKGdyUsU-7MekDe2NQicrrq05VJthQ-dhKzPbHXYsreBb4lfqutFDk_fpBSsol8pTwQzPYUtz5XFblEJRscQ1oUX0uIject7SjHg7J07rfG_Au4vbbX21Bvtn3mumGvyKLv0rVVVT8ZB6Z14tz95E6c0NFd22n4tO1UU7xyGCuaQbVPp-2T0zeUUsSMXcuJSnnS5RFobL6P3wFttm50-jJ0rgfoJZM_xIyew9JVths83EfT8o8Z0Tsa_uhyNKiqxIdtZ4cIZzkIVCcklR6hpwkw93DRgYOAEwreRqgg8cUPKp7tbJ6A4BFDLMKQRwjFZSC3uIUhx3HJ_F2epv-GpApBOG3UwrKOIiA8p5i3wUN7K0Ibo9uwvCFWel58YI7g6rRlJixarRRYwWbh9N3upjoG0bIedVuX5E87gz9FofCvVdvsb_gRJjVVc5WWdZ4o1RmP5STwaIY3DphgT_Gwq3yA6C0vC-P-rf_p95Ca9_AFNDf-s=
[ce-outline]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLO7MrmYFImUykSNGyykyegIfGLkNnm27UF9YIzb_ntAGb3XnKWxRzcdfp6rqd6jomjp2TRrsknx8TWSb5ME2U0Osg1pzkSTEYJGniTLBFFN-9o2cvdCmU0Uxc79jKLWufUyE04Rt0cFySUJ6tFl7umYoNzDH5DdPGeFLG7H5e6J-kLlQomR6EteIwvUaKjTXafA85X0rt32Jv1KzU6--wvbBSNEcjWumSK3p-efryDBFriUQakUZ3QFiXsoqqsBQKT78J578Iv6HjQhOeoJ1ca6RokLvwxvb6vRar-1Sglp6OZNkHq6mmAQ3H9LrQr-Mrq8_KfLtYRUwxpNlfL3_8_vnp5GU-X-uQ59pIrRDgctlF9i-COCnHB7z9yTsWnkt1QGxlKBixrQ4UeXSy9gwWNylZE-BGr0l44j3bAznPu9vOUmUs9cAESZrQ-zFeD6fyjWkwkP1OMT41ZRP8Tad0N-52LqU5Q21tgouOZzsYBrN5fibu4UJB2pZtOr5o_yJ8sbkcaDrpYbZLaXT_cdrYROJPAhp76aSHZ1E6EmSD9ujbzLHiAjUhL9a39NkQypmdVLEP-ylpQ3uj0MmKG2sO1WbY0GXcKsx2hx1LK_iWeEvdNHps8lt6wQrKQXmqmOE5bmmuPW6LUigqlrgmtEgeF8lbzjuaEW_vxGmT7w14d2m3ra_WYP_Me8NUi1_RpX-kqm4rHlPvzevl2ZsI3txQ1e_6uerVfbRzGiOYS7pBpe-X_TOTV8SCVMyNS3m66ZIUcbiMPgzfY9vs_Gn0JBncTzBrhp8om32gbCtssZm4rwclvnIm9vX9cERZVVTZzhoPznAOslBILquCbgA3-XjXgpGBEwDTSq4m-MEBZb823ToZ3SGASsY5hQCOyUpqYQ9JjuOO07M4W_0NXy2IdOKwm2kFRVxkQCVvkY_iVpY2Rrdnd0G45iJ4bo3g7rBqJSVWrFpdxGjh9tGUnT4G2rYVSl6F9SOax52h1-ZQrO_yNf3PlRjL81j73xU7fv4BTM5wKA==
