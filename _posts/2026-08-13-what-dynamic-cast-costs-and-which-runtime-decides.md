---
title: "What dynamic_cast Costs, and Which Runtime Decides"
date: 2026-08-13
last_modified_at: 2026-12-31
categories: [C++, Performance]
tags: [rtti, dynamic-cast, vtable, hotspot, gcc, clang, libstdc++, libc++, benchmarks]
description: >-
  I compiled my dynamic_cast benchmark with GCC 11.4.0 but ran it against libstdc++
  15.2.0. The newer runtime made an exact-type match more than twice as fast.
image:
  path: /assets/img/og/what-dynamic-cast-costs-and-which-runtime-decides.png
  alt: "What dynamic_cast Costs, and Which Runtime Decides"
  hero: false
---

When I [benchmarked `std::variant`]({% post_url 2026-05-25-your-stdlib-implementation-matters-more-than-the-dispatch-pattern %}) earlier this year, I found that the version of libstdc++ could matter more than the dispatch mechanism. That made me want to check how the cost of `dynamic_cast` had changed across library versions.

That's how I discovered a mistake in my original benchmarks. I'd compiled them with GCC 11.4.0, but the executable was using libstdc++ 15.2.0. An exact-type match took 5.74 ns with that library and 13.39 ns with libstdc++ 11.4.0 on the same Xeon.

## How HotSpot checks a type
{: #impact-speed }

I was comparing `dynamic_cast` with a technique I'd come across in OpenJDK's HotSpot JVM. HotSpot builds without C++ run-time type information (RTTI) on Linux. Besides the [effect on binary size]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}#impact-size-load-time-build-time), that rules out the usual `dynamic_cast` downcast.

HotSpot uses `FakeRttiSupport` to track which classes an object belongs to in the [garbage collector's barrier hierarchy]({% post_url 2026-05-12-lazy-resolution-resolve-once-dispatch-forever %}). Each constructor adds its class's bit. I've used shapes here instead, with single inheritance and enough bits for every tag.

`is_a()` checks the type at run time. `shape_cast()` assumes the caller already knows the answer. It checks that assumption only in builds with assertions enabled.

```cpp
template<typename Tag>
class FakeRtti {
public:
  explicit FakeRtti(Tag concrete) : _tag_set(bit(concrete)) {}
  FakeRtti add_tag(Tag t) const { FakeRtti r = *this; r._tag_set |= bit(t); return r; }
  bool has_tag(Tag t) const { return (_tag_set & bit(t)) != 0; }
private:
  static uintptr_t bit(Tag t) { return uintptr_t(1) << t; }
  uintptr_t _tag_set;
};

class Shape {
public:
  enum Kind { kPolygon, kRectangle, kSquare, kCircle };
  bool is_a(Kind k) const { return _rtti.has_tag(k); }
  virtual ~Shape() {}
  virtual double area() const = 0;
protected:
  typedef FakeRtti<Kind> Rtti;
  explicit Shape(Rtti r) : _rtti(r) {}
private:
  Rtti _rtti;
};

class Polygon : public Shape {
protected:
  explicit Polygon(Rtti r) : Shape(r.add_tag(kPolygon)) {}   // add my bit, pass it up
};

class Square : public Rectangle {                            // Rectangle and Circle follow the same pattern
public:
  static const Kind kind = kSquare;
  explicit Square(double s) : Rectangle(Rtti(kSquare), s, s) {}
};

template<typename T> T* shape_cast(Shape* s) {
  assert(s->is_a(T::kind) && "wrong kind of shape");        // compiled out under NDEBUG
  return static_cast<T*>(s);
}
```

A `Square` ends up with the Polygon, Rectangle and Square bits set; a `Circle` has only its own. Here's the code for three ways of turning a non-null `Shape*` into a `Rectangle*`, from a release build compiled `-frtti` so that all three are available side by side ([Compiler Explorer](https://godbolt.org/z/8Gnxvxq6b), full source):

```nasm
; via_shape_cast: shape_cast<Rectangle>(s), the release form
        movq    %rdi, %rax          ; return the pointer unchanged
        ret                         ; the assert is gone under NDEBUG

; via_is_a: s->is_a(Shape::kRectangle) ? static_cast<Rectangle*>(s) : nullptr
        xorl    %edx, %edx          ; edx = 0, the null result
        movq    %rdi, %rax          ; rax = s
        testb   $2, 8(%rdi)         ; bit 1 (kRectangle) of _tag_set, just past the vptr
        cmove   %rdx, %rax          ; branchless: zero rax if the bit was clear
        ret                         ; return rax

; via_dynamic_cast: dynamic_cast<Rectangle*>(s)
        testq   %rdi, %rdi          ; null in...
        je      .L6                 ; ...skip the runtime entirely
        xorl    %ecx, %ecx          ; src2dst hint = 0: Shape is Rectangle's public base at offset 0
        movl    $typeinfo for Rectangle, %edx   ; &type_info for the target type
        movl    $typeinfo for Shape, %esi       ; &type_info for the source type
        jmp     __dynamic_cast      ; tail-call into the C++ runtime, out of line
.L6:
        xorl    %eax, %eax          ; ...null out
        ret                         ; return nullptr
```

The companion benchmark times the same forms on a hierarchy where the measured path has the same shape: a four-level chain plus a sibling of the second level, with the pointer always holding the most-derived class. Its classes mirror HotSpot's garbage collector barrier sets, in the positions of `Shape`, `Polygon`, `Rectangle`, `Square` and `Circle`. These numbers are GCC 11.4.0 code linked against the libstdc++ 15.2.0 runtime:

| operation, on a `Square` | ns/op | vs `is_a()` |
|---|---:|---:|
| baseline, no cast | 0.48 | |
| a virtual call, for scale | 2.39 | |
| `shape_cast<Rectangle>`, release build | 0.48 | |
| `is_a(kRectangle)`, success | 1.91 | 1x |
| `is_a(kCircle)`, failure | 1.91 | 1x |
| `dynamic_cast<Square*>`, exact-type hit | 5.74 | 3.0x |
| `dynamic_cast<Rectangle*>`, hit on the immediate base | 30.20 | 15.8x |
| `dynamic_cast<Circle*>`, miss | 55.72 | 29.2x |

At the processor's nominal 2.10 GHz, a cycle takes about 0.476 ns. `perf stat` on a later run of the benchmark reported 2.09 GHz. The first five timings are close to whole multiples of that: 1, 5, 1, 4 and 4 cycles. I've seen [small timings shift between builds]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) even when the instructions I cared about didn't change. It happened here too: with GCC 9.5.0 and 10.4.0, adding the failed `is_a()` check to the benchmark cut the successful one from 1.91 to 0.96 ns. I wouldn't put much weight on the ordering of those rows.

The exact match took 5.74 ns. Asking for `Rectangle`, the immediate base of `Square`, took 30.20 ns because the runtime had to walk the hierarchy. Looking for a `Circle` took 55.72 ns, about 29 times the failed bit test and 23 times [a virtual call]({% post_url 2026-05-07-four-ways-to-dispatch-a-runtime-selected-strategy-in-cpp %}) in this benchmark. The bit test has its own price: in the shape example, the tag set adds eight bytes to every object.

## Which libstdc++ did I actually load?
{: #what-changed-across-compilers-and-versions }

With `std::variant`, the implementation I was measuring lived in the headers. Here the compiler generated a call to `__dynamic_cast`, and the implementation lived in a shared library. Changing compilers didn't necessarily change the code I was timing.

My conda-forge GCC 11.4.0 environment linked against the newer `libstdc++.so` and set a runtime search path to it. Rebuilding that combination reproduced the original timings to within 0.05 ns.

I'd also called the exact-match result "genuinely machine-dependent". It cost 7.4 times as much as `is_a()` on an AMD EPYC-Rome VM and 3.0 times as much on the Xeon. The EPYC executable had picked up Ubuntu's libstdc++ from the GCC 12 series, before the exact-match optimization.

I rebuilt the GCC benchmarks with `-static-libstdc++` to use each compiler's own runtime. For Clang 22.1.4 I tried both runtimes. These are median nanoseconds per operation over five runs on one Xeon core:

| compiler and runtime | `is_a` | exact hit | base hit | miss |
|---|---:|---:|---:|---:|
| GCC 9.5.0, libstdc++ 9.5.0 | 1.91 | 13.39 | 28.30 | 55.98 |
| GCC 10.4.0, libstdc++ 10.4.0 | 1.91 | 12.91 | 27.76 | 56.83 |
| GCC 11.4.0, libstdc++ 11.4.0 | 1.91 | 13.39 | 29.93 | 59.45 |
| GCC 12.4.0, libstdc++ 12.4.0 | 1.91 | 13.90 | 29.78 | 85.63 |
| GCC 13.4.0, libstdc++ 13.4.0 | 1.91 | 5.74 | 32.20 | 59.91 |
| GCC 14.3.0, libstdc++ 14.3.0 | 1.91 | 5.74 | 32.20 | 64.10 |
| GCC 15.2.0, libstdc++ 15.2.0 | 1.91 | 5.26 | 28.39 | 52.84 |
| Clang 22.1.4, libstdc++ 15.2.0 | 0.72 | 5.26 | 30.68 | 55.50 |
| Clang 22.1.4, libc++abi 22.1.4 | 0.72 | 4.78 | 12.91 | 28.48 |

The exact-type hit fell from 13.90 ns with libstdc++ 12.4.0 to 5.74 ns with 13.4.0. Jason Merrill's [873d395c2976](https://gcc.gnu.org/git/?p=gcc.git;a=commit;h=873d395c2976), "small dynamic_cast optimization", teaches `__dynamic_cast` to check whether the object's complete type is the target before doing anything else:

```cpp
  // Avoid virtual function call in the simple success case.
  if (src2dst >= 0
      && src2dst == -prefix->whole_object
      && *whole_type == *dst_type)
    return const_cast <void *> (whole_ptr);
```

With the runtime pinned, the exact hit improved by the same factor on both machines: 13.39 to 5.74 ns on the Xeon and 7.69 to 3.29 ns on the EPYC, about 2.3x in each case.

The base hit and the miss still need the hierarchy walk. I don't know why the miss took 85.6 ns with GCC 12.4.0. It was consistent across all five runs, but that doesn't rule out [code placement]({% post_url 2026-06-15-the-alignment-cliff-code-alignment-and-the-skylake-micro-op-cache %}) and I haven't found a source change that explains it.

With Clang 22.1.4 the miss dropped from 55.50 ns to 28.48 ns when I switched from libstdc++ 15.2.0 to libc++abi 22.1.4. One difference showed up in the profile. The libstdc++ build spent about 29 percent of its time in `__strcmp_avx2`, which didn't appear in the libc++abi profile. That profile covers the whole benchmark, so it doesn't tell me how much of the 27 ns gap comes from `strcmp`. The two runtimes also walk the hierarchy with different code.

libstdc++ does not assume one `type_info` per type, so when two `type_info` pointers differ, [`operator==` falls back to comparing the mangled names](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/libsupc%2B%2B/typeinfo;hb=releases/gcc-15.2.0#l208). On ELF, libc++ [assumes they are unique](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.4/libcxx/include/typeinfo#L185-L187) and compares addresses. libstdc++'s choice survives shared libraries loaded with `RTLD_LOCAL` or built with hidden visibility, where the same type can end up with two `type_info` objects; libc++'s is faster and relies on that not happening.

## Which casts still compile?

I compiled [twelve RTTI-related constructs]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}#what-the-flag-is) with `-fno-rtti` on the same eight compilers. With libstdc++, only `std::function::target<T>()` changed between versions. GCC 9.5.0 and 10.4.0 reject it. In libstdc++ 11.4.0 it works by [comparing the address of the stored manager function](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/bits/std_function.h;hb=releases/gcc-11.4.0#l650) instead of a `type_info`. Clang 22.1.4 accepts it with libstdc++ and rejects it with libc++.

The vtable layout was the same on every compiler.

MSVC's `/GR-` accepts `typeid` and `dynamic_cast` on polymorphic types with warning [C4541](https://learn.microsoft.com/en-us/cpp/error-messages/compiler-warnings/compiler-warning-level-1-c4541), "unpredictable behavior may result". Clang has a `-fno-rtti-data` mode, which is what `clang-cl /GR-` maps to, with the same philosophy: drop the data, warn, and let the code compile. It only changes anything under the Microsoft ABI, where it removes the RTTI records from vftables; on Linux it just warns. Code that builds with `/GR-` will not necessarily build with `-fno-rtti`.

## When the compiler can skip the runtime

When the target of a `dynamic_cast` is a `final` class, Richard Smith's [9d525bf94b25](https://github.com/llvm/llvm-project/commit/9d525bf94b25) skips the runtime entirely and compares the object's vptr against the expected address for `Leaf` in this hierarchy ([Compiler Explorer](https://godbolt.org/z/hqa1M89xq), Clang 22.1.0 beside GCC 16.1.0):

```nasm
to_leaf(Base*):
        testq   %rdi, %rdi                      ; null in...
        je      .LBB0_2                         ; ...null out
        movq    %rdi, %rax                      ; tentatively return b itself
        leaq    vtable for Leaf+16(%rip), %rcx  ; the address a Leaf's vptr must hold
        cmpq    %rcx, (%rdi)                    ; is b's vptr exactly that?
        je      .LBB0_3                         ; yes: b is a Leaf
.LBB0_2:
        xorl    %eax, %eax                      ; no: return nullptr
.LBB0_3:
        retq                                    ; return rax
```

GCC 16.1.0 still emits the `__dynamic_cast` call. Marking the benchmark's most-derived class `final` takes Clang 22.1.4's exact hit from 5.26 ns to 0.96 ns, two cycles, which puts it in the same bracket as `is_a()`. Here it's the vtable address that must distinguish types. The libc++ comparison uses `type_info` addresses instead. `-fno-assume-unique-vtables` switches off the Clang optimization, and the commit message restricts it to the Itanium ABI because its author did not know "what guarantees are made about vfptr uniqueness" on Microsoft's. OpenJDK's debugger [misidentified Java threads on Windows]({% post_url 2026-09-02-what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti %}) when the linker merged identical vtables.

For a dynamically linked benchmark on Linux, `ldd ./bench | grep libstdc++` shows which library the loader would pick for `./bench` in the current environment. That's the path I'd check before comparing two `dynamic_cast` timings.

---

Companion repo: [github.com/Shubhankar-Gambhir/fno-rtti-bench](https://github.com/Shubhankar-Gambhir/fno-rtti-bench/tree/ea9faa93009dee6011fd7e05f4075681c8ce1c06) (commit `ea9faa9`)

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake), single-threaded and pinned to one core. The cross-check machine is a 64-core AMD EPYC-Rome VM, whose figures appear only in the runtime-version discussion.
Compilers: GCC 9.5.0, 10.4.0, 11.4.0, 12.4.0, 13.4.0, 14.3.0, 15.2.0 and Clang 22.1.4 with libc++ 22.1.4, all from conda-forge via micromamba. The first cast table uses GCC 11.4.0 code dynamically linked against the environment's libstdc++ 15.2.0 runtime; the compiler matrix links each compiler's own runtime with `-static-libstdc++` (GCC 15.2.0 fully static, since its runtime needs a newer glibc than the host has). Flags: `-std=c++17 -O2 -march=skylake-avx512 -fcf-protection -falign-functions=64 -falign-loops=64 -DNDEBUG`. The alignment flags were measured against a plain `-O2 -DNDEBUG` build and changed nothing here; they are kept for consistency with the rest of the series.
Methodology: the cast microbenchmark is 30M iterations after a 2M warmup, 5 runs, median reported, with an inline asm barrier to stop the optimiser hoisting a loop-invariant cast. The compiler matrix is `make compilers`, with the flags above passed as `BENCHFLAGS`; the repo's README has the full command. For the profile, link the benchmark dynamically and run `perf record` and `perf report` on it.

**Previously:** [The Null Slot: What -fno-rtti Actually Removes]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %})

**Next:** [Life After -fno-rtti: How OpenJDK Gets By Without RTTI]({% post_url 2026-09-02-what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti %})
