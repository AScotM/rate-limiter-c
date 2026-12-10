# rate-limiter-c

A standalone POSIX C17 rate-limiting laboratory for Linux. GPL-3.0-or-later.

## Build

On AlmaLinux 9: `sudo dnf install gcc make`.

```sh
make
make test
./rate-limiter --help
```

Optional: `make sanitize` (requires compiler sanitizer runtimes).

## Examples

```sh
./rate-limiter --dashboard --rate 50 --capacity 10 --requests 200 --workers 8
./rate-limiter --algorithm sliding --rate 20 --capacity 10 --requests 50
./rate-limiter --algorithm leaky --weight 0.5 --format json
./rate-limiter --format csv > results.csv
./rate-limiter --format prometheus > metrics.prom
```

Defaults: rate 5 tokens/s, capacity 10, weight 1, 20 requests, four workers, five-second per-request timeout. A zero timeout selects nonblocking acquisition. Dashboard output goes to stderr and is enabled only on a terminal. Ctrl-C requests cooperative shutdown; incomplete jobs are excluded from metrics.

## Design

A mutex protects bucket state and the FIFO queue. Condition waits use CLOCK_MONOTONIC and bounded polling for cancellation. New arrivals cannot bypass queued requests. The queue orders admission, not completion of caller work. Waiters live on their calling thread's stack; the sliding window owns heap-allocated event records. Destroy only after all clients join. Do not use pthread_cancel on callers. Rate/capacity changes reject outstanding requests larger than the new capacity; sliding-window changes require an empty event log.

Token mode replenishes available credit continuously. Leaky mode is the equivalent credit-based meter, not a paced traffic shaper. Sliding mode tracks exact weighted events over a window of capacity/rate seconds. Its memory consumption scales with the number of grants in that window. All modes use double precision, not fixed-point accounting.

The internal API is organized around limiter_init, acquire, reconfigure and limiter_destroy. It is not yet a separately linked library. Latency percentiles use nearest rank over all completed requests, including failures. Prometheus output is a snapshot, not an HTTP endpoint. The workload is bounded to one million requests and 256 threads.

## Validation

Built with GCC 14 on Linux. Integrated tests cover grant, invalid amount, denial, timeout, cancellation, refill, reconfiguration and concurrent acquisition. AddressSanitizer and UndefinedBehaviorSanitizer test run passed. Native AlmaLinux 9 and ThreadSanitizer testing remain outstanding.
