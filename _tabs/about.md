---
# the default layout is 'page'
icon: fas fa-info-circle
order: 4
---

I'm Shubhankar Gambhir, a JVM engineer at [Azul Systems](https://www.azul.com/). I spend most of my day writing C++ for Zing, a fork of OpenJDK's HotSpot.

How do you let users pick a garbage collector at startup and still specialize the code for each collector at compile time? I gave [talks at C++ Online 2026 and CppCon 2026]({% link _tabs/speaking.md %}) about HotSpot's answer. Benchmarking four ways to do it sent me chasing [a 0.48 ns difference]({% post_url 2026-06-10-the-048-ns-ghost-how-code-alignment-broke-our-dispatch-benchmarks %}) that came down to where the linker put a function.

Sometimes the benchmark comes first. One of my C++ queue benchmarks [used 64.6 GB of memory in 38 seconds]({% post_url 2026-09-22-the-backlog-what-falling-behind-costs-an-unbounded-queue %}). I went through five years of OpenJDK reviews to see [what HotSpot does when its log writer falls behind]({% post_url 2026-11-12-pick-two-what-your-queue-does-when-the-consumer-falls-behind %}).

[Start here]({% link _tabs/start-here.md %}) for reading suggestions and the full archive.

## Benchmarks you can run

- [cpp-dispatch-benchmark](https://github.com/Shubhankar-Gambhir/cpp-dispatch-benchmark): Compare four dispatch mechanisms or move a single function across a cache line to isolate the cost of code placement.
- [concurrent-data-structures-cpp](https://github.com/Shubhankar-Gambhir/concurrent-data-structures-cpp): Vary the number of producers and consumers, then see what changes when each item grows from 8 bytes to 4 KB.
- [fno-rtti-bench](https://github.com/Shubhankar-Gambhir/fno-rtti-bench): Inspect what disappears from a binary built with `-fno-rtti` and compare `dynamic_cast` across C++ runtimes.

## Selected work

- [GCC PR 129539](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=129539): I reported and bisected a regression where GCC 15.2.0 missed a chance to turn `i % 64` into `i & 63` for a non-negative loop counter.
- **Breaking PCB-Chain: A Side Channel Assisted Attack on IoT-Friendly Blockchain Mining**, S. Gambhir, V. Mishra, U. Chatterjee et al., Springer, 2025
- **Bitcoin Core**: test infrastructure improvements ([#23052](https://github.com/bitcoin/bitcoin/pull/23052), [#22641](https://github.com/bitcoin/bitcoin/pull/22641)), merged 2021

## Elsewhere

- [GitHub](https://github.com/Shubhankar-Gambhir)
- [LinkedIn](https://www.linkedin.com/in/shubhankar-gambhir-a5b89a1b5/)
