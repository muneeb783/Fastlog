# fastlog

A low-latency logging library, built in measured stages. The hot path defers
all formatting and I/O to a background thread through a lock-free ring
buffer; the goal is a log call in the tens of nanoseconds with a flat tail.

## Results

Latency of a single log call (int + double + int payload), 1M samples.
Reported numbers from a pinned core on Linux; table filled in per stage.

| Stage | Contender        | p50 | p99 | p99.9 | Key idea |
|-------|------------------|-----|-----|-------|----------|
| 1     | fprintf          |     |     |       | baseline |
| 1     | spdlog           |     |     |       | baseline |
| 2     | fastlog (mutex)  |     |     |       | background thread owns formatting + I/O |
| 3     | fastlog (SPSC)   |     |     |       | lock-free ring buffer, acquire/release |
| 4     | fastlog (binary) |     |     |       | deferred formatting, binary records |
| 5     | fastlog (final)  |     |     |       | thread_local buffers, no false sharing |

The `noop` contender measures the harness floor (two clock reads); subtract
it mentally from everything else.

## Build & run

```sh
cmake -B build
cmake --build build -j
./build/bench            # all contenders
./build/bench spdlog     # just one
```

spdlog is fetched automatically by CMake (baseline contender only — fastlog
itself has no dependencies).

## Benchmarking hygiene

- Report numbers from an idle Linux box, pinned: `taskset -c 2 ./build/bench`.
- Percentiles over averages, always. The tail is the product.
- Logs land in `bench_logs/` — sanity-check them after a run; a logger that
  writes garbage fast is not a logger.

## Roadmap

1. **Harness + baselines** — histogram, fprintf and spdlog measured. (this stage)
2. **Mutex logger** — producer/consumer split; formatting still on hot path.
3. **SPSC ring buffer** — the lock-free core: atomics, memory ordering.
4. **Deferred formatting** — binary records + format-string pointers.
5. **Multi-producer** — `thread_local` rings, `alignas(64)`, false-sharing chart.
6. **Polish** — TSC timestamps, string args, drop counter, README plots.
