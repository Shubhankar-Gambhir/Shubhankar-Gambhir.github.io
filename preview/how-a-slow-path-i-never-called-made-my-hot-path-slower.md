---
title: "How a Slow Path I Never Called Made My Hot Path 3.5× Slower"
date: 2026-12-31
categories: [C++, Performance]
# tags: [std-variant, std-visit, llvm, clang, libcxx, libstdcxx, dispatch]
description: >-
  I changed a loop in one alternative of a std::variant. Visiting the other one
  went from 0.72 to 2.54 ns on Clang 23.1.6 with libc++. The slow path never ran.
# Unlisted preview. On publication, restore tags, replace both previews' mutual
# link tags with post_url tags, and register the dated post in _data/series.yml.
layout: post
permalink: /posts/how-a-slow-path-i-never-called-made-my-hot-path-slower/
sitemap: false
noindex: true
---

I changed a loop from 23 iterations to 24 and my benchmark went from 0.72 ns per call to 2.54 ns.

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

I compiled the same file twice, once with `-DSTEPS=23` and once with `-DSTEPS=24`. Here's the loop I actually timed:

```cpp
using Batch = std::array<Op, 256>;

extern "C" [[gnu::noinline]]
unsigned run(const Batch& ops, unsigned n, unsigned x) {
    for (unsigned i = 0; i < n; ++i)
        x = std::visit([x](const auto& f) { return f(x); }, ops[i & 255]);
    return x;
}
```

The program takes a command-line argument. With `hot`, all 256 entries hold `FastPath`. I used `slow` in a separate process to check the arithmetic once.

If I'd put `Op op = FastPath{};` next to the loop and visited `op` every time, the compiler could have replaced the loop with `return x + n`. Instead, I filled the array in `main` and passed it to a `noinline` function. Both binaries load the variant index on every iteration.

Starting at 1,234,567, a million warmup visits and 100 million timed visits should leave me with 102,234,567. Both binaries did.

| Clang 23.1.6 on a Xeon Gold 6130 | `-O3` | `-O2` |
|---|---:|---:|
| libc++ 23.1.6, 23 steps | 0.718 | 0.718 |
| libc++ 23.1.6, 24 steps | **2.536** | **2.535** |
| libstdc++ 15.2.0, 23 steps | 0.958 | 0.958 |
| libstdc++ 15.2.0, 24 steps | 0.961 | 0.958 |

*Nanoseconds per visit, median of seven runs. Same compiler in all four rows.*

Each visit consumes the previous visit's result. I'm measuring a chain of dependent operations here. If you visit independent objects, the processor may be able to overlap more of the work.

## Why 23 and 24?

In [Part 8]({% link preview/clang-23-fixed-std-visit-up-to-ten-types.md %}) I had a variant with three alternatives. One did enough work to stop LLVM from inlining the other two at the call site. I wanted a smaller example where I could cross the same limit by changing a single number.

For this visit, [libc++ 23.1.6](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/libcxx/include/variant#L513-L515) builds a table of two function pointers. The variant's index tells it which function to call. Each function knows the type of its alternative, so the compiler can inline `FastPath::operator()` into the first function and `SlowPath::operator()` into the second. I'll call those two functions the dispatchers.

There's still an indirect call from `run` to a dispatcher. LLVM's [JumpTableToSwitch](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L29-L42) pass can turn that call into a `switch` with a direct call in each case. That gives the compiler a chance to inline the dispatchers into `run`.

The pass [checks the size of each dispatcher](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L92-L105) when it runs. If any one of them exceeds 50 instructions in LLVM's intermediate representation (IR), it skips the whole table.

During the [original review](https://github.com/llvm/llvm-project/pull/77709#issuecomment-1930702851), Nikita Popov asked whether inlining several large functions into a switch could leave you worse off. Alexander Shaposhnikov added the size check and [shared measurements from a build](https://github.com/llvm/llvm-project/pull/77709#issuecomment-1931167272) where the pass fired about 10,000 times. In 80% of those cases the largest function in the table had fewer than 25 IR instructions. In 90% it had fewer than 37. The [TODO for a better cost model](https://github.com/llvm/llvm-project/blob/llvmorg-23.1.6/llvm/lib/Transforms/Scalar/JumpTableToSwitch.cpp#L35-L37) is still there in LLVM 23.1.6.

I disabled JumpTableToSwitch and compiled with `-S -emit-llvm` so I could see both dispatchers in the final IR. Clang 23.1.6 had inlined `operator()` into each dispatcher and completely unrolled the slow loop. Each `x -= x >> 4` gave me one shift and one subtraction. The slow dispatcher also had two loads to get at the captured `x` and a return.

| Instructions in the slow dispatcher | 23 steps | 24 steps |
|---|---:|---:|
| Loads | 2 | 2 |
| Shifts and subtractions | 46 | 48 |
| Return | 1 | 1 |
| **Total** | **49** | **51** |

The fast dispatcher was four instructions in both builds. But the final IR doesn't tell me exactly what JumpTableToSwitch saw earlier in the optimizer. To check, I turned the pass back on and varied its function-size limit one instruction at a time.

At a limit of 48, the 23-step version still called through the table. At 49, it inlined. The 24-step version kept the indirect call at the default of 50 and inlined at 51. Both cutoffs matched the counts above. If you try this on another compiler, check whether it unrolled the loop. A shift inside a loop counts once, however often it executes.

With 24 steps, [raising the limit to 51][ce-limit] (`-mllvm -jump-table-to-switch-function-size-threshold=51`) brought the time back to **0.718 ns** at `-O3`. I also tried disabling the pass entirely with `-mllvm -enable-jump-table-to-switch=false`. Even the 23-step version then took **2.540 ns**.

[libstdc++ 15.2.0](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-15.2.0#l1844) already has a `switch` in the header for a single variant with up to eleven alternatives. In the [same 24-step example with both libraries][ce-library], only the libc++ version needs LLVM to reconstruct the switch.

## The extra ten instructions

With 23 steps, these are all eight instructions on the hot path of `run` at `-O3`. The first time through, execution jumps straight to `.LBB0_2`.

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

With 24 steps, Clang 23.1.6 spills `x` to the stack before calling through the table. The loop starts with `%r12` pointing to the table, `%r13` to the lambda and `%r15` to the visitor wrapper.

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

*Both listings are from my local Clang 23.1.6 build. [Compare 23 and 24 steps in Compiler Explorer][ce-steps] with Clang 23.1.0. Look for `run`.*

I counted thirteen instructions in the loop and five in the dispatcher. I ran `perf stat` to check that count and see how often the processor mispredicted a call that always went to the same address.

| `perf stat`, `-O3` with libc++ | 23 steps | 24 steps |
|---|---:|---:|
| Instructions per visit | 8.00 | 18.00 |
| Cycles per visit | 1.50 | 5.31 |
| Branches per visit | 2.00 | 4.00 |
| Near calls retired, total | 4,203 | 101,004,207 |
| Near calls mispredicted, total | 41 | 42 |

The counters include startup and warmup. The last two rows count both direct and indirect calls across the whole process, so I can't tell you which calls the processor got wrong. But 42 mispredicted calls in the entire run can't explain another 3.8 cycles on every visit. Even when the processor predicts the target correctly, the dispatcher still has to read `x` back before it can increment it.

## Moving the loop

I'd been [caught out by code alignment before]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}). I tried 32-byte alignment instead of 64 and checked the addresses. The 23-step loop moved by 32 bytes. The 24-step loop stayed at `0x402c00` in both binaries.

So I put padding immediately before the label the loop jumps back to. That let me move the loop in four-byte steps without executing the padding on each visit. At `-O3`, shifting the inlined loop by 20 bytes took it from 0.72 to 0.96 ns. Eight bytes further along it was back to 0.72 ns.

Comparing the two versions at each of the [sixteen matching offsets]({% link assets/benchmarks/dispatch-9/placements.csv %}), I got slowdowns from 2.99× to 4.00× at `-O3` and 3.00× to 4.00× at `-O2`.

## The function I stopped inlining

I wouldn't change an LLVM flag for a whole project to fix one call site. Instead I kept all 24 iterations and used Clang's support for the GNU `noinline` attribute on `SlowPath::operator()` alone:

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

In the [build with `noinline`][ce-outline], the slow dispatcher contained a call to `SlowPath::operator()` instead of all 24 steps. That made it small enough for LLVM to turn the table into a switch. In the assembly I could see a direct call on the slow branch and the increment back in the hot loop.

I got **0.719 ns per visit** at both optimization levels. `perf stat` was back to eight instructions per visit.

If your application takes the slow path, `noinline` leaves a function call there that the compiler might otherwise have eliminated. I haven't measured that cost. I'd try the application's actual mix of alternatives before keeping the attribute.

### How I measured it

Intel Xeon Gold 6130 @ 2.10 GHz, Linux 4.18, CPU 0. Clang 23.1.6 with libc++ 23.1.6 or the libstdc++ headers from GCC 15.2.0, statically linked. I used `-std=c++17 -O3 -stdlib=libc++ -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64` for the assembly above. I also tested `-O2` and `-stdlib=libstdc++`. The Compiler Explorer comparisons use Clang 23.1.0; the timings are all from 23.1.6.

I shuffled the order of the 88 binaries in each of seven rounds. All 616 timed runs returned the expected result. I ran `perf stat` separately for seven rounds at `-O3` with 64-byte alignment. The six user-space events ran together without multiplexing. I divided the median counts by 101 million visits for the per-visit rows.

[Benchmark source]({% link assets/benchmarks/dispatch-9/visit.cpp %}) (`hot` for timing, `-DOUTLINE` to keep the slow path out of line), [timings]({% link assets/benchmarks/dispatch-9/timings.csv %}), [counter readings]({% link assets/benchmarks/dispatch-9/perf.csv %}) and the [series companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark).

{% include newsletter.html %}

---

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %})

**Previously:** [Clang 23 Fixed std::visit, Up to Ten Types]({% link preview/clang-23-fixed-std-visit-up-to-ten-types.md %})

**Next:** The concurrency series starts with [What Does a Lock Actually Cost? Concurrent Counters in C++]({% post_url 2026-06-24-what-does-a-lock-actually-cost-concurrent-counter-benchmarks %}).

[ce-steps]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLM7ORzECkTCZSpGhZZSZPwENjl6GzTTfqC2uE5t9z2oDNZp7yFsVc3HW6um6nuo6JY-ek0S7J58dElkk-TBMl9DqINSd5UgwGSZo4E2wRxQ8f6MULXQplNBPXO7Zyy9rnVAhN-AYdHJcklGerhZd7pmIDc0x-w7QxnpQxu58W-gepCxVKpkdhrThMr5FiY40230POl1L799g7NSv1-jtsL6wUzdGIVrrkil5en7-8QMRaIpFGpNE9ENalrKIqLIXC06_C-S_Cb-i40IQnaCfXGika5C68sb1-r8XqPhWopacjWfbBaqppQMMxvS302_jK6osy3y5WEVMMafbn6--_fX4-eZnP1zrkuTZSKwS4XHaR_YsgTsrxAW9_8I6F51IdEFsZCkZsqwNFHp2sPYPFTUrWBLjRaxKeeM_2QM7z7razVBlLPTBBkib0cYzX46l8YxoMZL9TjE9N2QR_0yndj7udS2nOUFub4KLj2Q6GwWyen4l7vFCQtmWbji_aPwtfbC4Hmk56nO1SGj18mjY2kfizgMZeOunhWZSOBNmgPfo2c6y4QE3Ii_UtfTaEcmYnVezDfkra0N4odLLixppDtRk2dBm3CrPdYcfSCr4l3lI3jR6b_JZesYJyUJ4qZniOW5prj9uiFIqKJa4JLZKnRfKe845mxNs7cdrkewPeXdpt66s12D_z3jDV4ld06X9SVbcVj6n35vXy7E0Eb26o6nf9XPXqPto5jRHMJd2g0g_L_pnJK2JBKubGpTzddEmKOFxGd8OP2DY7fxo9SQb3E8ya4Y-Uze4o2wpbbCbu60GJr5yJff0wHFFWFVW2s8aDM5yDLBSSy6qgG8BNPt23YGTgBMC0kqsJfnBA2S9Nt05GdwigknFOIYBjspJa2EOS47jj9CzOVn_BVwsinTjsZlpBERcZUMlb5KO4laWN0e3ZXRCuuQieWyO4O6xaSYkVq1YXMVq4fTJlp4-Btm2Fkldh_YTmcWforTkU67t8S_9rJb7_35U4fv4GqzZtdg==
[ce-limit]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLO7ORYCBSJhMpUrSsMpMn4KGxy7h3m26rL6wJmn_PaQOGzTzlLYq5uOt0dd1OdR0Sx85Jo10yXhwSWSTjYZoooTdBbDgZJ_lgkKSJM8HmUXz3jp690IVQRjNxU7OVW9Z-TLnQhG_QwXFBQnm2Wni5Y8ormGPyFVNlPClj6p-W-gepcxUKpgdhrdjPrpG8skab7yHnC6n9W-yNmpV68x22E1aK9mhES11wSc8vT5-fIWItkUgr0ugOCOtCllEVlkLu6Vfh_GfhKzosNeEJ2smNRooGuQtvbK_f67CmTzlq6elAln2wmhoa0HBCr0v9Ormy-qzMt7NVxBRDmv_58vtvn56OXhaLjQ7jsTZSKwS4Wl0i-xdBHJXjA97-4JqF50LtEVsRckZs6z1FHp1sPIPFKiVrAtzoDQlPvGO7J-e5vr1YKo2lHpggSVN6P8Hr4Vi-CQ0Gsn9RjE9D2RR_sxndTS4759KcoK42wUXH8xqGwex4fCLu4UxB2pVtNjlr_yx8Xp0PtJ30MK9TGt1_nLU2kfiTgMZOOunhWRSOBNmgPfo2c6w4R03Ii80tfTKEcmZHVezDfkra0M4odLLi1ppDtRk2dBG3crOtsWNpDd8Sb6nbRo9NfksvWEE5KE8lMzzHLc2Nx21RCkXFEteElsnjMnnL-YVmxNs7ctrmewPeXXrZ1ldrsH_ivWWqw6_o0v-kqukqHlPvLZrVyZsI3txQ2b_0c9lr-mjnNEawkHSDSt-v-icmr4gFqZgb5_JcpkuSx-Ey-jB8j21T--PoSTK4n2LWDH-kbP6Bsq2weTV1X_dKfOVM7Jr74YiyMi-z2hoPznAOslBILiuDbgE3_XjXgZGBIwDTSq6n-MEBZb-03Tod3SGAUsY5hQAOyVpqYffJGMcdpydxvv4CXx2IdOKwm2sFRVxkQAVvkY_iTpY2Rrdjd0a44Tx47ozg7rDqJCXWrDpdxGjh9tEUF30MtG0nFLwOm0c0jztBr-2hWN_Va_qfKzG8KLXbUvYlbOvMi7XizJvMfZPo4s5o5uRfwCtclcqoYno__N9REz9_A4dSghE=
[ce-library]: https://godbolt.org/clientstate/eNrdVV2P2jgU_StXqTQCkcBAZ1opDKy006lUaVWqndkn4MEkN-CtsZHt0CA0_32PAyS087Rvqw1fvsfX9-tcX46RY-ek0S5K58dI5lE6jCMl9LoUa47SKOv1ojhyprRZEAcDevZC50IZzcTVjq3csvYpZUIT3qUuHecklGerhZd7pmwDc0x-w7QxnpQxu98W-p3UmSpzpgdhrThMr5FsY402P0PO51L7t9gbNSv1-idsL6wU9dGAFjrngp5fnr49Q8RaIpFapNEdENa5LIIqLJWZp8_C-W_Cb-i40ISn1E6uNVI0yF14YzvdToNVXcpQS09HsuxLq6miHg3H9LrQr-Mrq8_K_LhYRUwhpNlfL398-fp08jKfr3WZptpIrRDgctlG9i-COCmHB7z9yTsWnnN1QGx5mTFiWx0o8Ohk5RksbmKypoQbvSbhifdsD-Q87_qtpcJY6oAJkjSh2zF-Hk7lG1OvJ7utYngqSib4mk7pbtzuXEpzhpralC44nu1gGMym6Zm4hwsFcVO26fii_bvw2eZyoO6kh9kuptH9h2ltE4k_CWjspZMenkXuSJAttUffJo4VZ6gJebHu01dDKGdyUsU-7MekDe2NQicrrq05VJthQ-dhKzPbHXYsreBb4lfqutFDk_fpBSsol8pTwQzPYUtz5XFblEJRscQ1oUX0uIject7SjHg7J07rfG_Au4vbbX21Bvtn3mumGvyKLv0rVVVT8ZB6Z14tz95E6c0NFd22n4tO1UU7xyGCuaQbVPp-2T0zeUUsSMXcuJSnnS5RFobL6P3wFttm50-jJ0rgfoJZM_xIyew9JVths83EfT8o8Z0Tsa_uhyNKiqxIdtZ4cIZzkIVCcklR6hpwkw93DRgYOAEwreRqgg8cUPKp7tbJ6A4BFDLMKQRwjFZSC3uIUhx3HJ_F2epv-GpApBOG3UwrKOIiA8p5i3wUN7K0Ibo9uwvCFWel58YI7g6rRlJixarRRYwWbh9N3upjoG0bIedVuX5E87gz9FofCvVdvsb_gRJjVVc5WWdZ4o1RmP5STwaIY3DphgT_Gwq3yA6C0vC-P-rf_p95Ca9_AFNDf-s=
[ce-outline]: https://godbolt.org/clientstate/eNrdVNuO4kYQ_ZWSI41A2LMLO7MrmYFImUykSNGyykyegIfGLkNnm27UF9YIzb_ntAGb3XnKWxRzcdfp6rqd6jomjp2TRrsknx8TWSb5ME2U0Osg1pzkSTEYJGniTLBFFN-9o2cvdCmU0Uxc79jKLWufUyE04Rt0cFySUJ6tFl7umYoNzDH5DdPGeFLG7H5e6J-kLlQomR6EteIwvUaKjTXafA85X0rt32Jv1KzU6--wvbBSNEcjWumSK3p-efryDBFriUQakUZ3QFiXsoqqsBQKT78J578Iv6HjQhOeoJ1ca6RokLvwxvb6vRar-1Sglp6OZNkHq6mmAQ3H9LrQr-Mrq8_KfLtYRUwxpNlfL3_8_vnp5GU-X-uQ59pIrRDgctlF9i-COCnHB7z9yTsWnkt1QGxlKBixrQ4UeXSy9gwWNylZE-BGr0l44j3bAznPu9vOUmUs9cAESZrQ-zFeD6fyjWkwkP1OMT41ZRP8Tad0N-52LqU5Q21tgouOZzsYBrN5fibu4UJB2pZtOr5o_yJ8sbkcaDrpYbZLaXT_cdrYROJPAhp76aSHZ1E6EmSD9ujbzLHiAjUhL9a39NkQypmdVLEP-ylpQ3uj0MmKG2sO1WbY0GXcKsx2hx1LK_iWeEvdNHps8lt6wQrKQXmqmOE5bmmuPW6LUigqlrgmtEgeF8lbzjuaEW_vxGmT7w14d2m3ra_WYP_Me8NUi1_RpX-kqm4rHlPvzevl2ZsI3txQ1e_6uerVfbRzGiOYS7pBpe-X_TOTV8SCVMyNS3m66ZIUcbiMPgzfY9vs_Gn0JBncTzBrhp8om32gbCtssZm4rwclvnIm9vX9cERZVVTZzhoPznAOslBILquCbgA3-XjXgpGBEwDTSq4m-MEBZb823ToZ3SGASsY5hQCOyUpqYQ9JjuOO07M4W_0NXy2IdOKwm2kFRVxkQCVvkY_iVpY2Rrdnd0G45iJ4bo3g7rBqJSVWrFpdxGjh9tGUnT4G2rYVSl6F9SOax52h1-ZQrO_yNf3PlRjL81j73xU7fv4BTM5wKA==
