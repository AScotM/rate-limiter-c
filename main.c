/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <assert.h>
/* All mutable limiter state is protected by one mutex. Waiters are owned
 * by their calling threads and linked only while that mutex is held. */

/* -------------------------------------------------------------------------
 * Core types and ownership
 * ------------------------------------------------------------------------- */
typedef enum {
    TOKEN,
    LEAKY,
    SLIDING
} Algorithm;
typedef enum {
    GRANTED,
    DENIED,
    TIMEOUT,
    CANCELLED,
    INVALID
} Result;
typedef struct Waiter {
    struct Waiter *next;
    double amount;
} Waiter;
typedef struct Entry {
    struct Entry *next;
    double at;
    double amount;
} Entry;
typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    Algorithm algorithm;
    double rate;
    double capacity;
    double balance;
    double last;
    Waiter *head, *tail;
    Entry *first, *last_entry;
    size_t queued;
    size_t peak;
    unsigned long grants;
    unsigned long denied;
    unsigned long timeouts;
    unsigned long cancelled;
    double granted_tokens;
} Limiter;

/* -------------------------------------------------------------------------
 * Signal handling and monotonic time
 * ------------------------------------------------------------------------- */
static volatile sig_atomic_t interrupted;

static void on_signal(int signal_number) {
    (void)signal_number;
    interrupted  =  1;
}

static double monotonic_seconds(void) {
    struct timespec timestamp;
    clock_gettime(CLOCK_MONOTONIC, &timestamp);
    return (double)timestamp.tv_sec + (double)timestamp.tv_nsec / 1e9;
}

static struct timespec seconds_to_timespec(double timestamp) {
    struct timespec result_time;
    result_time.tv_sec  =  (time_t)timestamp;
    result_time.tv_nsec  =  (long)((timestamp - (double)result_time.tv_sec) * 1e9);
    return result_time;
}

static bool is_positive_finite(double number_value) {
    return isfinite(number_value) && number_value > 0;
}

/* -------------------------------------------------------------------------
 * Limiter lifecycle
 * ------------------------------------------------------------------------- */

static int limiter_init(Limiter *limiter, Algorithm algorithm, double rate, double capacity) {
    if (!is_positive_finite(rate) || !is_positive_finite(capacity) || !is_positive_finite(capacity / rate)) {
        return EINVAL;
    }
    memset(limiter, 0, sizeof *limiter);
    limiter->algorithm  =  algorithm;
    limiter->rate  =  rate;
    limiter->capacity  =  capacity;
    limiter->balance  =  capacity;
    limiter->last  =  monotonic_seconds();
    int status  =  pthread_mutex_init(&limiter->lock, NULL);
    if (status) {
        return status;
    }
    pthread_condattr_t attr;
    status  =  pthread_condattr_init(&attr);
    if (status) {
        pthread_mutex_destroy(&limiter->lock);
        return status;
    }
    status  =  pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!status) {
        status  =  pthread_cond_init(&limiter->changed, &attr);
    }
    pthread_condattr_destroy(&attr);
    if (status) {
        pthread_mutex_destroy(&limiter->lock);
    }
    return status;
}
/* Sliding window uses an exact weighted event log. Token and leaky
 * meters are mathematically equivalent when initialized empty/full. */

/* -------------------------------------------------------------------------
 * Algorithm state and token accounting
 * ------------------------------------------------------------------------- */

static void refill_locked(Limiter *limiter, double timestamp) {
    if (limiter->algorithm == SLIDING) {
        double window  =  limiter->capacity / limiter->rate;
        while (limiter->first && timestamp - limiter->first->at >= window) {
            Entry *entry  =  limiter->first;
            limiter->balance  =  fmin(limiter->capacity, limiter->balance + entry->amount);
            limiter->first  =  entry->next;
            free(entry);
        }
        if (!limiter->first) {
            limiter->last_entry  =  NULL;
            limiter->balance  =  limiter->capacity;
        }
    } else {
        limiter->balance  =  fmin(limiter->capacity, limiter->balance + fmax(0, timestamp-limiter->last)*limiter->rate);
    }
    limiter->last  =  timestamp;
}

static bool grant_locked(Limiter *limiter, double amount, double timestamp) {
    if (limiter->algorithm == SLIDING) {
        Entry *entry  =  malloc(sizeof *entry);
        if (!entry) {
            return false;
        }
        *entry  =  (Entry){
            NULL, timestamp, amount
        };
        if (limiter->last_entry) {
            limiter->last_entry->next  =  entry;
        } else {
            limiter->first  =  entry;
        }
        limiter->last_entry  =  entry;
    }
    limiter->balance -= amount;
    limiter->grants++;
    limiter->granted_tokens += amount;
    return true;
}

/* -------------------------------------------------------------------------
 * FIFO queue operations (mutex required)
 * ------------------------------------------------------------------------- */

static void enqueue_locked(Limiter *limiter, Waiter *waiter) {
    if (limiter->tail) {
        limiter->tail->next  =  waiter;
    } else {
        limiter->head  =  waiter;
    }
    limiter->tail  =  waiter;
    if (++limiter->queued > limiter->peak) {
        limiter->peak  =  limiter->queued;
    }
}

static void dequeue_locked(Limiter *limiter, Waiter *waiter) {
    Waiter *previous  =  NULL, *cursor  =  limiter->head;
    while (cursor && cursor != waiter) {
        previous  =  cursor;
        cursor  =  cursor->next;
    }
    assert(cursor);
    if (previous) {
        previous->next  =  cursor->next;
    } else {
        limiter->head  =  cursor->next;
    }
    if (limiter->tail == cursor) {
        limiter->tail  =  previous;
    }
    limiter->queued--;
    pthread_cond_broadcast(&limiter->changed);
}
/* timeout == 0 is a nonblocking request. Negative timeout means unlimited.
 * Cooperative cancellation only: callers must not use pthread_cancel. */

/* -------------------------------------------------------------------------
 * Blocking and nonblocking acquisition
 * ------------------------------------------------------------------------- */
static Result acquire(Limiter *limiter, double amount, double timeout, 
        const atomic_bool *cancel) {
    if (!is_positive_finite(amount) || !isfinite(timeout)) {
        return INVALID;
    }
    double deadline  =  timeout < 0 ? INFINITY : monotonic_seconds() + timeout;
    pthread_mutex_lock(&limiter->lock);
    Result result  =  INVALID;
    Waiter waiter  =  {
        NULL, amount
    };
    bool queued  =  false;
    if (amount > limiter->capacity) {
        goto done;
    }
    for (; ; ) {
        double timestamp  =  monotonic_seconds();
        refill_locked(limiter, timestamp);
        if (interrupted || (cancel && atomic_load(cancel))) {
            result  =  CANCELLED;
            break;
        }
        if (timeout != 0 && timestamp >= deadline) {
            result  =  TIMEOUT;
            break;
        }
        if ((!limiter->head || limiter->head == &waiter) && limiter->balance >= amount) {
            result  =  grant_locked(limiter, amount, timestamp) ? GRANTED : INVALID;
            break;
        }
        if (timeout == 0) {
            result  =  DENIED;
            break;
        }
        if (!queued) {
            enqueue_locked(limiter, &waiter);
            queued  =  true;
        }
        /* Bound sleeps for cooperative cancellation and avoid time_t overflow. */
        double delay  =  0.05;
        if (limiter->head == &waiter) {
            double needed  =  (amount-limiter->balance)/limiter->rate;
            if (limiter->algorithm == SLIDING && limiter->first)
                needed  =  limiter->first->at + limiter->capacity / limiter->rate - timestamp;
            delay  =  fmin(delay, fmax(0.000001, needed));
        }
        struct timespec wake  =  seconds_to_timespec(fmin(deadline, timestamp+delay));
        int status  =  pthread_cond_timedwait(&limiter->changed, &limiter->lock, &wake);
        if (status && status != ETIMEDOUT) {
            break;
        }
    }
    if (queued) {
        dequeue_locked(limiter, &waiter);
    }
    if (result == DENIED) {
        limiter->denied++;
    }
    if (result == TIMEOUT) {
        limiter->timeouts++;
    }
    if (result == CANCELLED) {
        limiter->cancelled++;
    }
done:
    pthread_mutex_unlock(&limiter->lock);
    return result;
}
/* Sliding-window changes require an empty event log, avoiding retroactive
 * changes to the meaning of recorded events. */

/* -------------------------------------------------------------------------
 * Runtime configuration
 * ------------------------------------------------------------------------- */

static bool reconfigure(Limiter *limiter, double rate, double capacity) {
    if (!is_positive_finite(rate) || !is_positive_finite(capacity) || !is_positive_finite(capacity / rate)) {
        return false;
    }
    pthread_mutex_lock(&limiter->lock);
    refill_locked(limiter, monotonic_seconds());
    bool allowed  =  !limiter->first;
    for (Waiter *waiter = limiter->head; waiter; waiter = waiter->next) {
        if (waiter->amount > capacity) allowed = false;
    }
    if (allowed) {
        limiter->rate = rate;
        limiter->capacity = capacity;
        limiter->balance = fmin(capacity, limiter->balance);
        pthread_cond_broadcast(&limiter->changed);
    }
    pthread_mutex_unlock(&limiter->lock);
    return allowed;
}

static void limiter_destroy(Limiter *limiter) {
    /* Requires all clients to have joined. */
    assert(!limiter->head);
    while (limiter->first) {
        Entry *entry = limiter->first;
        limiter->first = entry->next;
        free(entry);
    }
    pthread_cond_destroy(&limiter->changed);
    pthread_mutex_destroy(&limiter->lock);
}

/* -------------------------------------------------------------------------
 * Concurrent workload simulation
 * ------------------------------------------------------------------------- */
typedef struct {
    Result result;
    double latency;
} Sample;
typedef struct {
    Limiter *limiter;
    Sample *samples;
    size_t count;
    atomic_size_t next;
    atomic_size_t completed;
    atomic_bool cancel;
    double timeout;
    double weight;
} Workload;

static void *worker_main(void *argument) {
    Workload *workload = argument;
    for (; ; ) {
        if (interrupted || atomic_load(&workload->cancel)) {
            break;
        }
        size_t index = atomic_fetch_add(&workload->next, 1);
        if (index >= workload->count) {
            break;
        }
        double start = monotonic_seconds();
        workload->samples[index].result = acquire(workload->limiter, workload->weight, workload->timeout, &workload->cancel);
        workload->samples[index].latency = monotonic_seconds()-start;
        atomic_fetch_add(&workload->completed, 1);
    }
    return NULL;
}

/* -------------------------------------------------------------------------
 * Telemetry and output formats
 * ------------------------------------------------------------------------- */

static int compare_double(const void *left, const void *right) {
    double left_value = *(const double *)left;
    double right_value = *(const double *)right;
    return (left_value > right_value) - (left_value < right_value);
}

static double percentile(const double *values, size_t sample_count, double quantile) {
    return sample_count ? values[(size_t)ceil(quantile*(double)sample_count)-1] : 0;
}

static void render_dashboard(Workload *workload) {
    Limiter *limiter = workload->limiter;
    pthread_mutex_lock(&limiter->lock);
    refill_locked(limiter, monotonic_seconds());
    double ratio = limiter->balance / limiter->capacity;
    fprintf(stderr, "\r\033[2K\033[38;5;110mLUNAR / %zu/%zu | [", atomic_load(&workload->completed), workload->count);
    for (int index = 0; index < 20; index++) {
        fputc(index < ratio*20?'#':'.', stderr);
    }
    fprintf(stderr, "] %5.1f%% | queue %zu | grants %lu\033[0m", ratio*100, limiter->queued, limiter->grants);
    pthread_mutex_unlock(&limiter->lock);
    fflush(stderr);
}

static int print_report(Workload *workload, double elapsed, const char *format) {
    size_t counts[5] = {
        0
    };
    double *latencies = calloc(workload->count?workload->count:1, sizeof *latencies);
    if (!latencies) {
        return 1;
    }
    size_t sample_count = 0;
    for (size_t index = 0; index < workload->count; index++) {
        if (workload->samples[index].latency < 0) {
            continue;
        }
        counts[workload->samples[index].result]++;
        latencies[sample_count++] = workload->samples[index].latency;
    }
    qsort(latencies, sample_count, sizeof *latencies, compare_double);
    double p50 = percentile(latencies, sample_count, .5), p95 = percentile(latencies, sample_count, .95), p99 = percentile(latencies, sample_count, .99);
    double throughput = elapsed > 0?counts[GRANTED]/elapsed:0;
    if (!strcmp(format, "json"))
        printf("{\"completed\":%zu,"
                "\"granted\":%zu,"
                "\"denied\":%zu,"
                "\"timeouts\":%zu,"
                "\"cancelled\":%zu,"
                "\"invalid\":%zu,"
                "\"elapsed_seconds\":%.9f,"
                "\"throughput\":%.6f,"
                "\"p50_seconds\":%.9f,"
                "\"p95_seconds\":%.9f,"
                "\"p99_seconds\":%.9f}\n", sample_count, counts[GRANTED], counts[DENIED], counts[TIMEOUT], counts[CANCELLED], counts[INVALID], elapsed, throughput, p50, p95, p99);
    else if (!strcmp(format, "csv"))
        printf("completed,granted,denied,timeouts,cancelled,invalid,elapsed_seconds,throughput,p50_seconds,p95_seconds,p99_seconds\n"
                "%zu,%zu,%zu,%zu,%zu,%zu,%.9f,%.6f,%.9f,%.9f,%.9f\n", sample_count, counts[GRANTED], counts[DENIED], counts[TIMEOUT], counts[CANCELLED], counts[INVALID], elapsed, throughput, p50, p95, p99);
    else if (!strcmp(format, "prometheus")) {
        const char *names[] = {
            "granted", "denied", "timeout", "cancelled", "invalid"
        };
        puts("# TYPE rate_limiter_requests_total counter");
        for (int index = 0; index < 5; index++) {
            printf("rate_limiter_requests_total{result=\"%s\"} %zu\n", names[index], counts[index]);
        }
        printf("# TYPE rate_limiter_latency_seconds gauge\n"
                "rate_limiter_latency_seconds{quantile=\"0.5\"} %.9f\n"
                "rate_limiter_latency_seconds{quantile=\"0.95\"} %.9f\n"
                "rate_limiter_latency_seconds{quantile=\"0.99\"} %.9f\n", p50, p95, p99);
    } else printf("RATE LIMITER / LUNAR TELEMETRY\n"
            "Completed: %zu / %zu\n"
            "Granted: %zu | Denied: %zu | Timeout: %zu | Cancelled: %zu | Invalid: %zu\n"
            "Elapsed: %.3f s | Throughput: %.2f grants/s\n"
            "Latency (all completed): p50 %.3f ms | p95 %.3f ms | p99 %.3f ms\n"
            "Peak queue: %zu\n", sample_count, workload->count, counts[GRANTED], counts[DENIED], counts[TIMEOUT], counts[CANCELLED], counts[INVALID], elapsed, throughput, p50*1000, p95*1000, p99*1000, workload->limiter->peak);
    free(latencies);
    return counts[INVALID] ? 1 : 0;
}

/* -------------------------------------------------------------------------
 * Built-in regression tests
 * ------------------------------------------------------------------------- */

static int run_tests(void) {
    for (int algorithm_index = TOKEN; algorithm_index <= SLIDING; algorithm_index++) {
        Limiter limiter;
        assert(limiter_init(&limiter, (Algorithm)algorithm_index, 100, 2) == 0);
        assert(acquire(&limiter, 2, 0, NULL) == GRANTED);
        assert(acquire(&limiter, 3, 0, NULL) == INVALID);
        assert(acquire(&limiter, 1, 0, NULL) == DENIED);
        assert(acquire(&limiter, 2, .001, NULL) == TIMEOUT);
        atomic_bool cancel = ATOMIC_VAR_INIT(true);
        assert(acquire(&limiter, 1, 1, &cancel) == CANCELLED);
        assert(acquire(&limiter, 2, 1, NULL) == GRANTED);
        limiter_destroy(&limiter);
        printf("PASS algorithm %d: grant, validation, denial, timeout, cancellation, refill\n", algorithm_index);
    }
    Limiter limiter;
    assert(limiter_init(&limiter, TOKEN, 1000, 4) == 0);
    assert(reconfigure(&limiter, 2000, 8));
    Sample samples[100];
    Workload workload = {
        .limiter = &limiter, .samples = samples, .count = 100, .timeout = 2, .weight = 1
    };
    atomic_init(&workload.next, 0);
    atomic_init(&workload.completed, 0);
    atomic_init(&workload.cancel, false);
    pthread_t threads[4];
    for (int index = 0; index < 4; index++) {
        assert(!pthread_create(&threads[index], NULL, worker_main, &workload));
    }
    for (int index = 0; index < 4; index++) {
        assert(!pthread_join(threads[index], NULL));
    }
    assert(limiter.grants == 100 && limiter.queued == 0);
    limiter_destroy(&limiter);
    puts("PASS reconfiguration and concurrent workload");
    return 0;
}

/* -------------------------------------------------------------------------
 * Command-line configuration
 * ------------------------------------------------------------------------- */

static bool parse_number(const char *s, double *values) {
    char *end;
    errno = 0;
    *values = strtod(s, &end);
    return end != s && !*end && !errno && isfinite(*values);
}

static void usage(const char *name) {
    printf("Usage: %s [--test] [--algorithm token|leaky|sliding]\n"
            "  [--rate N] [--capacity N] [--weight N] [--requests N]\n"
            "  [--workers N] [--timeout N] [--dashboard]\n"
            "  [--format text|json|csv|prometheus]\n", name);
}

int main(int argc, char **argv) {
    double rate = 5;
    double capacity = 10;
    double timeout = 5;
    double weight = 1;
    size_t count = 20;
    size_t workers = 4;
    Algorithm algorithm = TOKEN;
    const char *format = "text";
    bool show_dashboard = false;
    for (int index = 1; index < argc; index++) {
        const char *option = argv[index];
        if (!strcmp(option, "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(option, "--test")) {
            return run_tests();
        }
        if (!strcmp(option, "--dashboard")) {
            show_dashboard = true;
            continue;
        }
        if (++index >= argc) {
            goto bad;
        }
        const char *option_value = argv[index];
        double number_value;
        if (!strcmp(option, "--format")) {
            if (strcmp(option_value, "text") && strcmp(option_value, "json") && strcmp(option_value, "csv") && strcmp(option_value, "prometheus")) {
                goto bad;
            }
            format = option_value;
        } else if (!strcmp(option, "--algorithm")) {
            if (!strcmp(option_value, "token")) {
                algorithm = TOKEN;
            } else if (!strcmp(option_value, "leaky")) {
                algorithm = LEAKY;
            } else if (!strcmp(option_value, "sliding")) {
                algorithm = SLIDING;
            } else {
                goto bad;
            }
        } else {
            if (!parse_number(option_value, &number_value)) {
                goto bad;
            }
            if (!strcmp(option, "--rate")) {
                rate = number_value;
            } else if (!strcmp(option, "--capacity")) {
                capacity = number_value;
            } else if (!strcmp(option, "--weight")) {
                weight = number_value;
            } else if (!strcmp(option, "--timeout")) {
                timeout = number_value;
            } else if (!strcmp(option, "--requests") && number_value >= 0 && number_value <= 1000000 && floor(number_value) == number_value) {
                count = (size_t)number_value;
            } else if (!strcmp(option, "--workers") && number_value >= 1 && number_value <= 256 && floor(number_value) == number_value) {
                workers = (size_t)number_value;
            } else {
                goto bad;
            }
        }
    }
    if (!is_positive_finite(rate) || !is_positive_finite(capacity) || !is_positive_finite(weight) || weight > capacity || timeout < 0) {
        goto bad;
    }
    Limiter limiter;
    if (limiter_init(&limiter, algorithm, rate, capacity)) {
        fputs("Limiter initialization failed\n", stderr);
        return 1;
    }
    Sample *samples = calloc(count?count:1, sizeof *samples);
    pthread_t *threads = calloc(workers, sizeof *threads);
    if (!samples || !threads) {
        free(samples);
        free(threads);
        limiter_destroy(&limiter);
        return 1;
    }
    for (size_t index = 0; index < count; index++) {
        samples[index].result = INVALID;
        samples[index].latency = -1;
    }
    Workload workload = {
        .limiter = &limiter, .samples = samples, .count = count, .timeout = timeout, .weight = weight
    };
    atomic_init(&workload.next, 0);
    atomic_init(&workload.completed, 0);
    atomic_init(&workload.cancel, false);
    struct sigaction signal_action = {
        0
    };
    signal_action.sa_handler = on_signal;
    sigemptyset(&signal_action.sa_mask);
    sigaction(SIGINT, &signal_action, NULL);
    sigaction(SIGTERM, &signal_action, NULL);
    double start = monotonic_seconds();
    size_t started = 0;
    for (; started < workers; started++) {
        if (pthread_create(&threads[started], NULL, worker_main, &workload)) break;
    }
    bool failed = started != workers;
    if (failed) {
        fputs("Worker creation failed\n", stderr);
        atomic_store(&workload.cancel, true);
    }
    if (show_dashboard && isatty(STDERR_FILENO)) {
        while (!failed && !interrupted && atomic_load(&workload.completed)<count) {
            render_dashboard(&workload);
            struct timespec pause = {
                0, 100000000
            };
            nanosleep(&pause, NULL);
        }
        render_dashboard(&workload);
        fputc('\n', stderr);
    }
    for (size_t index = 0; index < started; index++) {
        pthread_join(threads[index], NULL);
    }
    int status = print_report(&workload, monotonic_seconds()-start, format);
    free(samples);
    free(threads);
    limiter_destroy(&limiter);
    return interrupted?130:failed?1:status;
bad:
    fputs("Invalid arguments. See --help.\n", stderr);
    return 2;
}
