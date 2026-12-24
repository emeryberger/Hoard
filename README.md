
[The Hoard Memory Allocator](http://www.hoard.org)
--------------------------

by [Emery Berger](http://www.emeryberger.org)

The Hoard memory allocator is a fast, scalable, and memory-efficient
memory allocator that works on a range of platforms, including Linux,
Mac OS X, and Windows.

Hoard is a drop-in replacement for malloc that can dramatically
improve application performance, especially for multithreaded programs
running on multiprocessors and multicore CPUs. No source code changes
necessary: just link it in or set one environment variable (see
[Building Hoard](#building-hoard-unixmac), below).

![Downloads](https://img.shields.io/github/downloads/emeryberger/Hoard/total)

Press
-----

*   "If you'll be running on multiprocessor machines, ... use Emery
Berger's excellent Hoard multiprocessor memory management code. It's a
drop-in replacement for the C and C++ memory routines and is very fast
on multiprocessor machines."

    * [Debugging Applications for Microsoft .NET and Microsoft Windows, Microsoft Press](http://www.microsoft.com/mspress/books/5822.aspx)

*   "(To improve scalability), consider an open source alternative such as
the Hoard Memory Manager..."

    * [Windows System Programming, Addison-Wesley](http://www.amazon.com/Windows-Programming-Addison-Wesley-Microsoft-Technology/dp/0321657748/)

*   "Hoard dramatically improves program performance through its more
efficient use of memory. Moreover, Hoard has provably bounded memory
blowup and low synchronization costs."

    * [Principles of Parallel Programming, Addison-Wesley](http://www.amazon.com/Principles-Parallel-Programming-Calvin-Lin/dp/0321487907/)

Users
-----

Companies using Hoard in their products and servers include AOL,
British Telecom, Blue Vector, Business Objects (formerly Crystal
Decisions), Cisco, Credit Suisse, Entrust, InfoVista, Kamakura,
Novell, Oktal SE, OpenText, OpenWave Systems (for their Typhoon and
Twister servers), Pervasive Software, Plath GmbH, Quest Software,
Reuters, Royal Bank of Canada, SAP, Sonus Networks, Tata
Communications, and Verite Group.

Open source projects using Hoard include the [Asterisk Open Source
Telephony Project](https://www.asterisk.org/), Bayonne GNU telephony server, the Cilk parallel
programming language, the GNU Common C++ system, the OpenFOAM
computational fluid dynamics toolkit, and the SafeSquid web proxy.

Hoard is now a standard compiler option for the Standard Performance
Evaluation Corporation's CPU2006 benchmark suite for the Intel and
Open64 compilers.

Licensing
---------

Hoard has now been released under the widely-used and permissive
Apache license, version 2.0.


Why Hoard?
----------

There are a number of problems with existing memory allocators that
make Hoard a better choice.

### Contention ###


Multithreaded programs often do not scale because the heap is a
bottleneck. When multiple threads simultaneously allocate or
deallocate memory from the allocator, the allocator will serialize
them. Programs making intensive use of the allocator actually slow
down as the number of processors increases. Your program may be
allocation-intensive without you realizing it, for instance, if your
program makes many calls to the C++ Standard Template Library (STL). Hoard eliminates this bottleneck.

### False Sharing ###

System-provided memory allocators can cause insidious problems for multithreaded code. They can
lead to a phenomenon known as "false sharing": threads on different CPUs
can end up with memory in the same cache line, or chunk of
memory. Accessing these falsely-shared cache lines is hundreds of
times slower than accessing unshared cache lines. Hoard is designed to prevent false sharing.

### Blowup ###

Multithreaded programs can also lead the allocator to blowup memory
consumption. This effect can multiply the amount of memory needed to
run your application by the number of CPUs on your machine: four CPUs
could mean that you need four times as much memory. Hoard is guaranteed (provably!) to bound memory consumption.


## Installation

### Homebrew (Mac OS X)

You can use Homebrew to install the current version of Hoard as follows:

    brew tap emeryberger/hoard
    brew install --HEAD emeryberger/hoard/libhoard

This not only installs the Hoard library, but also creates a `hoard` command you can use to run Hoard with anything at the command-line.

    hoard myprogram-goes-here

-------------------------
### Building Hoard from source (Mac OS X, Linux, and Windows WSL2)

On Linux, you may need to first install the appropriate version of `libstdc++-dev` (e.g., `libstdc++-12-dev`):

```bash
   sudo apt install libstdc++-dev
```

Now, to build Hoard from source, do the following:

```bash
    git clone https://github.com/emeryberger/Hoard
    mkdir build && cd build
    cmake ..
    make
```

You can then use Hoard by linking it with your executable, or
by setting the `LD_PRELOAD` environment variable, as in

```bash
    export LD_PRELOAD=/path/to/libhoard.so
```

or, in Mac OS X:

```bash
    export DYLD_INSERT_LIBRARIES=/path/to/libhoard.dylib
```
------------------------
### Building Hoard (Windows)

Hoard uses Microsoft Detours for function interposition on Windows. Detours is automatically downloaded and built by CMake.

```powershell
git clone https://github.com/emeryberger/Hoard
cd Hoard
mkdir build && cd build
cmake ..
cmake --build . --config Release
```

This produces `build\Release\hoard.dll` along with `withdll.exe` and `setdll.exe` tools. Supports x86, x64, ARM, and ARM64 architectures.

#### Using Hoard on Windows

**Important:** Programs must be compiled with `/MD` (dynamic C runtime) for Hoard to intercept allocations. Programs compiled with `/MT` (static C runtime) have allocation functions embedded directly in the executable, which Hoard cannot intercept.

**With unmodified executables (recommended):**

Use `withdll.exe` (built automatically) to inject Hoard into any program at runtime, similar to `LD_PRELOAD` on Linux:

```powershell
build\Release\withdll.exe /d:build\Release\hoard.dll yourapp.exe [args...]
```

**Permanent modification:**

Use `setdll.exe` (built automatically) to modify an executable's import table:

```powershell
# Add Hoard to executable (creates backup as .exe~)
build\Release\setdll.exe /d:build\Release\hoard.dll yourapp.exe

# Remove Hoard from executable
build\Release\setdll.exe /r:hoard.dll yourapp.exe
```

**Linking at build time:**

You can also link Hoard directly into your application:

```powershell
cl /Ox /MD yourapp.cpp /link hoard.lib
```

Benchmarks
----------

The directory `benchmarks/` contains the benchmarks used to evaluate and tune Hoard.

The results below compare Hoard with [mimalloc](https://github.com/microsoft/mimalloc) 3.7.2, [jemalloc](https://github.com/jemalloc/jemalloc) 5.3.0, and glibc 2.34's malloc. They were collected in December 2026 on an AMD EPYC 9R14 (Linux, x86-64), pinned to one 96-core NUMA node. Each value is the median of 3 interleaved runs. The raw data is in [`doc/bench_results.json`](doc/bench_results.json). To regenerate it, run [`doc/run_benchmarks.py`](doc/run_benchmarks.py) and then [`doc/plot_benchmarks.py`](doc/plot_benchmarks.py).

### Summary

Each benchmark below runs at a fixed configuration. The bars show each allocator's time and peak memory relative to Hoard (the green line); a bar to the right of the line means Hoard did better.

<img src="doc/bench_summary.png" alt="Time and peak memory of mimalloc, jemalloc and glibc relative to Hoard" width="720">

- **Hoard is much faster** on:
  - remote-free-heavy and server-style workloads: rptest is 2.9x faster than mimalloc and 15x faster than jemalloc; prodcons-16 is 1.4x faster than mimalloc;
  - large objects: malloc_large is 4.6x faster than mimalloc and 6x faster than jemalloc;
  - threadtest (see below).
- **Close to mimalloc** (within about 10%): larson, sh6bench, sh8bench, xmalloc and mstress.
- **Slower than mimalloc:**
  - linux-scalability (0.6x);
  - cfrac (0.84x);
  - cache-thrash, where all times are under 10 ms.
- **Memory:**
  - Hoard uses less memory than mimalloc on alloc_test (24x less), prodcons-wide (4x) and threadtest (3x).
  - It uses more than jemalloc and glibc on small-object churn (sh8bench, xmalloc, mstress), where they return memory more aggressively.

### threadtest (per-thread malloc/free throughput)

Each thread allocates and frees its own share of a fixed amount of work.

Hoard is fastest at every thread count:
- 1.4–1.8x faster than mimalloc at 2–32 threads, and 1.06–1.15x at 1, 64 and 96 threads;
- 2–3x faster than jemalloc and glibc.

<img src="doc/bench_threadtest.png" alt="threadtest time and peak memory vs threads" width="720">

### Larson (server workload with objects passed between threads)

These runs use mimalloc-bench's parameters (`larson 5 8 1000 5000 100 4141 T`). With objects of 8–1000 bytes spread over many size classes, mimalloc leads:
- Hoard reaches 0.72x mimalloc's throughput at 1 thread and 0.80–0.88x from 2 to 96 threads.
- Hoard beats glibc throughout, and beats jemalloc from 64 threads up.
- Hoard is at parity with mimalloc on the narrower configuration in the summary (`larson-8t`).

<img src="doc/bench_larson.png" alt="Larson throughput and peak memory vs threads" width="720">

### linux-scalability (bulk allocation of 8-byte objects)

Each thread allocates 5 million 8-byte objects, then frees them all.
- **Speed:** mimalloc is fastest. Hoard is 1.2–1.5x faster than jemalloc up to 16 threads and about even with it at 64–96 threads.
- **Memory:** jemalloc and mimalloc use less because they hand out 8-byte blocks. Hoard's smallest block is 16 bytes, so that every pointer is 16-byte aligned, as glibc, musl and macOS guarantee.

<img src="doc/bench_linuxscal.png" alt="linux-scalability time and peak memory vs threads" width="720">


Technical Information
---------------------

Hoard has changed quite a bit over the years, but for technical details of the first version of Hoard, read [Hoard: A
Scalable Memory Allocator for Multithreaded Applications](http://dl.acm.org/citation.cfm?id=379232),
by Emery D. Berger, Kathryn S. McKinley, Robert D. Blumofe, and Paul
R. Wilson. The Ninth International Conference on Architectural Support
for Programming Languages and Operating Systems
(ASPLOS-IX). Cambridge, MA, November 2000.

