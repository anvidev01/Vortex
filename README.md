# Vortex

A fault-tolerant, zero-allocation matching engine in C++20.

Header-only, no dependencies. The hot path makes no syscall, no allocation, and
takes no lock. Built in the phase order described in the roadmap, where each
phase is finished when its gate produces evidence — not when the code compiles.

```
include/vortex/
  platform.hpp        cache geometry, spin hint, timestamp counter
  types.hpp           Price (integer ticks), Qty, OrderRef, Side
  book.hpp            P1  cache-aligned book, two-tier occupancy bitmap
  pool.hpp            P2  fixed-capacity pool, intrusive freelist, generation tags
  spsc.hpp            P3  wait-free SPSC ring, cached peer indices
  seqlock.hpp         P3  single-writer quote publication
  wire.hpp            P4  binary decode/encode, no casts, no copies
  ingress_uring.hpp   P4  io_uring multishot receive  (Linux only)
```

## Build

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
cd build && ctest --output-on-failure
./build/vortex_bench
```

Sanitizer builds are gate artifacts, not extras:

```sh
cmake --build build --target vortex_tests_tsan && ./build/vortex_tests_tsan
cmake --build build --target vortex_tests_asan && ./build/vortex_tests_asan
```

## Phase status

| Phase | Deliverable | Gate | Status |
|---|---|---|---|
| 00 | Tuned host | isolcpus / nohz_full / C-states / hugepages | **not started** — dev box is macOS |
| 01 | Book layout, bitmap BBO | working set vs L2; `perf c2c` clean; `objdump` of `best()` | **passing** (footprint + differential test); `perf c2c` pending Linux |
| 02 | Fixed-capacity pool | replay under aborting `operator new`; flat minor faults | **passing** (lifetime + churn tests); fault gate pending Linux |
| 03 | SPSC ring, seqlock | TSan clean on x86-64 **and** AArch64; p99.9 < 200 ns | **passing** — TSan/ASan/UBSan clean, natively on AArch64 |
| 04 | io_uring ingress | zero syscalls; zero `RcvbufErrors`; hardware timestamps | **decode passing**, transport **unverified** — needs Linux |
| 05 | Journal, replica, recovery | kill mid-session, replica reaches identical book | **not started** |

## Measured, on the dev box

Apple M4, 128 B cache line, 1 GHz generic timer, `-O2`. No core isolation and no
pinning, so tails here are scheduler noise rather than engine behaviour. These
are a floor to regress against, not target-hardware numbers.

```
best() — BBO from bitmap                0.49 ns
level_index() — price to slot           0.64 ns
book sweep, per level                   0.21 ns
hot working set, both sides           132 KiB

pool acquire + release (LIFO)           4.18 ns
new + delete, same object              13.5  ns   (mean only; tail unbounded)

counters sharing a cache line           5.79 ns   \  3.6x, measured
counters one stride apart               1.62 ns   /

SPSC streamed handoff, batched         30.5  ns
SPSC one-way latency        p50 42 ns · p99 42 ns · p99.9 62 ns
seqlock read, uncontended               0.60 ns
seqlock publish                         1.68 ns
```

## Notes for the target machine

- `std::hardware_destructive_interference_size` reports **64** on this M4, but
  the real line is **128**. `platform.hpp` therefore separates the *layout* line
  size from the *sharing* stride and does not trust the standard constant.
- Development on AArch64 is deliberate. x86-64's total store order hides a
  missing acquire/release completely; this machine does not, so the Phase 3
  memory-ordering gate runs natively on every build.
- `ingress_uring.hpp` has never been compiled. Treat it as a design, not code,
  until it builds and passes its gate on the Linux target.
