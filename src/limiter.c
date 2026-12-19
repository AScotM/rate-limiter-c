/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "budget.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <time.h>

typedef struct waiter {
    struct waiter *previous;
    struct waiter *next;
    double cost;
} Waiter;

struct rl_limiter {
    pthread_mutex_t lock;
    pthread_cond_t changed;
    Budget budget;
    Waiter *head;
    Waiter *tail;
    rl_stats stats;
};

static double seconds(void)
{
    struct timespec stamp;
    clock_gettime(CLOCK_MONOTONIC, &stamp);
    return (double)stamp.tv_sec + (double)stamp.tv_nsec / 1e9;
}

static struct timespec absolute_time(double value)
{
    time_t whole = (time_t)value;
    return (struct timespec){whole, (long)((value - (double)whole) * 1e9)};
}

static int init_condition(pthread_cond_t *condition)
{
    pthread_condattr_t attr;
    int error = pthread_condattr_init(&attr);
    if (error) {
        return error;
    }
    error = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (!error) {
        error = pthread_cond_init(condition, &attr);
    }
    pthread_condattr_destroy(&attr);
    return error;
}

rl_limiter *rl_create(rl_config config)
{
    if (!budget_valid(config)) {
        errno = EINVAL;
        return NULL;
    }
    rl_limiter *limiter = calloc(1, sizeof *limiter);
    if (!limiter) {
        return NULL;
    }
    int error = pthread_mutex_init(&limiter->lock, NULL);
    if (!error) {
        error = init_condition(&limiter->changed);
        if (error) {
            pthread_mutex_destroy(&limiter->lock);
        }
    }
    if (error) {
        free(limiter);
        errno = error;
        return NULL;
    }
    budget_init(&limiter->budget, config, seconds());
    return limiter;
}

/* Queue nodes live on their caller's stack. Both links are protected by
 * the mutex, so removing a timed-out middle waiter needs no traversal. */
static void enqueue(rl_limiter *limiter, Waiter *node)
{
    node->previous = limiter->tail;
    if (limiter->tail) {
        limiter->tail->next = node;
    } else {
        limiter->head = node;
    }
    limiter->tail = node;
    rl_stats *stats = &limiter->stats;
    stats->enqueued++;
    stats->queued++;
    if (stats->queued > stats->peak_queue) {
        stats->peak_queue = stats->queued;
    }
}

static void unlink_waiter(rl_limiter *limiter, Waiter *node)
{
    if (node->previous) {
        node->previous->next = node->next;
    } else {
        limiter->head = node->next;
    }
    if (node->next) {
        node->next->previous = node->previous;
    } else {
        limiter->tail = node->previous;
    }
    limiter->stats.queued--;
    if (!node->previous && limiter->head) {
        pthread_cond_broadcast(&limiter->changed);
    }
}

static rl_result admit(rl_limiter *limiter, double cost, double timeout,
                       double deadline, const atomic_bool *cancel)
{
    Budget *budget = &limiter->budget;
    if (!isfinite(cost) || cost <= 0 || cost > budget->config.capacity || !isfinite(timeout)) {
        return RL_INVALID;
    }

    Waiter node = {.cost = cost};
    bool queued = false;
    bool counted_limit = false;
    rl_result result = RL_ERROR;
    for (;;) {
        double now = seconds();
        budget_advance(budget, now);
        if (cancel && atomic_load(cancel)) {
            result = RL_CANCELLED;
            break;
        }
        if (timeout > 0 && seconds() >= deadline) {
            result = RL_TIMEOUT;
            break;
        }

        bool our_turn = !limiter->head || limiter->head == &node;
        if (our_turn && budget->available >= cost) {
            if (!budget_full_log(budget)) {
                if (budget_spend(budget, cost)) {
                    limiter->stats.granted_tokens += cost;
                    result = RL_GRANTED;
                }
                break;
            }
            if (!counted_limit) {
                limiter->stats.event_limit_hits++;
                counted_limit = true;
            }
        }
        if (timeout == 0) {
            result = RL_DENIED;
            break;
        }
        if (!queued) {
            enqueue(limiter, &node);
            queued = true;
        }

        /* Poll cancellation at least every 50 ms when scheduled. */
        double delay = 0.05;
        if (limiter->head == &node) {
            delay = fmin(delay, fmax(0.000001, budget_delay(budget, cost)));
        }
        struct timespec wake = absolute_time(fmin(deadline, now + delay));
        int status = pthread_cond_timedwait(&limiter->changed, &limiter->lock, &wake);
        limiter->stats.wakeups++;
        if (status && status != ETIMEDOUT) {
            break;
        }
    }
    if (queued) {
        unlink_waiter(limiter, &node);
    }
    return result;
}

rl_result rl_acquire(rl_limiter *limiter, double cost, double timeout,
                     const atomic_bool *cancel)
{
    if (!limiter) {
        return RL_INVALID;
    }
    double deadline = timeout > 0 ? seconds() + timeout : INFINITY;
    int status = pthread_mutex_trylock(&limiter->lock);
    if (status == EBUSY) {
        if (pthread_mutex_lock(&limiter->lock)) {
            return RL_ERROR;
        }
        limiter->stats.contended_locks++;
    } else if (status) {
        return RL_ERROR;
    }
    rl_result result = admit(limiter, cost, timeout, deadline, cancel);
    limiter->stats.outcomes[result]++;
    pthread_mutex_unlock(&limiter->lock);
    return result;
}

rl_stats rl_snapshot(rl_limiter *limiter)
{
    pthread_mutex_lock(&limiter->lock);
    budget_advance(&limiter->budget, seconds());
    rl_stats copy = limiter->stats;
    copy.available = limiter->budget.available;
    copy.active_events = limiter->budget.count;
    pthread_mutex_unlock(&limiter->lock);
    return copy;
}

bool rl_reconfigure(rl_limiter *limiter, double rate, double capacity)
{
    pthread_mutex_lock(&limiter->lock);
    Budget *budget = &limiter->budget;
    budget_advance(budget, seconds());
    rl_config next = budget->config;
    next.rate = rate;
    next.capacity = capacity;
    bool valid = budget_valid(next) && !budget->first;
    for (Waiter *node = limiter->head; valid && node; node = node->next) {
        valid = node->cost <= capacity;
    }
    if (valid) {
        budget->config = next;
        budget->available = fmin(capacity, budget->available);
        pthread_cond_broadcast(&limiter->changed);
    }
    pthread_mutex_unlock(&limiter->lock);
    return valid;
}

void rl_destroy(rl_limiter *limiter)
{
    if (limiter) {
        budget_clear(&limiter->budget);
        pthread_cond_destroy(&limiter->changed);
        pthread_mutex_destroy(&limiter->lock);
        free(limiter);
    }
}
