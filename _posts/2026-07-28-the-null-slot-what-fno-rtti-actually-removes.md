---
title: "The Null Slot: What -fno-rtti Actually Removes"
date: 2026-07-28
last_modified_at: 2026-12-31
categories: [C++, Performance]
tags: [rtti, dynamic-cast, typeid, abi, vtable, openjdk, hotspot, gcc, clang, libstdc++, libc++, elf, relocations, benchmarks]
description: >-
  Disabling RTTI didn't shrink my vtables by a single byte. Mixing object files built
  with and without RTTI gave me a program that linked successfully and crashed at runtime.
image:
  path: /assets/img/og/the-null-slot-what-fno-rtti-actually-removes.png
  alt: "The Null Slot: What -fno-rtti Actually Removes"
  hero: false
---

OpenJDK builds its HotSpot JVM without C++ run-time type information (RTTI) on Linux. I wanted to know how much that saves.

I expected each vtable to shrink by eight bytes on a 64-bit machine. If we're no longer storing RTTI, why would we need a pointer to it?

I compiled a small class hierarchy with and without `-fno-rtti`. The vtable for `Base` was 40 bytes in both builds.

*Revised 1 October 2026. I corrected the explanation of the build-time savings and [which runtime produced the `dynamic_cast` timings]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}). On 31 December 2026 I remeasured build times, and load time from a local disk; the earlier load figures matched runs from a network filesystem.*

## What the Flag Is

For a polymorphic base pointer `p`, `typeid(*p)` identifies the object's dynamic type and `dynamic_cast<Derived*>(p)` checks whether the object can be viewed as a `Derived`. On Linux the compilers I tested use the Itanium C++ application binary interface (ABI), which fixes details such as vtable layout. The vtable points to a `type_info` object (`_ZTI`), which in turn points to a mangled name (`_ZTS`).

Here's the symbol diff for the two classes:

```
=== WITH RTTI ===                              === WITHOUT RTTI ===
U vtable for __cxxabiv1::__class_type_info     (gone)
U vtable for __cxxabiv1::__si_class_type_info  (gone)
V typeinfo for Base                            (gone)
V typeinfo for Derived                         (gone)
V typeinfo name for Base                       (gone)
V typeinfo name for Derived                    (gone)
V vtable for Base                              V vtable for Base
V vtable for Derived                           V vtable for Derived
```

I checked the section containing the vtable for `Base`. The size stayed at `0x28`, but one relocation disappeared. A relocation marks an address that the linker or loader has to fill in later.

```
poly_rtti.o    .data.rel.ro.local._ZTV4Base   size 0x28   4 relocations
poly_nortti.o  .data.rel.ro.local._ZTV4Base   size 0x28   3 relocations
```

The slot at offset `+0x08` still takes up eight bytes. It now holds null, so the loader has no address to fill in there.

![The vtable for Base is 40 bytes in both builds and the object's vptr points at slot +0x10. With -frtti, slot +0x08 points to the typeinfo object for Base, which points to the runtime's class type info vtable and to the name string. With -fno-rtti, slot +0x08 is still there and holds null, and neither the typeinfo object nor the name string is emitted.](/assets/img/null-slot-vtable-light.svg){: .light w="720" h="330" }
![The vtable for Base is 40 bytes in both builds and the object's vptr points at slot +0x10. With -frtti, slot +0x08 points to the typeinfo object for Base, which points to the runtime's class type info vtable and to the name string. With -fno-rtti, slot +0x08 is still there and holds null, and neither the typeinfo object nor the name string is emitted.](/assets/img/null-slot-vtable-dark.svg){: .dark w="720" h="330" }
_The object's vptr points to +0x10 in both builds._

In this example the first eight bytes of the object hold its vptr. It points to the first virtual function entry (`+0x10`), so the typeinfo pointer is one slot *before* that address:

```cpp
void* ti = (*reinterpret_cast<void***>(p))[-1];   // load the vptr, step back one slot
```

This probe relies on undefined behavior in C++. The ABI explains why it works in this build. With RTTI enabled, the compiler makes the same two loads for `typeid(*p)` after checking for null ([Compiler Explorer](https://godbolt.org/z/f6sjnhqdb)):

```nasm
        testq   %rdi, %rdi          ; typeid(*nullptr) must throw bad_typeid...
        je      .L2                 ; ...so that lives on a cold path
        movq    (%rdi), %rax        ; load the vptr from the object's first 8 bytes
        movq    -8(%rax), %rax      ; vptr[-1]: the std::type_info* for the dynamic type
        ret                         ; return it
```

On an object whose vtable came from a `-fno-rtti` translation unit, that second load returns `(nil)`. The same probe on GCC 9.5.0, 10.4.0, 11.4.0, 12.4.0, 13.4.0, 14.3.0, 15.2.0 and Clang 22.1.4 gives a `0x28` vtable every time, with the flag and without it.

Keeping the slot preserves the offsets of the virtual functions. The objects stayed the same size too, and the virtual calls compiled to identical instructions.

I compiled twelve one-line examples with `-fno-rtti` on those eight compilers, using libstdc++. I also built and ran a small program that throws an exception and catches it by its base class:

| Construct | With `-fno-rtti` |
|---|---|
| `typeid(*p)`, `typeid(T)`, `typeid` of a plain struct | error on every compiler |
| `dynamic_cast` down or across a hierarchy | error on every compiler |
| `dynamic_cast` up, or to `void*` | compiles |
| `throw` and `catch`, including catch-by-base | compiles and works |
| `std::any_cast<T>` | compiles |
| `std::any::type()`, `std::function::target_type()` | error: the library removes them |
| `std::function::target<T>()` | error on GCC 9.5.0 and 10.4.0, compiles from GCC 11.4.0 and on Clang with libstdc++; error on Clang with libc++ |

A plain struct's `typeid` needs no run-time lookup at all, and both compilers still refuse it, so the rule is about the operator rather than the data. Upcasts and casts to `void*` survive because they need no type information: the upcast in this example is resolved at compile time, and a cast to `void*` only needs the offset-to-top already sitting in the vtable. The [GCC manual](https://gcc.gnu.org/onlinedocs/gcc-15.2.0/gcc/C_002b_002b-Dialect-Options.html) says these "casts to `void *` or to unambiguous base classes" still work.

Even with `-fno-rtti`, the object file for the exception test contains typeinfo for both exception classes:

```
$ g++ -fno-rtti -O2 -c eh.cpp && nm -C eh.o | grep typeinfo
V typeinfo for MyErr
V typeinfo for Sub
V typeinfo name for MyErr
V typeinfo name for Sub
```

The Itanium ABI matches catch handlers by comparing `type_info` objects, so the compiler generates them on demand whatever you asked for. In the manual's words, "exception handling uses the same information, but G++ generates it as needed." On its own, `-fno-rtti` leaves a lot of typeinfo behind.

## Why Codebases Turn It Off, and Who Should

In every [project I looked at]({% post_url 2026-09-02-what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti %}) that disabled RTTI by default, I also found builds with exceptions disabled. That included Chromium, V8, Firefox, LLVM, Android's platform build, WebKit, Fuchsia and HotSpot.

Google's C++ style guide says ["Avoid using run-time type information (RTTI)"](https://google.github.io/styleguide/cppguide.html#Run-Time_Type_Information__RTTI_) and, a few sections earlier, ["We do not use C++ exceptions."](https://google.github.io/styleguide/cppguide.html#Exceptions) Chromium's build files carry [the note](https://chromium.googlesource.com/chromium/src/+/refs/tags/154.0.8037.92/build/config/compiler/BUILD.gn#2374) "exceptions are disallowed in Google code"; Android's Soong switches them off because ["Google C++ style does not allow exceptions"](https://android.googlesource.com/platform/build/soong/+/refs/tags/android-17.0.0_r1/cc/config/global.go#141). Underneath is the argument that code which branches on an object's dynamic type is usually a missing virtual function. HotSpot's style guide makes the same case in nearly the same words.

What I find useful about the flag is that the compiler enforces part of that policy. In these builds, the compiler rejects a `dynamic_cast` downcast. In code that can run in a signal handler or during a garbage collection pause, I'd rather catch that at build time.

## Mixing object files

In one test the application, built with `-frtti`, derived a class from a library base built with `-fno-rtti`. The linker needed the base class's typeinfo:

```
ld: dd.o:(.data.rel.ro._ZTI2D2[typeinfo for D2]+0x10):
    undefined reference to `typeinfo for Base'
collect2: error: ld returned 1 exit status
```

In the other direction, the application called `typeid(*p)` on an object constructed by the library. This time the linker had no complaints:

```
$ g++ lib_nortti.o app_rtti.o -o app_n     # links successfully, no diagnostic
$ ./app_n
vptr[-1] (typeinfo slot) = (nil)
about to call typeid...
Segmentation fault (core dumped)
```

The application gets the typeinfo pointer through the vtable, so there's no missing symbol for the linker to report. The pointer was null, and the program crashed when it tried to read the type's name.

I tried `dynamic_cast` too. With an out-of-line key function I got a link error. With all the virtual functions inline, the program linked and crashed.

I added a function to the application that also constructs a `Derived`. Now both object files emitted its vtable. With GCC 14.3.0 the linker kept the first copy, so I could make the crash disappear just by swapping the two files on the link line:

```bash
g++ lib_inline.o app_both.o -o lib_first   # null typeinfo, dynamic_cast crashes
g++ app_both.o lib_inline.o -o app_first   # dynamic_cast succeeds
```

The order that worked is still an unsupported mix, and I only tested it with these two small classes and one toolchain. The source is `app_both.cpp` in the companion repo, and `make mixing` runs both orders.

Then there is the standard library. libstdc++ and libc++ both remove `std::any::type()` and `std::function::target_type()` under `-fno-rtti`, which at least fails loudly. `std::get_deleter` is where they part ways: libc++ removes it, while libstdc++ keeps it and [returns null unconditionally](https://gcc.gnu.org/git/?p=gcc.git;a=blob;f=libstdc%2B%2B-v3/include/bits/shared_ptr.h;hb=releases/gcc-15.2.0#l96). Code that compiles under both flags quietly behaves differently.

Sanitizers notice too. With `-fsanitize=undefined`, GCC 15.2.0 and Clang 22.1.4 both silently drop the `vptr` check, which needs the typeinfo you just deleted. Clang 22.1.4 rejects an explicit `-fsanitize=vptr`; GCC 15.2.0 drops even that without a word. Chromium [turns RTTI back on](https://chromium.googlesource.com/chromium/src/+/refs/tags/154.0.8037.92/build/config/compiler/BUILD.gn#75) for several sanitizer builds, and Firefox re-enables it for one directory because ["ICU requires RTTI"](https://github.com/mozilla-firefox/firefox/blob/FIREFOX_157_0_RELEASE/config/external/icu/defs.mozbuild#L39-L41).

If you already avoid `dynamic_cast` and `typeid` and control the whole link (or will document the contract), the flag is a reasonable thing to adopt. Disabling exceptions is a separate decision, even though many projects do both. If you ship polymorphic types to consumers you don't control, or your only reason is size, I'd leave it alone.

## Impact: Size, Load Time, Build Time

I counted vtable and typeinfo symbols in a stock OpenJDK 17.0.0.1 `libjvm.so`:

```
_ZTV (vtables)     3157
_ZTI (typeinfo)      10        <- 315:1
```

All ten survivors are libsupc++ and libstdc++ internals: `__class_type_info`, `std::bad_exception`, `__forced_unwind`. None of them belongs to a HotSpot class, although the library has roughly 3,000 vtable symbols.

To estimate the cost of the missing type information, I modelled a library on HotSpot's `BarrierSet` hierarchy. I generated 1,800 polymorphic classes under one shared root and built it three ways with GCC 11.4.0 to separate the effects of the two flags:

| metric | `-frtti` | `-fno-rtti` | `+ -fno-exceptions` |
|---|---:|---:|---:|
| file size (bytes) | 2,747,984 | 2,160,928 (-21.4%) | 2,082,856 (-24.2%) |
| dynamic relocations | 16,219 | 9,016 (-44.4%) | 9,014 (-44.4%) |
| `.rodata`, whole section (bytes) | 159,628 | 44,716 (-72.0%) | 44,716 |
| `.data.rel.ro`, whole section (bytes) | 144,072 | 100,856 (-30.0%) | 100,856 |
| `.gcc_except_table` (bytes) | 23,656 | 23,656 (0%) | 0 (-100%) |
| `_ZTI` symbols | 1,801 | 0 | 0 |
| build wall time, best of 5 | 2.89 s | 2.79 s (-3%) | 1.48 s (-49%) |
| compile CPU, the 20 class files | 15.32 s | 14.72 s (-4%) | 14.65 s (-4%) |
| compile CPU, the factory file | 2.45 s | 2.45 s (0%) | 1.15 s (-53%) |

At `-j64` the build waited for one file: the factory with 1,800 `new` expressions. With exceptions enabled, each one needs cleanup code to release the allocation if the constructor throws. Disabling exceptions removed those cleanups and cut the factory's compile CPU time from 2.45 s to 1.15 s.

Disabling RTTI saved 4 percent of the CPU time in the twenty files that defined the classes. The factory was still compiling when those files finished, so the build finished only about 3 percent sooner. Roughly half of that came from a faster link.

The 7,203 vanished relocations come to four per class: the vtable's typeinfo slot, the `_ZTI` object's own vptr, its `__name` pointer and its `__base_type` pointer. That is 1,800 times four, plus three for the root, whose `_ZTI` has no base to point at. Averaged over this hierarchy, the savings were:

```
_ZTS name strings   (.rodata)       63.8 B/class
_ZTI objects        (.data.rel.ro)  24.0 B/class
dynamic relocations (.rela.dyn)     96.0 B/class   (4.00 relocs/class)
                                   -----------------
                                   183.8 B/class
```

The relocation records took more space than the typeinfo objects. The loader writes the resolved addresses into `.data.rel.ro`, where several writes can dirty the same page. Private-dirty memory fell from 148 KB to 104 KB (30 percent). `dlopen` took 34 percent less time, down from 143 to 95 microseconds, and a second run agreed. I'd be cautious about attributing that to relocations alone. With Clang 22.1.4, [removing the null slot]({% post_url 2026-09-02-what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti %}#whats-coming) cut load time by 4 to 5 percent without removing a single relocation.

Almost every method in my synthetic library just returns a number. In `libjvm.so` there's considerably more code per class. Applying the same average to 3,157 vtables gives about 580 KB on a 21.7 MiB binary, roughly 2.5 percent. That counts only the names, typeinfo objects and relocation records, which make up about 331,000 of the 587,056 bytes saved in the synthetic library. I haven't built HotSpot both ways to check it.

I used [the companion repo](https://github.com/Shubhankar-Gambhir/fno-rtti-bench) for the probes and [the cast benchmarks]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}).

---

Companion repo: [github.com/Shubhankar-Gambhir/fno-rtti-bench](https://github.com/Shubhankar-Gambhir/fno-rtti-bench/tree/ea9faa93009dee6011fd7e05f4075681c8ce1c06) (commit `ea9faa9`)

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake), single-threaded and pinned to one core.
Compilers: GCC 9.5.0, 10.4.0, 11.4.0, 12.4.0, 13.4.0, 14.3.0, 15.2.0 and Clang 22.1.4 with libc++ 22.1.4, all from conda-forge via micromamba. Flags: the 1,800-class library uses `-O2 -DNDEBUG -fPIC -fvisibility=hidden`, plus the RTTI and exception flags shown in the table. The small probes use `-O1` or `-O2`.
Methodology: size and relocation figures are static ELF accounting and exactly reproducible. Build wall time includes the link and is best of 5 at `-j64`; the compile CPU rows are user CPU time for compiling each group of files serially, median of 5. `dlopen` figures are medians over five passes of 400 loads each, alternating between the builds, with the libraries on a local XFS disk and written back with `sync` first. Private-dirty pages are read from `/proc/self/smaps` after the final load. The size, build and load table is `make scale`; the construct matrix is `make constructs`.
JVM figures come from a stock OpenJDK 17.0.0.1 build (`nm -a`, `readelf -rW`); `make jvm` runs the same census against any JDK you point it at.

**Next:** [What dynamic_cast Costs, and Which Runtime Decides]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %})
