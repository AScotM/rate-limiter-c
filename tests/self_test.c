/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"
#include "budget.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

/* Tests always execute, including in builds with -DNDEBUG. */
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
    return 1; \
} } while (0)

static int test_budget(rl_algorithm mode)
{
    Budget budget;
    rl_config config = {mode, 2, 4, 2};
    budget_init(&budget, config, 100);
    CHECK(budget_spend(&budget, 1.5));
    budget_advance(&budget, 100.25);
    CHECK(budget.available == (mode == RL_SLIDING ? 2.5 : 3.0));
    CHECK(budget_spend(&budget, 2.5));
    if (mode == RL_SLIDING) {
        CHECK(budget_full_log(&budget));
        CHECK(budget_delay(&budget, 1) == 1.75);
        budget_advance(&budget, 102);
        CHECK(budget.available == 1.5 && budget.count == 1);
    }
    budget_advance(&budget, 102.25);
    CHECK(budget.available == 4 && !budget.first);
    budget_clear(&budget);
    return 0;
}

static int test_mode(rl_algorithm mode)
{
    rl_limiter *r = rl_create((rl_config){mode, 0.001, 2, 10});
    CHECK(r);
    CHECK(rl_acquire(r, 2, 0, NULL) == RL_GRANTED);
    CHECK(rl_acquire(r, 3, 0, NULL) == RL_INVALID);
    CHECK(rl_acquire(r, NAN, 0, NULL) == RL_INVALID);
    CHECK(rl_acquire(r, 1, 0, NULL) == RL_DENIED);
    CHECK(rl_acquire(r, 1, 0.002, NULL) == RL_TIMEOUT);
    atomic_bool cancel = true;
    CHECK(rl_acquire(r, 1, 1, &cancel) == RL_CANCELLED);
    rl_stats s = rl_snapshot(r);
    CHECK(s.outcomes[RL_DENIED] == 1 && s.outcomes[RL_TIMEOUT] == 1);
    CHECK(s.outcomes[RL_GRANTED] == 1 && s.queued == 0);
    CHECK(rl_reconfigure(r, 100, 4) == (mode != RL_SLIDING));
    rl_destroy(r);

    r = rl_create((rl_config){mode, 100, 1, 0});
    CHECK(r);
    CHECK(rl_acquire(r, 1, 0, NULL) == RL_GRANTED);
    CHECK(rl_acquire(r, 1, 1, NULL) == RL_GRANTED);
    rl_destroy(r);
    return 0;
}

typedef struct {
    rl_limiter *limiter;
    double cost;
    atomic_bool cancel;
    rl_result result;
} Job;

static void *acquire_once(void *data)
{
    Job *job = data;
    job->result = rl_acquire(job->limiter, job->cost, 3, &job->cancel);
    return NULL;
}

static bool wait_for_queue(rl_limiter *r, size_t count)
{
    for (int i = 0; i < 1000; i++) {
        if (rl_snapshot(r).queued == count) return true;
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    return false;
}

static int test_fifo(void)
{
    rl_limiter *r = rl_create((rl_config){RL_TOKEN, 0.001, 3, 0});
    CHECK(r && rl_acquire(r, 2, 0, NULL) == RL_GRANTED);
    Job jobs[] = {{.limiter = r, .cost = 3}, {.limiter = r, .cost = 2},
                  {.limiter = r, .cost = 1}};
    pthread_t workers[3];
    for (size_t i = 0; i < 3; i++) {
        atomic_init(&jobs[i].cancel, false);
        CHECK(!pthread_create(&workers[i], NULL, acquire_once, &jobs[i]));
        CHECK(wait_for_queue(r, i + 1));
    }
    CHECK(!rl_reconfigure(r, 1, 2));
    CHECK(rl_acquire(r, 0.5, 0, NULL) == RL_DENIED);
    atomic_store(&jobs[1].cancel, true);
    CHECK(!pthread_join(workers[1], NULL));
    CHECK(jobs[1].result == RL_CANCELLED && rl_snapshot(r).queued == 2);
    atomic_store(&jobs[0].cancel, true);
    CHECK(!pthread_join(workers[0], NULL));
    CHECK(!pthread_join(workers[2], NULL));
    CHECK(jobs[0].result == RL_CANCELLED && jobs[2].result == RL_GRANTED);
    CHECK(rl_snapshot(r).queued == 0 && rl_snapshot(r).peak_queue == 3);
    rl_destroy(r);
    return 0;
}

int self_test(void)
{
    CHECK(!rl_create((rl_config){RL_TOKEN, 0, 1, 0}));
    for (int mode = RL_TOKEN; mode <= RL_SLIDING; mode++) {
        CHECK(!test_budget((rl_algorithm)mode));
        CHECK(!test_mode((rl_algorithm)mode));
        printf("PASS mode %d: simulated clock, fractional costs, deadlines and refill\n", mode);
    }
    rl_limiter *r = rl_create((rl_config){RL_SLIDING, 0.01, 4, 1});
    CHECK(r && rl_acquire(r, 1, 0, NULL) == RL_GRANTED);
    CHECK(rl_acquire(r, 1, 0, NULL) == RL_DENIED);
    CHECK(rl_snapshot(r).event_limit_hits == 1 && rl_snapshot(r).active_events == 1);
    rl_destroy(r);
    CHECK(!test_fifo());
    puts("PASS event cap, FIFO, cancellation and reconfiguration");
    return 0;
}
