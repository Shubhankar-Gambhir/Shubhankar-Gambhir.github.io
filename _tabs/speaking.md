---
layout: page
icon: fas fa-microphone
order: 3
title: Speaking
---

I work inside HotSpot, the C++ virtual machine at the heart of OpenJDK, and I translate it in both directions: what its C++ teaches C++ developers, and what its internals mean for Java developers.

## For C++ Developers: Lessons from OpenJDK

HotSpot is over a million lines of C++ that has been tuned for performance for more than 25 years. My C++ talks start from a real problem in that codebase, go deep into the language and the hardware, and end with a pattern you can use in your own systems. No JVM knowledge required.

- **Compile-time polymorphism:** CRTP and template patterns that keep runtime flexibility without paying for virtual dispatch, drawn from OpenJDK's garbage collection barriers
- **Dispatch performance:** virtual calls, function pointers, `std::variant`, and templates compared with real benchmarks and assembly, including when code alignment matters more than the mechanism you pick
- **Concurrency in a production runtime:** lock ranking and the other deadlock-prevention rules HotSpot checks in its debug builds
- **Systems infrastructure:** memory tracking and logging design, and the trade-offs behind them

## For Java Developers: The JVM from the Inside

My Java talks go the other way. They open up HotSpot's source to show how the JVM actually runs your code today, back it up with measurements, and end with what that means for your application.

- **The life of a Java method:** interpretation, profiling, JIT compilation, and deoptimization, and why your service is slow for its first few seconds
- **Garbage collection costs you don't see:** the barriers the JIT inserts into your code, and how your choice of collector changes them
- **Locking under contention:** what the JVM does when your `synchronized` block contends
- **Native memory:** why a container can be OOM-killed while the heap looks healthy

## Past Talks

### Compile-Time Polymorphism for Runtime-Flexible Systems: Lessons from OpenJDK
**CppCon 2026** &#124; Tuesday, September 15, 2026 &#124; Gaylord Rockies, Aurora, Colorado &#124; [Session](https://cppcon2026.sched.com/event/2RT5T/compile-time-polymorphism-for-runtime-flexible-systems-lessons-from-openjdk)

Your system picks a strategy at runtime (a config flag, a command-line argument), and the hot path runs millions of times per second. Virtual dispatch charges you on every call; templates give you the performance but lock the choice in at compile time. This session builds a layered architecture of compile-time patterns that keeps inheritance-style extensibility without paying for a vtable, developing the techniques incrementally against OpenJDK's garbage collection barriers, where each GC algorithm composes a different set of barriers on one of the hottest paths in the JVM. Along the way we weigh the approach against `std::variant`, function pointers, and plain virtual dispatch. No JVM knowledge required.

Slides and recording are pending CppCon's publication schedule; I'll link them here once they're up.

### Zero-Cost Abstractions in Large Systems: Lessons from OpenJDK's Barrier Refactoring
**C++ Online 2026** &#124; [Video](https://www.youtube.com/watch?v=4aMaSaFW5Qo) &#124; [Session](https://cpponline.uk/session/2026/zero-cost-abstractions-in-large-systems/) &#124; [Slides (PDF)](https://cpponline.uk/wp-content/uploads/2026/03/Zero-Cost-Abstractions.pdf)

How large-scale C++ systems balance performance with design flexibility. Using OpenJDK's memory-access barriers as a case study, this talk demonstrates how a declarative, template-driven architecture can maintain runtime adaptability while eliminating abstraction overhead, combining runtime pluggability with compile-time composition across demanding C++ domains.

## Get In Touch

Interested in having me speak at your conference, meetup, or Java User Group? Reach out via [LinkedIn](https://www.linkedin.com/in/shubhankar-gambhir-a5b89a1b5/) or [GitHub](https://github.com/Shubhankar-Gambhir).
