---
title: "Life After -fno-rtti: How OpenJDK Gets By Without RTTI"
date: 2026-09-02
last_modified_at: 2026-12-31
categories: [C++, Performance]
tags: [rtti, dynamic-cast, typeid, vtable, abi, openjdk, hotspot, llvm, clang, reflection, relocations]
description: >-
  OpenJDK's HotSpot JVM avoids C++ RTTI on Linux. When engineers tried disabling it
  on Windows, the JVM's debugger started identifying objects as the wrong classes.
image:
  path: /assets/img/og/what-comes-after-fno-rtti-and-how-openjdk-lives-without-rtti.png
  alt: "Life After -fno-rtti: How OpenJDK Gets By Without RTTI"
  hero: false
---

In 2023, an attempt to save at least a megabyte in OpenJDK's Windows JVM broke its debugger.

The proposed change was to disable C++ run-time type information (RTTI) in HotSpot, the virtual machine inside OpenJDK. The Linux build already did that. In the test build, the Serviceability Agent, HotSpot's out-of-process debugger, started reporting `JavaThread` objects as `NotificationThread` objects.

## Two classes, one vtable address

The Serviceability Agent reads another process's memory. To work out which C++ class an object belongs to, it looks up the address of its virtual function table.

`NotificationThread` derives from `JavaThread` without overriding any virtual functions. In the Windows build with RTTI, each table also pointed to a distinct RTTI record. Without those pointers the tables were identical, so the linker folded them together. The debugger now had one address for two classes. A test found the same problem with `InstanceKlass` and `InstanceClassLoaderKlass`.

The Microsoft compiler flags didn't include `/GR-`. As David Holmes put it in [JDK-8302817](https://bugs.openjdk.org/browse/JDK-8302817):

> We have been lucky that RTTI was unintentionally left on for Windows builds, and that it did in fact cause vtables to be unique.

The report said disabling RTTI "will reduce the binary size for Hotspot by at least 1 MB". It was closed as Won't Fix because "reducing the size of jvm.dll is not worth the risk of breaking SA". The proposed build change, [JDK-8303166](https://bugs.openjdk.org/browse/JDK-8303166), was closed too. The style guide says RTTI "is disabled by the build configuration for some platforms".

There's a related distinction in [the cast benchmarks]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}). The libc++ implementation I tested compares `type_info` addresses. Clang's optimization for a `final` class compares vtable addresses. The debugger depended on the latter being distinct even for classes with identical virtual functions.

## How HotSpot checks types
{: #openjdk-and-everyone-else }

For the Linux build, the JVM flags are in [`make/autoconf/flags-cflags.m4`](https://github.com/openjdk/jdk/blob/jdk-17%2B35/make/autoconf/flags-cflags.m4#L448-L452), identical in [JDK 25](https://github.com/openjdk/jdk/blob/jdk-25%2B36/make/autoconf/flags-cflags.m4#L524-L528):

```
TOOLCHAIN_CFLAGS_JVM="-pipe -fno-rtti -fno-exceptions \
    -fvisibility=hidden -fno-strict-aliasing -fno-omit-frame-pointer"
```

These flags apply only to HotSpot. The other native libraries use `TOOLCHAIN_CFLAGS_JDK` instead. In a stock OpenJDK 17.0.0.1 build I found no typeinfo for HotSpot's own classes in `libjvm.so`, but `libjimage.so` had it for `ZipDecompressor`, `ImageDecompressor` and `Endian`. JDK 17's AIX compiler used `-qnortti -qnoeh` for the JVM.

The [HotSpot style guide](https://github.com/openjdk/jdk/blob/jdk-25%2B36/doc/hotspot-style.md#L471-L481) explains the preference for virtual functions:

> Other than to implement exceptions (which HotSpot doesn't use), most potential uses of RTTI are better done via virtual functions. Some of the remainder can be replaced by bespoke mechanisms. The cost of the additional runtime data structures needed to support RTTI are deemed not worthwhile, given the alternatives.

A word search of `src/hotspot` at the `jdk-17+35` and `jdk-25+36` tags found no occurrences of `dynamic_cast` or `typeid`. What HotSpot uses instead depends on the question the caller needs to answer.

### When an enum is enough

`CollectedHeap` exposes a `kind()` enum. If the caller already knows which heap it has, `named_heap<T>()` checks that assumption with an assertion before a `static_cast`. Since [JDK-8283574](https://bugs.openjdk.org/browse/JDK-8283574) in JDK 19, HotSpot also uses a `KlassKind` field to distinguish the C++ classes that represent Java class metadata.

### Checking several levels of a hierarchy

The garbage collector's `BarrierSet` hierarchy uses [`FakeRttiSupport`](https://github.com/openjdk/jdk/blob/jdk-25%2B36/src/hotspot/share/utilities/fakeRttiSupport.hpp#L31-L52), added in JDK 9 with [JDK-8069016](https://bugs.openjdk.org/browse/JDK-8069016). Each object carries bits for its concrete class and its ancestors. In [the C++ example]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %}), that's how a `Square` can answer yes to both “Are you a rectangle?” and “Are you a polygon?” HotSpot's `barrier_set_cast<T>()` uses the same assertion followed by `static_cast` as `shape_cast<T>()`.

### Fitting 132 classes into 32 bits

C2, HotSpot's optimizing compiler, represents operations as nodes in a graph. In JDK 25, [`node.hpp`](https://github.com/openjdk/jdk/blob/jdk-25%2B36/src/hotspot/share/opto/node.hpp#L883-L1027) uses `DEFINE_CLASS_QUERY` to generate `is_X()`, `as_X()` and `isa_X()` for 132 node classes. One bit per class would exhaust a 64-bit word before it covered half of them.

Instead, each class ID encodes a path down the inheritance tree. A subclass extends its parent's bit pattern. To check whether a node belongs to a branch, `is_X()` masks off the extra bits and compares what remains with the parent's pattern. All 132 classes fit in 32 bits.

## What other C++ projects use

| project | where RTTI goes off | exceptions too? | what replaces `dynamic_cast` | notes |
|---|---|---|---|---|
| Chromium 154, and V8 through it | [`config("no_rtti")`](https://chromium.googlesource.com/chromium/src/+/refs/tags/154.0.8037.92/build/config/compiler/BUILD.gn#2310), a default config | yes | Blink's [`IsA<T>`/`To<T>`/`DynamicTo<T>`](https://chromium.googlesource.com/chromium/src/+/refs/tags/154.0.8037.92/third_party/blink/renderer/platform/wtf/casting.h#16); V8's [`Is<T>`/`Cast<T>`](https://github.com/v8/v8/blob/15.4.80.19/src/objects/casting.h#L148) | `use_rtti` turns it back on for CFI-diagnostic and UBSan-vptr builds |
| Firefox 157 | [`toolchain.configure`](https://github.com/mozilla-firefox/firefox/blob/FIREFOX_157_0_RELEASE/build/moz.configure/toolchain.configure#L3755-L3767) | yes | `IsElement()`/`AsElement()`, [`FromNode()`](https://github.com/mozilla-firefox/firefox/blob/FIREFOX_157_0_RELEASE/dom/base/nsINode.h#L662) | `--enable-cpp-rtti` for debugging; [ICU is built with `-frtti`](https://github.com/mozilla-firefox/firefox/blob/FIREFOX_157_0_RELEASE/config/external/icu/defs.mozbuild#L39-L41) |
| LLVM 22.1.4 | [`LLVM_ENABLE_RTTI`, default `OFF`](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.4/llvm/cmake/modules/HandleLLVMOptions.cmake#L1174-L1179) | yes | [`isa<>`/`cast<>`/`dyn_cast<>`](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.4/llvm/include/llvm/Support/Casting.h#L547) | enabling exceptions without RTTI is a configure error |
| Android 17 platform | Soong, [per module](https://android.googlesource.com/platform/build/soong/+/refs/tags/android-17.0.0_r1/cc/compiler.go#605) | yes | Binder's [`interface_cast<I>()`](https://android.googlesource.com/platform/frameworks/native/+/refs/tags/android-17.0.0_r1/libs/binder/include/binder/IInterface.h#47) | `rtti: true` per module |
| WebKit (WPE 2.54.0) | [`WebKitCompilerFlags.cmake`](https://github.com/WebKit/WebKit/blob/wpewebkit-2.54.0/Source/cmake/WebKitCompilerFlags.cmake#L199-L204) | yes | [`is<>`/`downcast<>`/`dynamicDowncast<>`](https://github.com/WebKit/WebKit/blob/wpewebkit-2.54.0/Source/WTF/wtf/TypeCasts.h#L59) | not applied to clang-cl builds |
| Fuchsia | [`no_rtti`](https://fuchsia.googlesource.com/fuchsia/+/ef4ddc72d3f889705a15e24d9a7d24d0bc09568a/build/config/BUILD.gn#383), a default config | yes | the kernel's [`DownCastDispatcher<T>()`](https://fuchsia.googlesource.com/fuchsia/+/ef4ddc72d3f889705a15e24d9a7d24d0bc09568a/zircon/kernel/object/include/object/dispatcher.h#620) | the kernel also omits the vtable slot |
| Qt 6.12, the exception | not disabled | n/a | [`qobject_cast`](https://github.com/qt/qtbase/blob/v6.12.0/src/corelib/kernel/qobject.h#L432), via moc's `QMetaObject` | user code can opt out with `CONFIG+=rtti_off` |

Every project in this table that disables RTTI also disables exceptions in those builds. Several turn RTTI back on for particular dependencies or tools, including ICU and sanitizers. The Android NDK even differs by build system: [ndk-build defaults to `-fno-rtti`](https://developer.android.com/ndk/guides/cpp-support#rtti) while CMake builds leave RTTI on.

Google's style guide says ["Do not hand-implement an RTTI-like workaround. The arguments against RTTI apply just as much to workarounds like class hierarchies with type tags."](https://google.github.io/styleguide/cppguide.html#Run-Time_Type_Information__RTTI_) Chromium, V8, LLVM, WebKit and HotSpot all have their own checked casts.

Qt went the other way. It dropped its Windows `-no-rtti` configure option in 5.9 ["as Qt fails to build under that condition"](https://github.com/qt/qtbase/blob/v5.9.0/dist/changes-5.9.0#L516-L518), and it builds itself with RTTI on. Its own cast, `qobject_cast`, walks moc-generated metadata instead, and [its documentation](https://github.com/qt/qtbase/blob/v6.12.0/src/corelib/kernel/qobject.cpp#L1279-L1282) notes that it "doesn't require RTTI support and it works across dynamic library boundaries".

## Removing the eight-byte slot
{: #whats-coming }

In [The Null Slot: What -fno-rtti Actually Removes]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}), the compiler left a null pointer in the vtable when I disabled RTTI. On this 64-bit target that still costs eight bytes per table.

Clang 18 added `-fexperimental-omit-vtable-rtti` ([f45f1c3585e6](https://github.com/llvm/llvm-project/commit/f45f1c3585e6)), which deletes that slot. It is a front-end-only flag, so you pass it as `-Xclang -fexperimental-omit-vtable-rtti`, and it refuses to run without `-fno-rtti`, with an error message that reads, typo included, "call only be used with -fno-rtti". Omitting the slot changes the ABI. Fuchsia already [uses it for its kernel](https://fuchsia.googlesource.com/fuchsia/+/ef4ddc72d3f889705a15e24d9a7d24d0bc09568a/build/config/BUILD.gn#386).

Relative vtables go further. `-fexperimental-relative-c++-abi-vtables` stores each slot as a 32-bit offset from the vtable instead of a 64-bit absolute pointer, which halves the vtable size on this target and removes most of the library's dynamic relocations. Clang makes it [the default when targeting Fuchsia](https://github.com/llvm/llvm-project/blob/llvmorg-22.1.4/clang/include/clang/Basic/TargetCXXABI.h#L67-L69). Here is what both do to the 1,800-class corpus [behind the size measurements]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}), built with Clang 22.1.4. The last two columns each start from `-fno-rtti` and apply one additional flag:

| metric | `-frtti` | `-fno-rtti` | `+ omit-vtable-rtti` | `+ relative vtables` |
|---|---:|---:|---:|---:|
| file size (bytes) | 2,772,608 | 2,226,512 | 2,210,128 | 1,956,104 |
| dynamic relocations | 16,219 | 9,016 | 9,016 | 11 |
| vtable bytes | 100,856 | 100,856 | 86,448 | 50,428 |
| private-dirty after `dlopen` | 148 KB | 104 KB | 92 KB | 8 KB |
| `dlopen`, median | 144 µs | 93 µs | 88 µs | 28 µs |

Omitting the slot saved eight bytes in each of 1,801 vtables, including the shared root. The null pointers already needed no relocations, so the count stayed at 9,016. The drop in `dlopen` time from 93 to 88 microseconds must have another cause. The smaller vtables also left 12 KB less private-dirty memory, which may be part of it, but I haven't tested that.

Relative vtables brought the relocation count down to 11 and private-dirty memory from 104 KB to 8 KB. `dlopen` time fell from 93 to 28 microseconds. Combining both flags reduced the vtables to 43,224 bytes.

The C++ runtime has to agree on the layout too. When I linked the relative-vtable build against an ordinary libstdc++, the program crashed as soon as it caught a `std::exception&` and called `what()`. My load test avoids that problem because it only loads the library and calls one non-virtual function. It says nothing about whether the library is safe to use with that runtime.

## Can C++26 reflection replace `typeid`?

C++26 adopted static reflection ([P2996](https://wg21.link/P2996)) in June 2025. I tried it with GCC 16.1.0 and `-std=c++26 -freflection -fno-rtti`. Here's the function I used to get the type name from a `Base*` pointing to a `Derived` ([runnable version on Compiler Explorer](https://godbolt.org/z/MnxcGsWsf)):

```cpp
const char* static_name(Base* p) {
  return std::define_static_string(std::meta::display_string_of(^^decltype(*p)));
}
```

With GCC 16.1.0 it returns `Base&`; the exact spelling is up to the implementation. `decltype(*p)` describes the expression at compile time. With RTTI enabled, `typeid(*p)` on the same polymorphic object would identify `Derived`.

Static reflection can give you a type name for logging or help generate enum-to-string tables and serialization code. It can't tell you which subclass you received through a base pointer. Exceptions are a separate problem, because the runtime still uses typeinfo to match `catch` handlers. Two proposals for static exceptions, [P0709](https://wg21.link/P0709) and [P3166](https://wg21.link/P3166), have not been adopted.

## Would I disable RTTI?
{: #a-design-flag-wearing-a-size-flags-clothes }

For `libjvm.so` I estimated a saving of about 2.5 percent by extrapolating from a synthetic library. If I were trying to shrink a binary, I'd try `-ffunction-sections -Wl,--gc-sections` first. That removes functions nothing can reach, so the saving depends on what the library exports. It won't remove typeinfo that's still in use, but it doesn't ask callers to change their RTTI settings or expose them to [a mixing failure that links clean and crashes later]({% post_url 2026-07-28-the-null-slot-what-fno-rtti-actually-removes %}).

If I were shipping a C++ library with public polymorphic types, I'd leave RTTI enabled unless I controlled how its consumers were built. HotSpot's developers control most of the C++ code that uses those types. Even so, one of the consumers they had to account for was a debugger running in another process.

---

Companion repo: [github.com/Shubhankar-Gambhir/fno-rtti-bench](https://github.com/Shubhankar-Gambhir/fno-rtti-bench/tree/ea9faa93009dee6011fd7e05f4075681c8ce1c06) (commit `ea9faa9`)

Hardware: Intel Xeon Gold 6130 @ 2.10 GHz (2x16 cores, Skylake), single-threaded and pinned to one core.
Compilers: Clang 22.1.4 for the vtable experiments, and GCC 11.4.0 for the per-class size rates behind the closing section's two and a half percent, both from conda-forge via micromamba. Flags: `-O2 -DNDEBUG -fPIC -fvisibility=hidden`, plus the vtable flags described above.
Methodology: size and relocation figures are static ELF accounting and exactly reproducible. `dlopen` figures are medians over five passes of 400 loads each, alternating between the builds, with the libraries on a local XFS disk and written back with `sync` first. Private-dirty pages are read from `/proc/self/smaps` after the final load. The Clang vtable and load experiments are `make future`.
JVM figures come from a stock OpenJDK 17.0.0.1 build (`nm -a`, `readelf -rW`); `make jvm` runs the same census against any JDK you point it at. Source citations are pinned to jdk-17+35 and jdk-25+36.

**Previously:** [What dynamic_cast Costs, and Which Runtime Decides]({% post_url 2026-08-13-what-dynamic-cast-costs-and-which-runtime-decides %})
