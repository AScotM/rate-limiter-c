/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef BUDGET_H
#define BUDGET_H
#include "rate_limiter.h"

typedef struct event Event;
typedef struct {
    rl_config config;
    double available;
    double last;
    Event *first;
    Event *last_event;
    size_t count;
} Budget;

/* Caller supplies monotonic seconds and holds the instance mutex. */
bool budget_valid(rl_config config);
void budget_init(Budget *budget, rl_config config, double now);
void budget_advance(Budget *budget, double now);
bool budget_full_log(const Budget *budget);
double budget_delay(const Budget *budget, double cost);
bool budget_spend(Budget *budget, double cost);
void budget_clear(Budget *budget);

#endif
