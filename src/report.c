/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *names[] = {"granted", "denied", "timeout", "cancelled", "invalid", "error"};

static rl_stats totals(const Run *run)
{
    rl_stats sum = {0};
    for (size_t i = 0; i < run->options->clients; i++) {
        rl_stats part = rl_snapshot(run->limits[i]);
        sum.queued += part.queued;
        if (part.peak_queue > sum.peak_queue) sum.peak_queue = part.peak_queue;
        sum.enqueued += part.enqueued;
        sum.wakeups += part.wakeups;
        sum.contended_locks += part.contended_locks;
        sum.event_limit_hits += part.event_limit_hits;
        for (size_t j = 0; j < RL_OUTCOMES; j++) sum.outcomes[j] += part.outcomes[j];
    }
    return sum;
}

void dashboard(const Run *run)
{
    /* All locks are released before terminal I/O. */
    rl_stats stats = totals(run);
    size_t finished = atomic_load(&run->completed);
    size_t count = run->options->requests;
    size_t filled = count ? 16 * finished / count : 16;
    fprintf(stderr, "\r\033[2K\033[38;5;110mLUNAR [");
    for (size_t i = 0; i < 16; i++) fputc(i < filled ? '#' : '.', stderr);
    fprintf(stderr, "] %zu/%zu | queue %zu | grants %" PRIu64 " | waits %" PRIu64 "\033[0m",
            finished, count, stats.queued, stats.outcomes[RL_GRANTED], stats.enqueued);
    fflush(stderr);
}

static int compare_latency(const void *a, const void *b)
{
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

static double percentile(const double *values, size_t count, double fraction)
{
    return count ? values[(size_t)ceil(fraction * (double)count) - 1] : 0;
}

static void client_json(const Run *run)
{
    for (size_t i = 0; i < run->options->clients; i++) {
        rl_stats s = rl_snapshot(run->limits[i]);
        printf("%s{\"id\":%zu,\"peak_queue\":%zu", i ? "," : "", i + 1, s.peak_queue);
        for (size_t j = 0; j < RL_OUTCOMES; j++) {
            printf(",\"%s\":%" PRIu64, names[j], s.outcomes[j]);
        }
        putchar('}');
    }
}

int report(const Run *run, double elapsed)
{
    const Options *opt = run->options;
    rl_stats stats = totals(run);
    const uint64_t *n = stats.outcomes;
    /* Jobs use consecutive indices. All started jobs finish before reporting. */
    size_t count = atomic_load(&run->completed);
    qsort(run->latencies, count, sizeof(double), compare_latency);
    double p50 = percentile(run->latencies, count, .50);
    double p95 = percentile(run->latencies, count, .95);
    double p99 = percentile(run->latencies, count, .99);
    double rate = elapsed > 0 ? (double)n[RL_GRANTED] / elapsed : 0;

    if (!strcmp(opt->format, "json")) {
        printf("{\"completed\":%zu,\"granted\":%" PRIu64 ",\"denied\":%" PRIu64
               ",\"timeouts\":%" PRIu64 ",\"cancelled\":%" PRIu64
               ",\"invalid\":%" PRIu64 ",\"errors\":%" PRIu64,
               count, n[RL_GRANTED], n[RL_DENIED], n[RL_TIMEOUT], n[RL_CANCELLED],
               n[RL_INVALID], n[RL_ERROR]);
        printf(",\"elapsed_seconds\":%.9f,\"throughput\":%.6f,\"p50_seconds\":%.9f,"
               "\"p95_seconds\":%.9f,\"p99_seconds\":%.9f", elapsed, rate, p50, p95, p99);
        printf(",\"peak_queue\":%zu,\"enqueued\":%" PRIu64 ",\"wakeups\":%" PRIu64
               ",\"contended_locks\":%" PRIu64 ",\"event_limit_hits\":%" PRIu64
               ",\"clients\":[", stats.peak_queue, stats.enqueued, stats.wakeups,
               stats.contended_locks, stats.event_limit_hits);
        client_json(run);
        puts("]}");
    } else if (!strcmp(opt->format, "csv")) {
        puts("completed,granted,denied,timeouts,cancelled,invalid,elapsed_seconds,throughput,"
             "p50_seconds,p95_seconds,p99_seconds,errors,peak_queue,enqueued,wakeups,"
             "contended_locks,event_limit_hits,clients");
        printf("%zu", count);
        for (size_t j = 0; j <= RL_INVALID; j++) printf(",%" PRIu64, n[j]);
        printf(",%.9f,%.6f,%.9f,%.9f,%.9f,%" PRIu64 ",%zu,%" PRIu64 ",%" PRIu64
               ",%" PRIu64 ",%" PRIu64 ",%zu\n", elapsed, rate, p50, p95, p99,
               n[RL_ERROR], stats.peak_queue, stats.enqueued, stats.wakeups,
               stats.contended_locks, stats.event_limit_hits, opt->clients);
    } else if (!strcmp(opt->format, "prometheus")) {
        puts("# TYPE rate_limiter_requests_total counter");
        for (size_t j = 0; j < RL_OUTCOMES; j++) {
            printf("rate_limiter_requests_total{result=\"%s\"} %" PRIu64 "\n", names[j], n[j]);
        }
        puts("# TYPE rate_limiter_latency_seconds gauge");
        printf("rate_limiter_latency_seconds{quantile=\"0.5\"} %.9f\n"
               "rate_limiter_latency_seconds{quantile=\"0.95\"} %.9f\n"
               "rate_limiter_latency_seconds{quantile=\"0.99\"} %.9f\n", p50, p95, p99);
        printf("rate_limiter_peak_queue %zu\nrate_limiter_enqueued_total %" PRIu64
               "\nrate_limiter_contended_locks_total %" PRIu64
               "\nrate_limiter_event_limit_hits_total %" PRIu64
               "\nrate_limiter_wakeups_total %" PRIu64 "\n",
               stats.peak_queue, stats.enqueued, stats.contended_locks,
               stats.event_limit_hits, stats.wakeups);
    } else {
        printf("RATE LIMITER / LUNAR TELEMETRY\nClients: %zu | Completed: %zu / %zu\n",
               opt->clients, count, opt->requests);
        for (size_t j = 0; j < RL_OUTCOMES; j++) printf("  %-12s %" PRIu64 "\n", names[j], n[j]);
        printf("Elapsed: %.3f s | Throughput: %.2f grants/s\n", elapsed, rate);
        printf("Latency: p50 %.3f ms | p95 %.3f ms | p99 %.3f ms\n", p50*1000, p95*1000, p99*1000);
        printf("Peak queue per client: %zu | Enqueued: %" PRIu64 " | Wakeups: %" PRIu64 "\n",
               stats.peak_queue, stats.enqueued, stats.wakeups);
        printf("Contended locks: %" PRIu64 " | Event limit hits: %" PRIu64 "\n",
               stats.contended_locks, stats.event_limit_hits);
    }
    return n[RL_INVALID] || n[RL_ERROR] ? 1 : 0;
}
