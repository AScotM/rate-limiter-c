/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef RATE_LIMITER_H
#define RATE_LIMITER_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct rl_limiter rl_limiter;

typedef enum {
    RL_TOKEN,
    RL_LEAKY,
    RL_SLIDING
} rl_algorithm;

typedef enum {
    RL_GRANTED,
    RL_DENIED,
    RL_TIMEOUT,
    RL_CANCELLED,
    RL_INVALID,
    RL_ERROR,
    RL_OUTCOMES
} rl_result;

typedef struct {
    rl_algorithm algorithm;
    double rate;            /* tokens per second */
    double capacity;        /* initial credit and maximum request cost */
    size_t max_events;      /* zero selects 100000 per sliding window */
} rl_config;

typedef struct {
    double available;
    double granted_tokens;
    size_t queued;
    size_t peak_queue;
    size_t active_events;
    uint64_t enqueued;
    uint64_t wakeups;
    uint64_t contended_locks;
    uint64_t event_limit_hits;
    uint64_t outcomes[RL_OUTCOMES];
} rl_stats;

/* Each instance is an independent, thread-safe budget. Returns NULL on error. */
rl_limiter *rl_create(rl_config config);

/* Timeout in seconds. Zero skips the wait queue, negative waits indefinitely.
 * Keep cancel alive until return, or pass NULL. Use cooperative cancellation. */
rl_result rl_acquire(rl_limiter *limiter, double cost, double timeout,
                     const atomic_bool *cancel);

/* Returns false if queued costs or live sliding events prevent the change. */
bool rl_reconfigure(rl_limiter *limiter, double rate, double capacity);
rl_stats rl_snapshot(rl_limiter *limiter);

/* Call only after all threads using this instance have joined. */
void rl_destroy(rl_limiter *limiter);

#endif
