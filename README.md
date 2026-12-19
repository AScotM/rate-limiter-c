# rate-limiter-c 2.0.0

A POSIX C17 rate limiter for Linux. The build produces a reusable static
library and a multithreaded CLI for exercising it. Each instance has one
budget, a FIFO queue and its own mutex. There is no daemon, shared file or
external database. A new CLI invocation starts with full budgets.

## Build and test

On Fedora, Rocky Linux or AlmaLinux, install the compiler and build tools
if needed with `sudo dnf install gcc make`. The library links with pthreads
and libm. Tests use a POSIX shell and grep.

```sh
make -j2
make test
make stress
./rate-limiter --help
```

The previous single main.c is replaced by include/, src/, tests/ and
examples/. Keep these directories beside the Makefile. Run `make clean`
before changing compiler flags. Generated binaries and objects are ignored
by Git.

## Quick experiments

See how three initial tokens are divided among twelve workers. The workload
contains 100 requests in total. With zero timeout, the remaining 97 attempts
should be denied before a fourth token becomes available.

```sh
./rate-limiter --rate 0.001 --capacity 3 --requests 100 --workers 12 --timeout 0
```

Try independent clients, fractional costs and a live terminal display.

```sh
./rate-limiter --clients 4 --workers 8 --requests 400 --rate 20 --dashboard
./rate-limiter --algorithm leaky --weight 0.5 --format json
./rate-limiter --algorithm sliding --rate 20 --capacity 10 --max-events 50
./rate-limiter --format csv > results.csv
./rate-limiter --format prometheus > metrics.prom
```

The default run uses 20 requests, four workers, one client, five tokens per
second, capacity ten, weight one and a five-second timeout per request.
The CLI accepts up to 1,000,000 requests, 256 workers and 1,024 clients.
Requests are assigned round-robin by job index. Threads can reach the same
budget in a different order. Each client gets its own full rate and burst.
Use one client for a global limit across threads.

## Choosing an algorithm

| Mode | Admission rule |
| --- | --- |
| token | Start full. Credit refills continuously up to capacity. |
| leaky | Outstanding work drains at the configured rate. The equivalent credit calculation gives the same decisions as token mode. |
| sliding | Each weighted grant occupies capacity for exactly capacity / rate seconds. |

Leaky mode meters admission. It does not pace the execution of accepted jobs.
Sliding mode keeps one event per live grant. The default cap is 100,000
events **per client**, allocated on demand. A full event log blocks new
grants until the oldest entry expires, even if some credit remains. A caller
with zero timeout gets RL_DENIED. No unexpired grant is discarded to make room.
Set --max-events between 1 and 1,000,000. For small fractional weights,
size this cap to cover the expected number of grants in one window.

Times, costs and balances use double precision. Choose compatible units.
Costs too small to affect the floating-point balance cannot be metered
reliably. The program is a workload simulator, not a hard real-time scheduler.

## Link the library

```sh
make libratelimiter.a
cc -std=c17 -Iinclude examples/basic.c libratelimiter.a -pthread -lm -o example
./example
```

Include rate_limiter.h in your program. Create one rl_limiter per independent
budget and reuse its pointer across requests. The caller manages the mapping
from client identifiers to budgets and the lifetime of those objects.

```c
rl_config config = {
    .algorithm = RL_TOKEN,
    .rate = 5.0,
    .capacity = 10.0
};
rl_limiter *budget = rl_create(config);
if (!budget) {
    return 1;
}
rl_result outcome = rl_acquire(budget, 1.0, 0.25, NULL);
rl_stats counters = rl_snapshot(budget);
rl_destroy(budget);
```

- rl_create returns NULL and sets errno on failure.
- rl_acquire returns RL_GRANTED, RL_DENIED, RL_TIMEOUT, RL_CANCELLED,
  RL_INVALID or RL_ERROR. Only a grant spends credit. A negative timeout
  means unlimited waiting in the library. The CLI accepts nonnegative values.
- Zero timeout skips the token queue but still acquires the mutex. Positive
  deadlines use CLOCK_MONOTONIC and include lock acquisition. The deadline
  is checked before admission. Scheduling or mutex contention can delay return.
- A queued large request blocks smaller requests behind it. FIFO applies to
  admission after enqueue, not thread start or completion order.
- Pass a live atomic_bool pointer for cooperative cancellation. A waiter
  rechecks the flag after each wake-up, with timed sleeps capped at 50 ms.
  Do not use pthread_cancel. Waiter nodes live on the calling thread's stack.
- rl_reconfigure preserves available credit up to the new capacity. It rejects
  invalid parameters, a capacity below a queued cost or an active sliding log.
- rl_snapshot copies statistics under the instance mutex. Release all users
  and join all threads before rl_destroy. Pass a valid instance to snapshot
  and reconfigure.

## Reading the reports

The dashboard uses stderr only when attached to a terminal. It copies counters
before writing anything, so slow terminal output does not hold a budget lock.
Client snapshots are taken independently. Final reports run after workers join.

- Throughput measures grants per elapsed second, including worker setup.
- Latency uses nearest-rank p50, p95 and p99 over completed calls, including
  failures. The CLI stores one double per requested job for sorting.
- Peak queue is the largest individual client queue observed during the run.
- Enqueued counts requests that entered a queue. Wakeups include timed waits.
- Contended locks counts acquisitions that found the instance mutex busy.
- Event limit hits counts requests blocked at least once by the sliding log cap.
- JSON includes individual client outcomes. CSV contains one aggregate row.
  Prometheus output is a text snapshot. Its counters restart with each run.

Ctrl+C and SIGTERM request cooperative shutdown. Reports exclude unstarted jobs.
Exit codes are 0 for a successful run, 1 for runtime or report errors, 2 for
invalid CLI arguments and 130 for interruption. Normal denials and timeouts
do not cause a nonzero exit.

## Maintenance and validation

| File | Edit here for |
| --- | --- |
| include/rate_limiter.h | Public C types and function declarations |
| src/budget.c and src/budget.h | Refill, weighted expiry and event bounds |
| src/limiter.c | Mutex, queue, deadlines, cancellation and reconfiguration |
| src/main.c and src/app.h | Command-line options and worker lifecycle |
| src/report.c | Dashboard, latency and report formats |
| examples/basic.c | Standalone static library example |
| tests/self_test.c | Deterministic budget tests and real pthread queue tests |
| tests/cli.sh and tests/stress.sh | CLI regressions and concurrent workloads |

```sh
make test
make stress
make sanitize
make tsan
```

The tests remain active with -DNDEBUG. Sanitizer targets use separate build
directories and require the matching compiler runtimes. If a tracing
environment prevents LeakSanitizer from starting, the command below still
runs AddressSanitizer and UndefinedBehaviorSanitizer without leak detection.

```sh
ASAN_OPTIONS=detect_leaks=0 make sanitize
```

## License

GPL-3.0-or-later. See LICENSE.
