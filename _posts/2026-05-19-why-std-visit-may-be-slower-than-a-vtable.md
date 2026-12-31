---
title: "Why std::visit May Be Slower Than a Vtable"
date: 2026-05-19
categories: [C++, Performance]
tags: [dispatch, variant, virtual, assembly, stdlib, libstdc++, libc++, benchmarks]
description: >-
  std::variant needs no vtable, so why does std::visit lose to virtual dispatch on GCC 11?
  The answer is in the assembly and the stdlib source.
redirect_from:
  - /posts/why-std-visit-is-slower-than-a-vtable/
image:
  path: /assets/img/og/why-std-visit-may-be-slower-than-a-vtable.png
  alt: "Why std::visit May Be Slower Than a Vtable"
  hero: false
---

I expected `std::variant` to beat a virtual call. It has no vtable, it can live on the stack, and the compiler can see every type it might hold. On GCC 11 it was the slowest of the [four approaches I tried]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}). `std::visit`, which runs code for whichever type the variant holds, took 3.59 ns per call. A virtual call took 2.40 ns, so the variant was about 50% slower.

*Update (November 2026): this post originally compared 3.72 ns for variant with 2.87 for virtual. That virtual number predates the alignment flags and sits one code-placement step too high ([Part 6]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %})). Variant barely moves once the code is aligned, so the lambda-capture explanation stands; virtual's 100M extra cycles over the function pointer in the perf table are [Part 7]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %})'s one-cycle-per-call penalty.*

The overhead turns out to live in `std::visit`, which pays on every call for features you probably don't need on a hot path.

## The Virtual Call
{: #virtual-dispatch-the-known-quantity }

My benchmark calls `store()` on one of three small types, `EpsilonBS`, `SerialBS` and `G1BS`. They're modelled on the bookkeeping a garbage collector does when a program writes to memory.

Here's the hot loop for a virtual call ([bench_virtual.cpp](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark), Ubuntu's GCC 11.4, `-O2 -march=skylake-avx512`):

```nasm
.L36:
    movq  8(%rsp), %rdi          ; load BarrierSet* from stack
    movq  %rbx, %rax             ; i
    andl  $63, %eax              ; i % 64: a loop counter is never negative
    leaq  0(%rbp,%rax,4), %rsi   ; addr = &heap[i % 64]
    movq  (%rdi), %rax           ; LOAD 1: vptr from object
    movl  %ebx, %edx             ; value argument
    call  *16(%rax)              ; LOAD 2: vtable[2] -> indirect call
    incq  %rbx
    cmpq  $100000000, %rbx
    jne   .L36
```
[See it on Compiler Explorer ->](https://godbolt.org/z/xoGMrxd15)

Two dependent memory loads, then a call. The second load (`call *16(%rax)`) cannot start until the first (`movq (%rdi), %rax`) completes, because the vtable address depends on the vptr.

The vptr doesn't change between calls, so the branch predictor learns the target and gets it right on every later iteration. For a monomorphic call site (one concrete type at runtime), virtual dispatch is essentially free after warmup. Every benchmark in this post is monomorphic; [Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}) mixes plugin types per call, and there the branch predictor becomes the dominant cost.

## What std::visit Generates

Now here's the hot loop for `std::visit` on the same benchmark ([bench_variant.cpp](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark), same compiler, same flags):

```nasm
.L31:
    movq  %rbp, 16(%rsp)         ; STORE 1: spill heap pointer to lambda capture
    movq  %r13, 24(%rsp)         ; STORE 2: spill loop counter to lambda capture
    movzbl 7(%rsp), %eax         ; load variant discriminant (which type?)
    movq  %r12, %rsi             ; pass variant address
    movq  %rbx, %rdi             ; pass lambda capture address
    call  *(%r14,%rax,8)         ; indexed indirect call into _S_vtable
    movq  8(%rsp), %rax
    incq  %rax
    movq  %rax, 8(%rsp)
    cmpq  $99999999, %rax
    jle   .L31
```
[See it on Compiler Explorer ->](https://godbolt.org/z/cq794zaT1)

Before the call itself:

1. **Two stack stores** (`movq %rbp, 16(%rsp)` and `movq %r13, 24(%rsp)`) build the lambda capture struct. The visitor lambda `[&](auto& b) { b.store(...); }` captures local variables by reference, and `std::visit` passes the visitor as an argument to a generated function. Those captured references need to live at an address the callee can read.

2. **A discriminant load** (`movzbl 7(%rsp), %eax`) reads the variant's index byte, a one-byte tag that identifies which alternative is currently stored.

3. **An indexed indirect call** (`call *(%r14,%rax,8)`) uses the discriminant to index into a function pointer table at `%r14`. This is `_S_vtable`, a compile-time generated array of function pointers, one per alternative.

![Two call paths compiled by GCC 11.4. Virtual dispatch reloads the object pointer and computes the address in the loop, loads the vptr, calls through vtable slot 2, and the callee receives its arguments in registers and runs 5 instructions. std::visit first stores two locals into a lambda capture struct on the stack, loads the variant index byte, calls through the library's function pointer table, and the callee reads both captures back from the stack and redoes the address math as a signed modulo, 15 instructions in all.](/assets/img/visit-vs-vtable-light.svg){: .light w="720" h="400" }
![Two call paths compiled by GCC 11.4. Virtual dispatch reloads the object pointer and computes the address in the loop, loads the vptr, calls through vtable slot 2, and the callee receives its arguments in registers and runs 5 instructions. std::visit first stores two locals into a lambda capture struct on the stack, loads the variant index byte, calls through the library's function pointer table, and the callee reads both captures back from the stack and redoes the address math as a signed modulo, 15 instructions in all.](/assets/img/visit-vs-vtable-dark.svg){: .dark w="720" h="400" }

## Inside the Stdlib: How std::visit Dispatches

The assembly above is a consequence of specific implementation choices in libstdc++. If you're mainly interested in the performance implications, you can [skip ahead to the valueless_by_exception section](#the-valueless_by_exception-tax).

### libstdc++ (GCC 11.4): The Vtable Builder

The dispatch path in [libstdc++ 11.4's `<variant>` header](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-11.4.0) starts at `std::visit` (line 1734) and flows through three layers:

**Layer 1: `std::visit`** checks for valueless state, then delegates to `__do_visit`:

```cpp
// libstdc++ 11.4, <variant> line 1734
template<typename _Visitor, typename... _Variants>
  visit(_Visitor&& __visitor, _Variants&&... __variants)
  {
    // valueless check -- more on this later
    if ((__variant::__as(__variants).valueless_by_exception() || ...))
      __throw_bad_variant_access("std::visit: variant is valueless");

    return std::__do_visit<_Tag>(
      std::forward<_Visitor>(__visitor),
      __variant::__as(std::forward<_Variants>(__variants))...);
  }
```

**Layer 2: `__do_visit`** looks up the function pointer from a compile-time generated table:

```cpp
// libstdc++ 11.4, <variant> line 1721
template<typename _Result_type, typename _Visitor, typename... _Variants>
  __do_visit(_Visitor&& __visitor, _Variants&&... __variants)
  {
    constexpr auto& __vtable = __gen_vtable<
      _Result_type, _Visitor&&, _Variants&&...>::_S_vtable;

    auto __func_ptr = __vtable._M_access(__variants.index()...);
    return (*__func_ptr)(std::forward<_Visitor>(__visitor),
                         std::forward<_Variants>(__variants)...);
  }
```

**Layer 3: `__gen_vtable`** is where the work happens. It builds a compile-time `_Multi_array`, an N-dimensional array of function pointers with one dimension per variant argument. With one variant and 3 alternatives, it's a simple 1D array of 3 function pointers:

```cpp
// libstdc++ 11.4, <variant> line 1048
template<typename _Result_type, typename _Visitor, typename... _Variants>
  struct __gen_vtable
  {
    using _Array_type =
      _Multi_array<_Result_type (*)(_Visitor, _Variants...),
                   variant_size_v<remove_reference_t<_Variants>>...>;

    static constexpr _Array_type _S_vtable
      = __gen_vtable_impl<_Array_type, std::index_sequence<>>::_S_apply();
  };
```

Each entry points to a `__visit_invoke` function that calls `std::__invoke` with the correct alternative extracted via `__variant::__get<N>`. The demangled symbol names confirm this. GCC generates three `__visit_invoke` specializations, one for each index:

```
std::__detail::__variant::__gen_vtable_impl<
  _Multi_array<...>, index_sequence<0>>::__visit_invoke(...)  // EpsilonBS
std::__detail::__variant::__gen_vtable_impl<
  _Multi_array<...>, index_sequence<1>>::__visit_invoke(...)  // SerialBS
std::__detail::__variant::__gen_vtable_impl<
  _Multi_array<...>, index_sequence<2>>::__visit_invoke(...)  // G1BS
```

At runtime, `_M_access(index...)` is just an array subscript: `_M_arr[index]`. But each `__visit_invoke` receives the visitor and variant as arguments, which means the lambda capture must be materialized on the stack before the call. Here's [what `__visit_invoke` generates](https://godbolt.org/z/cq794zaT1) for the most complex strategy (index 2, which reads the old value, stores the new one, and writes two side-effect flags):

```nasm
__visit_invoke<..., index_sequence<2>>:       ; G1BS visitor (read + store + side effects)
    endbr64
    movq  8(%rdi), %rax          ; ← read loop counter ptr from lambda capture
    movq  (%rax), %rcx           ;   load its value
    ; ... 5 instructions computing heap[i % 64] (signed modulo via shift-and-mask) ...
    movq  (%rdi), %rdx           ; ← read heap pointer from lambda capture
    leaq  (%rdx,%rax,4), %rax    ;   compute &heap[i % 64]
    movl  (%rax), %edx           ;   read old value
    movl  %ecx, (%rax)           ;   store new value
    movl  %edx, sink(%rip)       ;   write old value to volatile (side effect)
    movl  $1, sink(%rip)         ;   write flag to volatile (side effect)
    ret
```

The two lines marked with arrows are the cost. They read captured references back from the struct that the caller just built on the stack. Compare that to the [virtual dispatch version](https://godbolt.org/z/xoGMrxd15) of the same G1 strategy:

```nasm
G1BS::store(int*, int):                          ; virtual dispatch callee
    endbr64
    movl  (%rsi), %eax           ; read old value (addr passed in %rsi)
    movl  %edx, (%rsi)           ; store new value (value passed in %edx)
    movl  %eax, sink(%rip)       ; write old value to volatile
    movl  $1, sink(%rip)         ; write flag to volatile
    ret
```

Five instructions, arguments in registers; the loop already computed the address. The variant callee needs 15: it reloads `addr` and `value` from the lambda capture and redoes the address math as a five-instruction signed modulo, since `i` read through a reference is no longer known to be non-negative.

`perf stat` confirms this. Running both benchmarks on the same hardware (Xeon Gold 6130, pinned to core 0, 100M iterations with G1 barriers):

| | `std::variant` | Virtual | Function pointer |
|---|---|---|---|
| **Instructions** | 2,729M | 1,618M | 1,416M |
| **Cycles** | 793M | 608M | 508M |
| **IPC** | 3.44 | 2.66 | 2.79 |
| **Branch misses** | ~0.00% | ~0.00% | ~0.00% |
| **ns/call** | 3.74 | 2.88 | 2.42 |

Branch misses round to zero in all three runs. In this original, unaligned run, `std::visit` retired 69% more instructions than virtual dispatch but took only 30% more cycles. It had the highest IPC (3.44). These totals don't tell us how many cycles the captures alone cost.

### libc++ (Clang/LLVM): Pure Function Pointer Table

libc++ uses a different mechanism that produces a similar result. In [libc++ 19.1's `<variant>` header](https://github.com/llvm/llvm-project/blob/llvmorg-19.1.0/libcxx/include/variant), dispatch goes through `__make_fmatrix`, a compile-time function that builds a nested array of function pointers (called `__farray`):

```cpp
// libc++ 19.1, <variant> (simplified)
template <class _Visitor, class... _Vs>
  constexpr auto __make_fmatrix() {
    return __make_fmatrix_impl<_Visitor, _Vs...>(index_sequence<>{});
  }
```

libc++ uses this function pointer table regardless of variant size. Even a `variant<A, B>` with just two alternatives goes through a table lookup and an indirect call through a function pointer.

That matters because the compiler can't inline through a function pointer call as effectively as through a `switch` statement. When the compiler sees `switch (index) { case 0: ...; case 1: ...; }`, it can inline the visitor body directly into each case. When it sees `table[index](visitor, variant)`, the call target is opaque.

libstdc++ at least has a path to optimization (GCC 12 added a switch for small variants, covered in [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %})). libc++ has no such path in its headers. On macOS, where Clang defaults to libc++, this is the dispatch path your variant code uses unless you explicitly link against libstdc++.

**Update (June 2026, revised November 2026):** LLVM has taken a different approach. Instead of adding a switch path to libc++'s headers (which was [tried and reverted twice](https://github.com/llvm/llvm-project/commit/9c09757bca) due to debug build binary size), LLVM now has a mid-level optimizer pass called JumpTableToSwitch that recognizes the function-pointer-table pattern and transforms it to a switch automatically. The pass [stuck on May 5](https://github.com/llvm/llvm-project/commit/a80d2a719374) after [two reverts](https://github.com/llvm/llvm-project/pull/195776) and shipped in LLVM 23.1.0. Thanks to [Reid Kleckner](https://reidkleckner.dev) for pointing this out.

## The valueless_by_exception Tax

There's one more check in the source, but it doesn't always make it into the binary. Before dispatching, `std::visit` checks for `valueless_by_exception`:

```cpp
// libstdc++ 11.4, <variant> line 1738
if ((__variant::__as(__variants).valueless_by_exception() || ...))
    __throw_bad_variant_access("std::visit: variant is valueless");
```

A variant becomes valueless when a type-changing assignment's move/copy constructor throws. The old value has already been destroyed, but the new one failed to construct, leaving the variant in a "neither" state.

In my benchmark, this check can never fire. All three alternative types (`EpsilonBS`, `SerialBS`, `G1BS`) are trivially copyable structs smaller than 256 bytes. A type-changing assignment for these types uses a temporary and a `memcpy`; it cannot throw.

libstdc++ knows this. Since [GCC 9](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-9.1.0#l370), it has a `_Never_valueless_alt` trait:

```cpp
// libstdc++ 11.4, <variant> line 376
template<typename _Tp>
  struct _Never_valueless_alt
  : __and_<bool_constant<sizeof(_Tp) <= 256>, is_trivially_copyable<_Tp>>
  { };
```

When all alternatives satisfy this trait, `__never_valueless()` returns `true`. In my benchmark, GCC 11 at `-O2` sees through the inline expansion of `valueless_by_exception()`, determines it always returns `false`, and eliminates the check entirely from the hot loop.

But change one alternative to a non-trivially-copyable type (say, a struct containing `std::string`) and [the check appears](https://godbolt.org/z/13YdenTTW):

```nasm
; std::visit with variant<Light, Heavy> where Heavy contains std::string
    movsbq  32(%rdi), %rax       ; load variant index (sign-extended)
    cmpb    $-1, %al             ; compare against variant_npos (-1)
    je      .L15                 ; jump to __throw_bad_variant_access
    ; ... dispatch continues ...
```

That `cmpb $-1` / `je` pair runs on every visit call, branching to a cold path that throws. The CPU branch predictor handles it well (always not-taken), but it's an instruction pair that has no equivalent in virtual dispatch, where a vtable pointer is always valid if the object exists.

libc++ 19.1.0 has no equivalent of `_Never_valueless_alt`. Whether its check survives in the machine code depends on what the optimizer can prove.

## Where the Extra Time Goes
{: #where-the-28-goes }

Side by side:

| Aspect | Virtual dispatch | `std::visit` |
|--------|-----------------|------------|
| **Dispatch loads** | Load vptr, then vtable entry | Load discriminant, then table entry |
| **Extra per-call work** | None | 2 stores to build lambda capture (caller) + 2 loads to read it back (callee) |
| **Argument passing** | Registers (`%rdi` = this, `%rsi`/`%rdx` = args) | Stack (lambda capture struct round-trip) |
| **Branch prediction** | Monomorphic sites predict perfectly | Same after warmup; single target from same call site |
| **Inlinability** | Compiler can devirtualize known types | Function pointer calls are opaque to optimizer |
| **Valueless check** | Not applicable | Elided in this GCC 11.4.0 loop |
| **Storage** | Heap-allocated, pointer indirection | Stack-allocated, cache-local |

Both paths have two dependent loads. For `std::visit`, `%r14` already holds the table base, but `call *(%r14,%rax,8)` needs the index in `%rax` from the discriminant load. The extra work here is passing the captures through the stack and recomputing the address in the callee.

The last row is the one that makes `std::variant` attractive: no heap allocation, no pointer indirection for the data itself. For access patterns that read the stored value frequently but dispatch infrequently, variant wins. But for dispatch-heavy hot paths where every call goes through `std::visit`, the dispatch mechanism's overhead outweighs the storage advantage.

For example, if you're pattern-matching a variant of message types once per network packet, the dispatch cost is negligible and variant's exhaustive type checking is the clear win. If you're dispatching a strategy 100 million times per second in a tight loop, every unnecessary stack spill shows up in the profile.

All of this is GCC 11's libstdc++. GCC 12 added a switch-based fast path that skips the function pointer table and drops variant from 3.59 ns to 1.44 ns, ahead of virtual dispatch; [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) has the numbers. For libc++ users, the optimizer pass described above arrived in LLVM 23.1.0.

---

*All benchmarks and source code are in the [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark). Measured on Intel Xeon Gold 6130, GCC 11.4, libstdc++, `-O2 -march=skylake-avx512`, pinned to a single core with `taskset -c 0`. Best of 3 runs reported. The 2.40 and 3.59 ns timings add `-fcf-protection -falign-functions=64 -falign-loops=64`. With those flags, separate runs of the variant benchmark ranged from 3.59 to 3.77 ns; Part 4's table has 3.72. Stdlib source references: [libstdc++ 11.4 `<variant>`](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/std/variant;hb=releases/gcc-11.4.0), [libc++ 19.1 `<variant>`](https://github.com/llvm/llvm-project/blob/llvmorg-19.1.0/libcxx/include/variant).*

---

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}). The head-to-head comparison that started the investigation.

**Previously:** [Lazy Resolution: Resolve Once, Dispatch Forever]({% post_url 2026-05-12-lazy-resolution-resolve-once-dispatch-forever %}). Self-patching function pointers that resolve on first call and then cost the same as an ordinary function pointer.

**Next:** [Nothing Changed but the Compiler]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}). GCC 12 added a switch optimization that inverted the result. Variant went from the slowest mechanism to the fastest. Same source code, same hardware.
