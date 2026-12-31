---
title: "Lazy Resolution: Resolve Once, Dispatch Forever"
date: 2026-05-12
categories: [C++, Performance]
tags: [dispatch, lazy-resolution, crtp, function-pointer, assembly, openjdk, benchmarks]
description: >-
  A function pointer that replaces itself on the first call. After that, it cost the same
  as an ordinary function pointer in my benchmark. The first call took about 90 to 115 ns.
mermaid: true
image:
  path: /assets/img/og/lazy-resolution-resolve-once-dispatch-forever.png
  alt: "Lazy Resolution: Resolve Once, Dispatch Forever"
  hero: false
---

What if a function pointer could choose its target on the first call, then cost no more than an ordinary function pointer?

In a [previous post]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}), I compared four approaches to runtime dispatch in C++: virtual functions, function pointers, `std::variant`, and a template-based technique called decoupled CRTP. The template approach matched raw function pointers in steady-state performance, but I didn't explain how it picks the right implementation at runtime without repeating that work on every call.

## Every Call Pays a Tax

You have a set of concrete implementations compiled at build time. Templates give you composition and inlining within each implementation. But the user picks which one to use at runtime, via a flag or config file.

The obvious solutions each have a cost on every call:

- **Virtual dispatch**: two dependent memory loads (vptr, then vtable entry)
- **Switch/if-else**: a branch on every invocation
- **`std::variant` + `std::visit`**: depending on your stdlib, this can compile down to its own function pointer table with per-call overhead for the lambda capture

## A Self-Patching Function Pointer

You have a function pointer that starts out pointing at a resolver stub. The first call runs the resolver, which figures out the right implementation, patches the pointer to point directly at it, and forwards the call. Every subsequent call goes through the patched pointer, which is now an indirect call straight to the implementation.

A note on terminology: "GC barriers" are bookkeeping hooks a runtime inserts around heap stores (e.g. marking a card dirty), unrelated to CPU memory barriers or `std::atomic_thread_fence`. Different GC algorithms need different hooks: some none, some post-store only, some pre-and-post. The exact semantics don't matter here; what matters is that the choice is fixed at startup.

Here's the minimal version. The [previous post]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}) used `printf` for barrier side effects; here I use a `volatile int sink` instead, which gives the compiler a visible side effect without the I/O overhead that would dominate the benchmark.

```cpp
using StoreFn = void(*)(int*, int);
static volatile int sink;

// Three concrete implementations
void epsilon_store(int* addr, int value) { *addr = value; }
void serial_store(int* addr, int value)  { *addr = value; sink = 1; }
void g1_store(int* addr, int value)      { sink = *addr; *addr = value; sink = 1; }

// Forward declaration
void store_init(int* addr, int value);

// The function pointer. Starts pointing at the resolver.
StoreFn _store_func = &store_init;

// Resolver: runs once, patches the pointer, forwards the call
void store_init(int* addr, int value) {
    StoreFn func;
    switch (runtime_gc_choice()) {
        case G1:      func = &g1_store;      break;
        case Serial:  func = &serial_store;  break;
        case Epsilon: func = &epsilon_store; break;
    }
    _store_func = func;    // patch
    func(addr, value);     // forward
}

// Public API
void store(int* addr, int value) {
    _store_func(addr, value);
}
```

## Three States of the Pointer

The function pointer goes through three states during the program's lifetime:

```mermaid
flowchart LR
    S(( )) -->|program start| A[Unresolved]
    A -->|first call| B[Resolving]
    B -->|pointer patched| C[Resolved]
    C --> H[ ] -->|all subsequent calls| C
    style H width:0px,height:0px,padding:0px,margin:0px,opacity:0
    linkStyle 4 stroke-dasharray: 0
```

**Unresolved.** The pointer holds the address of `store_init`. No runtime choice has been made yet.

**Resolving.** The first call to `store()` invokes `store_init`, which reads the runtime configuration, picks the right implementation, writes the function address into `_store_func`, and tail-calls the resolved function so the first invocation still gets the right answer.

**Resolved.** From this point on, the pointer holds the address of the concrete implementation (e.g., `&g1_store`), and the resolver is never called again.

## What the Compiler Generates

After resolution, the `store()` function compiles down to:

```nasm
; store() - steady state
jmp   *_store_func(%rip)       ; tail-call through global function pointer
```
[See it on Compiler Explorer →](https://godbolt.org/z/c4bjvhM51)

A single jump. The pointer lives at a fixed RIP-relative address, so there's no object to dereference and no vptr to load first.

Compare that to virtual dispatch:

```nasm
; virtual dispatch
movq  (%rdi), %rax             ; LOAD 1: vptr from object
call  *16(%rax)                ; LOAD 2: vtable entry → indirect call
```
[See it on Compiler Explorer →](https://godbolt.org/z/xoGMrxd15)

Two dependent loads. The second can't start until the first completes.

The `store_init` resolver itself is straightforward:

```nasm
; store_init() - runs once (simplified)
store_init:
    movq  g_gc_name(%rip), %rdi    ; load the config string
    call  resolve                   ; returns function address in %rax
    movq  %rax, _store_func(%rip)  ; PATCH the global pointer
    jmp   *%rax                    ; tail-call the resolved function
```

After `store_init` patches `_store_func`, it's never called again. The `jmp *%rax` at the end forwards the first call to the correct implementation without the caller knowing anything happened.

## Benchmarks

I ran these on the same machine as the previous post (Intel Xeon Gold 6130), with GCC 11.4.0 and the code aligned to 64 bytes. A first call happens once per process, so I started 1,000 processes for each GC and timed the first `store()` in each one with the CPU's timestamp counter. The steady-state columns are 100M-call loops, best of three.

| | First call, median (10th-90th percentile) | Lazy steady-state | Pointer assigned at startup |
|---|---|---|---|
| **G1** | 115 ns (96-139) | 2.39 ns/call | 2.39 ns/call |
| **Serial** | 110 ns (91-139) | 2.39 ns/call | 2.39 ns/call |
| **Epsilon** | 88 ns (73-108) | 2.39 ns/call | 2.39 ns/call |

The last column is a plain function pointer set before the loop, with no resolver. After the first call, the two cost the same.

Most of the first call isn't the lookup itself. Running the resolver again in a process that had already warmed up took 19 to 24 ns. The rest is the price of running that code for the first time, with cold caches and an untrained branch predictor; I didn't measure how it divides between them. Spread over 100M calls, the whole thing is about 0.000001 ns per call.

For context, here's how it stacks up against all four approaches from the [previous post]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}) (G1 barriers, same machine):

| Approach | ns/call | Dispatch overhead | Notes |
|---|---|---|---|
| Direct call (baseline) | 1.44 ns | -- | Non-polymorphic, compile-time known target |
| Function pointer | 2.39 ns | +0.95 ns | One indirect call via register, no composition |
| **Decoupled CRTP (lazy)** | **2.39 ns** | **+0.95 ns** | **One indirect call via global, composable barriers** |
| Virtual dispatch | 2.40 ns | +0.96 ns | Two dependent loads (vptr + vtable entry) |
| `std::variant` + `std::visit` | 3.59 ns | +2.15 ns | Closed type set, stdlib-dependent overhead |

Lazy resolution matches function pointers in steady state, but it also gives you the composition that function pointers lack. Its advantage over a virtual call is that composition too, since the extra load didn't show up in the time. (Note: the variant number above reflects GCC 11's function-pointer-table `std::visit`. [Part 4]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) shows that GCC 12 added a switch optimization that drops variant to 1.44 ns, making it the fastest mechanism on newer compilers.)

*Update (December 2026): the original tables came from unaligned builds, where [code placement]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) added up to 0.96 ns per call and made virtual look slower. They also gave 43-69 ns for the first call without saying how it was timed. I remeasured the first table; the second now uses [Part 1]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}#comparison)'s aligned numbers.*

## Thread Safety

In OpenJDK, this resolution happens during VM initialization, before any application threads start. The JVM is single-threaded at that point, so no synchronization is needed.

If your application already has several threads running at initialization time, two of them could call `store()` simultaneously, both seeing the unresolved pointer, both entering `store_init`. On x86, aligned pointer-sized writes are atomic at the hardware level, so you won't get a torn pointer. But the C++ memory model doesn't guarantee this.

The safe portable approach is `std::atomic<StoreFn>` with `memory_order_relaxed`:

```cpp
std::atomic<StoreFn> _store_func{&store_init};

void store(int* addr, int value) {
    _store_func.load(std::memory_order_relaxed)(addr, value);
}

void store_init(int* addr, int value) {
    StoreFn func = resolve();
    _store_func.store(func, std::memory_order_relaxed);
    func(addr, value);
}
```

`memory_order_relaxed` is enough here because we don't need ordering guarantees between threads. If two threads race to resolve, they'll both compute the same answer (the GC choice is immutable after startup) and both write the same pointer. The worst case is that the resolver runs twice, which is harmless.

This only works when the resolver is **idempotent**: the same inputs must always produce the same output, with no observable side effects. If your resolution logic allocates resources, registers callbacks, or modifies shared state, a double-resolve becomes a bug. In that case, use `std::call_once` or an equivalent single-initialization guard instead of relaxed atomics.

## Type Safety Without RTTI

In the [previous post]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}), I flagged a correctness concern with decoupled CRTP: the `static_cast` targets a global singleton whose concrete type is a runtime decision. If the resolver pairs the wrong type with the wrong `AccessBarrier` specialization, you get undefined behavior.

C++ RTTI (`dynamic_cast`) would work, but OpenJDK avoids it entirely. Instead, each `BarrierSet` carries a lightweight type identity based on a bitset:

```cpp
// OpenJDK: utilities/fakeRttiSupport.hpp (simplified)
template <typename T, typename TagType>
class FakeRttiSupport {
    uintx     _tag_set;       // bitset: which types this instance "is-a"
    TagType   _concrete_tag;  // the leaf type

    bool has_tag(TagType tag) const {
        return (_tag_set & ((uintx)1 << tag)) != 0;
    }

    FakeRttiSupport add_tag(TagType tag) const {
        return FakeRttiSupport(_concrete_tag, _tag_set | ((uintx)1 << tag));
    }
};
```

Each class in the hierarchy adds its own tag during construction. When `G1BarrierSet` is created, the tag set accumulates through the constructor chain:

```cpp
// G1BarrierSet starts with its own tag
G1BarrierSet::G1BarrierSet(...)
    : CardTableBarrierSet(..., FakeRtti(BarrierSet::G1BarrierSet))
    // tag_set = {G1BarrierSet}

// CardTableBarrierSet adds its tag
CardTableBarrierSet::CardTableBarrierSet(..., const FakeRtti& fake_rtti)
    : ModRefBarrierSet(..., fake_rtti.add_tag(BarrierSet::CardTableBarrierSet))
    // tag_set = {G1BarrierSet, CardTableBarrierSet}

// ModRefBarrierSet adds its tag
ModRefBarrierSet::ModRefBarrierSet(..., const FakeRtti& fake_rtti)
    : BarrierSet(..., fake_rtti.add_tag(BarrierSet::ModRef))
    // tag_set = {G1BarrierSet, CardTableBarrierSet, ModRef}
```

```mermaid
---
config:
  flowchart:
    curve: stepBefore
---
flowchart LR
    A["G1BarrierSet()\ntag_set: 001"] -->|add_tag| B["CardTableBarrierSet()\ntag_set: 011"]
    B -->|add_tag| C["ModRefBarrierSet()\ntag_set: 111"]
    C -->|add_tag| D["BarrierSet()\ntag_set: 111"]
```

By the time construction finishes, a `G1BarrierSet` has `concrete_tag = G1BarrierSet` and a tag set that includes every class in its inheritance chain. A checked downcast is then a bitwise AND:

```cpp
template <typename T>
T* barrier_set_cast(BarrierSet* bs) {
    assert(bs->is_a(BarrierSet::GetName<T>::value));  // bitwise AND check
    return static_cast<T*>(bs);
}
```

This is cheaper than `dynamic_cast` (one AND vs. walking the type hierarchy) and works in codebases compiled with `-fno-rtti`. The tag set is bounded by the number of bits in `uintx` (typically 64), which is more than enough for a GC hierarchy.

## When to Use This

Lazy resolution fits when the choice is made once and never changes (GC selection, a logging backend) and the call sits on a hot path. For a fixed target, it ran as fast as a virtual call once I controlled alignment, so I'd use it for the composition: the resolved function can be the end of a template inheritance chain that layers concerns at compile time.

It's the wrong tool when different objects need different strategies, since it works on globals and singletons, or when users can load new strategies while the program runs. It doesn't help with a polymorphic call site either. If the hot loop dispatches to a different plugin type each iteration, you're back to an array of function pointers, and [Part 5]({% post_url 2026-06-02-when-dispatch-mechanism-choice-stops-mattering %}) measured CRTP and function pointers producing identical numbers under every polymorphic workload.

## If This Looks Familiar

If you've worked with ELF binaries, you've already used this pattern. PLT (Procedure Linkage Table) stubs in ELF dynamic linking work the same way: the first call to a dynamically linked function goes through a stub that resolves the symbol and patches the GOT (Global Offset Table) entry. Every subsequent call goes through the patched GOT entry directly. Dynamic linkers have been doing this for decades; OpenJDK applies the same trick to GC barriers and lets templates do the composition.

---

## Appendix: How OpenJDK Does It

The pattern above is a simplified version of what [OpenJDK](https://github.com/openjdk/jdk/blob/jdk-25%2B36/src/hotspot/share/oops/accessBackend.hpp) has used since JDK 10 for GC barrier dispatch. If you're curious how this looks in a production codebase, here's the mapping.

In OpenJDK, the equivalent of `_store_func` lives in a `RuntimeDispatch` template. It holds one function pointer per access type (load, store, CAS, etc.), each starting at a resolver stub. The resolution switch lives in `access.inline.hpp`:

```cpp
// OpenJDK: access.inline.hpp (simplified)
BarrierResolver::resolve_barrier_gc() {
    switch (BarrierSet::barrier_set()->kind()) {
        case BarrierSet::G1:
            return G1BarrierSet::AccessBarrier<decorators>::oop_store;
        case BarrierSet::CardTable:
            return CardTableBarrierSet::AccessBarrier<decorators>::oop_store;
        // ...
    }
}
```

The pieces map directly to the simplified version:

| Simplified version | OpenJDK |
|---|---|
| `StoreFn _store_func` | `RuntimeDispatch::_store_func` |
| `store_init()` | `RuntimeDispatch::store_init()` |
| `switch (kind)` | `BarrierResolver::resolve_barrier_gc()` |
| `_store_func = func` | patching in `xxx_init` |

Here's how it all connects:

```mermaid
flowchart LR
    A["HeapAccess::store()"] --> B["RuntimeDispatch::store()"]
    B --> C{"_store_func"}
    C -.->|first call| D["store_init()"]
    D -.-> E["resolve_barrier_gc()"]
    E -.->|func ptr| D
    D -.->|patch + tail-call| G["G1::AccessBarrier::store()"]
    C -->|subsequent| G
```

The caller (`HeapAccess::store`) never changes. It always calls through `RuntimeDispatch::store`, which always calls through `_store_func`. What `_store_func` points to changes exactly once.

The production implementation also includes a decorator-based template metaprogramming layer for composing barrier concerns, but that's orthogonal to the lazy resolution pattern itself.

---

*The benchmark code and all examples are in the [companion repository](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark). Measured on Intel Xeon Gold 6130, GCC 11.4.0, libstdc++, `-O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64`, pinned to a single core with `taskset`. Best of 3 runs reported, except the first-call medians, which come from `scripts/run_first_call.sh`.*

*The lazy resolution pattern is covered in depth in my [C++ Online 2026 talk](https://www.youtube.com/watch?v=4aMaSaFW5Qo), where I walk through how OpenJDK's `RuntimeDispatch` evolved from a runtime switch to the self-patching approach shown here.*

---

**Series start:** [Four Ways to Dispatch a Runtime-Selected Strategy in C++]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}). The head-to-head comparison that started the investigation.

**Next:** [Why std::visit May Be Slower Than a Vtable]({% post_url 2026-05-19-why-std-visit-may-be-slower-than-a-vtable %}). Cracking open the assembly and stdlib source to explain why `std::variant` was the slowest approach in Part 1.
