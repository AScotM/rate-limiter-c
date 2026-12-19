/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "budget.h"
#include <math.h>
#include <stdlib.h>

struct event {
    double time;
    double cost;
    Event *next;
};

bool budget_valid(rl_config config)
{
    if (config.algorithm < RL_TOKEN || config.algorithm > RL_SLIDING ||
        !isfinite(config.capacity) || config.capacity <= 0 ||
        !isfinite(config.rate) || config.rate <= 0) {
        return false;
    }
    double window = config.capacity / config.rate;
    return isfinite(window) && window > 0;
}

void budget_init(Budget *budget, rl_config config, double now)
{
    if (!config.max_events) {
        config.max_events = 100000;
    }
    *budget = (Budget){.config = config, .available = config.capacity, .last = now};
}

static void remove_first(Budget *budget)
{
    Event *expired = budget->first;
    budget->first = expired->next;
    budget->count--;
    if (!budget->first) {
        budget->last_event = NULL;
    }
    free(expired);
}

void budget_advance(Budget *budget, double now)
{
    if (now <= budget->last) {
        return;
    }
    double elapsed = now - budget->last;
    budget->last = now;
    double capacity = budget->config.capacity;
    double rate = budget->config.rate;

    if (budget->config.algorithm == RL_SLIDING) {
        double window = capacity / rate;
        while (budget->first && now - budget->first->time >= window) {
            budget->available = fmin(capacity, budget->available + budget->first->cost);
            remove_first(budget);
        }
        if (!budget->first) {
            budget->available = capacity;
        }
    } else {
        /* Leaky debt equals capacity minus available credit. Both meters
         * use the same refill calculation to avoid subtractive rounding. */
        budget->available = fmin(capacity, budget->available + elapsed * rate);
    }
}

bool budget_full_log(const Budget *budget)
{
    return budget->config.algorithm == RL_SLIDING &&
           budget->count >= budget->config.max_events;
}

double budget_delay(const Budget *budget, double cost)
{
    if (budget->config.algorithm != RL_SLIDING) {
        return fmax(0, cost - budget->available) / budget->config.rate;
    }
    /* Wake on the oldest expiry, then reevaluate the next weighted grant.
     * This keeps each estimate constant-time, including large windows. */
    if (!budget->first || (!budget_full_log(budget) && cost <= budget->available)) {
        return 0;
    }
    return budget->config.capacity / budget->config.rate -
           (budget->last - budget->first->time);
}

bool budget_spend(Budget *budget, double cost)
{
    if (cost > budget->available || budget_full_log(budget)) {
        return false;
    }
    if (budget->config.algorithm == RL_SLIDING) {
        Event *event = malloc(sizeof *event);
        if (!event) {
            return false;
        }
        *event = (Event){.time = budget->last, .cost = cost};
        if (budget->last_event) {
            budget->last_event->next = event;
        } else {
            budget->first = event;
        }
        budget->last_event = event;
        budget->count++;
    }
    budget->available -= cost;
    return true;
}

void budget_clear(Budget *budget)
{
    while (budget->first) {
        remove_first(budget);
    }
}
