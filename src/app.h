/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef APP_H
#define APP_H
#include "rate_limiter.h"

typedef struct {
    rl_config config;
    size_t requests;
    size_t workers;
    size_t clients;
    double weight;
    double timeout;
    const char *format;
    bool dashboard;
} Options;

typedef struct {
    const Options *options;
    rl_limiter **limits;
    double *latencies;
    atomic_size_t next;
    atomic_size_t completed;
} Run;

void dashboard(const Run *run);
int report(const Run *run, double elapsed);
int self_test(void);
#endif
