# Stress tests

Three programs that try to break the engine and the venue: hostile input, exhausted pools, and
more threads than cores. They check invariants and agreement between independent copies of the
state, not worked examples. Those are in `tests/`.

| File | What it attacks |
| --- | --- |
| `fuzz_venue.cpp` | libFuzzer target. One byte picks a surface (engine, client sessions, wire bytes, journal file, snapshot file), the rest is its input. The public feed, a late joiner and a replay must all agree with the live engine |
| `stress_threads.cpp` | 32 or more threads on the rings, the merging sequencer, the shards and the journal lock, plus full pools, mass kills and a peer that never lets the reader drain |
| `bench_scale.cpp` | Google Benchmark, 10 to 10,000,000 elements, with allocations and worst-case latency beside the time |

## Install

On Ubuntu 24.04 (Linux or WSL):

```sh
sudo apt-get update
sudo apt-get install -y g++ clang-18 libclang-rt-18-dev libbenchmark-dev
```

## Run

```sh
make stress-asan                       # threads, AddressSanitizer + UndefinedBehaviorSanitizer
make stress-tsan STRESS_THREADS=64     # threads, ThreadSanitizer
make fuzz STRESS_CLANG=clang++-18 FUZZ_SECONDS=600 FUZZ_JOBS=4
make bench-scale                       # every size; needs about 5 GB of memory
make bench-scale SCALE_FILTER='Kill.*/(1000|100000)/'
```

Each exits non-zero on a failure. CI runs all four on every pull request, with the benchmarks
stopped at 100,000 elements.

## The same thing by hand

From the top of the repository:

```sh
SRC="src/matching_engine.cpp src/platform_linux.cpp"
CHECKED="-std=c++20 -Wall -Wextra -Wpedantic -Iinclude -I. -g -O1 -fno-omit-frame-pointer -DPX_DEBUG=1 -D_GLIBCXX_ASSERTIONS"

# 1. the fuzzer: clang only, with ASan and UBSan
clang++-18 $CHECKED -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all \
    stress/fuzz_venue.cpp $SRC -o fuzz_venue
mkdir -p corpus
UBSAN_OPTIONS=print_stacktrace=1 ./fuzz_venue -max_total_time=600 -max_len=4096 -jobs=4 -workers=4 corpus
./fuzz_venue crash-<hash>              # replay one failing input

# 2. the threads: ASan + UBSan, then TSan (the two cannot share a build). clang++-18 also works
g++ $CHECKED -fsanitize=address,undefined -fno-sanitize-recover=all \
    stress/stress_threads.cpp $SRC -o threads_asan -pthread
UBSAN_OPTIONS=print_stacktrace=1 ./threads_asan 32 1
g++ $CHECKED -fsanitize=thread stress/stress_threads.cpp $SRC -o threads_tsan -pthread
TSAN_OPTIONS=halt_on_error=1 ./threads_tsan 32 1       # THREADS SCALE [SCENARIO]

# 3. the benchmarks: optimised, no sanitizer
g++ -std=c++20 -O3 -march=native -flto -DNDEBUG -fno-tree-loop-distribute-patterns -ffp-contract=off \
    -Iinclude -I. stress/bench_scale.cpp $SRC -o bench_scale -lbenchmark -pthread
./bench_scale --benchmark_counters_tabular=true
```

If ThreadSanitizer stops with `unexpected memory mapping`, the kernel randomises addresses more
than it supports: `sudo sysctl vm.mmap_rnd_bits=28`.

## What they found first

Fixed, each with a test in `tests/`:

- **Two writers creating one journal could wipe it.** The loser truncated the file before it
  asked for the lock. (`stress_threads`, journal)
- **A market order under a price collar could be refused as badly priced**, when the collar was
  not a whole number of ticks or the last trade was closer to zero than the collar.
- **An unknown `side` byte sent straight to the engine corrupted the book.** The venue already
  refused it. (`fuzz_venue`)
- **Signed overflow** on a market order carrying the lowest possible price. (`fuzz_venue`)
- **The wire reader grew without bound** for a peer whose reads always ended mid-message. The
  test for this one is the `memory` scenario here.

Not fixed, because each is a trade-off to choose. Measured on a shared 4-core virtual machine,
so read the growth and not the numbers:

| Path | Small | Large | Why |
| --- | --- | --- | --- |
| Killing an owner with one order | 0.5 µs, 10 resting | 402 ms, 10,000,000 resting | `of_owner` scans every resting order |
| Cancel and replace, ids chosen to collide | 0.09 µs, 10 ids | 26 µs, 10,000 ids | the id map's hash is fixed and can be run backwards |
| An order at the worst of n price levels | 0.09 µs, 10 levels | 23 ms, 10,000,000 levels | the level index is a sorted array that shifts |
| Replaying a journal | 2 µs, 10 records | 3.3 s and a 3.2 GB block, 10,000,000 records | the whole journal is read and decoded before the first command runs |
