/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app.h"
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "Signal handling needs lock-free atomic_bool");
static atomic_bool stopped = false;

static void stop_workers(int signal_number)
{
    (void)signal_number;
    atomic_store(&stopped, true);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void usage(const char *program)
{
    printf("Usage: %s [options]\n"
           "  --algorithm token|leaky|sliding   default token\n"
           "  --rate N        tokens per second per client (5)\n"
           "  --capacity N    burst per client (10)\n"
           "  --weight N      tokens per request (1)\n"
           "  --timeout N     seconds per request (5), zero skips waiting\n"
           "  --requests N    total jobs, 0..1000000 (20)\n"
           "  --workers N     threads, 1..256 (4)\n"
           "  --clients N     independent budgets, 1..1024 (1)\n"
           "  --max-events N  live sliding grants per client (100000)\n"
           "  --format text|json|csv|prometheus\n"
           "  --dashboard     show live counters on a terminal\n"
           "  --test | --version | --help\n", program);
}

static bool integer(double value, double minimum, double maximum)
{
    return value >= minimum && value <= maximum && floor(value) == value;
}

static bool set_option(Options *opt, const char *key, const char *value)
{
    if (!strcmp(key, "--algorithm")) {
        if (!strcmp(value, "token")) opt->config.algorithm = RL_TOKEN;
        else if (!strcmp(value, "leaky")) opt->config.algorithm = RL_LEAKY;
        else if (!strcmp(value, "sliding")) opt->config.algorithm = RL_SLIDING;
        else return false;
        return true;
    }
    if (!strcmp(key, "--format")) {
        opt->format = value;
        return !strcmp(value, "json") || !strcmp(value, "text") ||
               !strcmp(value, "csv") || !strcmp(value, "prometheus");
    }

    char *end;
    errno = 0;
    double n = strtod(value, &end);
    if (errno || end == value || *end || !isfinite(n)) {
        return false;
    }
    if (!strcmp(key, "--rate") && n > 0) opt->config.rate = n;
    else if (!strcmp(key, "--capacity") && n > 0) opt->config.capacity = n;
    else if (!strcmp(key, "--weight") && n > 0) opt->weight = n;
    else if (!strcmp(key, "--timeout") && n >= 0) opt->timeout = n;
    else if (!strcmp(key, "--workers") && integer(n, 1, 256)) opt->workers = (size_t)n;
    else if (!strcmp(key, "--clients") && integer(n, 1, 1024)) opt->clients = (size_t)n;
    else if (!strcmp(key, "--requests") && integer(n, 0, 1000000)) opt->requests = (size_t)n;
    else if (!strcmp(key, "--max-events") && integer(n, 1, 1000000)) opt->config.max_events = (size_t)n;
    else return false;
    return true;
}

static void *worker(void *data)
{
    Run *run = data;
    const Options *opt = run->options;
    while (!atomic_load(&stopped)) {
        size_t index = atomic_fetch_add(&run->next, 1);
        if (index >= opt->requests) break;
        rl_limiter *client = run->limits[index % opt->clients];
        double start = now();
        rl_acquire(client, opt->weight, opt->timeout, &stopped);
        run->latencies[index] = now() - start;
        atomic_fetch_add(&run->completed, 1);
    }
    return NULL;
}

static int execute(Run *run)
{
    const Options *opt = run->options;
    pthread_t threads[256];
    size_t started = 0;
    bool failed = false;
    double start = now();
    while (started < opt->workers && !atomic_load(&stopped)) {
        int error = pthread_create(&threads[started], NULL, worker, run);
        if (error) {
            fprintf(stderr, "Cannot start worker: %s\n", strerror(error));
            failed = true;
            atomic_store(&stopped, true);
            break;
        }
        started++;
    }

    if (opt->dashboard && isatty(STDERR_FILENO)) {
        while (!atomic_load(&stopped) && atomic_load(&run->completed) < opt->requests) {
            dashboard(run);
            nanosleep(&(struct timespec){.tv_nsec = 100000000}, NULL);
        }
        dashboard(run);
        fputc('\n', stderr);
    }
    for (size_t i = 0; i < started; i++) {
        pthread_join(threads[i], NULL);
    }
    int result = report(run, now() - start);
    if (failed) return 1;
    return atomic_load(&stopped) ? 130 : result;
}

static int simulate(const Options *opt)
{
    Run run = {.options = opt};
    atomic_init(&run.next, 0);
    atomic_init(&run.completed, 0);
    run.limits = calloc(opt->clients, sizeof *run.limits);
    run.latencies = calloc(opt->requests ? opt->requests : 1, sizeof *run.latencies);
    int status = 1;
    if (!run.limits || !run.latencies) {
        perror("Allocation failed");
        goto cleanup;
    }
    for (size_t i = 0; i < opt->clients; i++) {
        run.limits[i] = rl_create(opt->config);
        if (!run.limits[i]) {
            perror("Cannot initialize limiter");
            goto cleanup;
        }
    }
    status = execute(&run);
cleanup:
    if (run.limits) {
        for (size_t i = 0; i < opt->clients; i++) rl_destroy(run.limits[i]);
    }
    free(run.limits);
    free(run.latencies);
    return status;
}

int main(int argc, char **argv)
{
    Options opt = {
        .config = {.algorithm = RL_TOKEN, .rate = 5, .capacity = 10, .max_events = 100000},
        .requests = 20, .workers = 4, .clients = 1, .timeout = 5, .weight = 1, .format = "text"
    };
    for (int i = 1; i < argc; i++) {
        const char *key = argv[i];
        if (!strcmp(key, "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(key, "--version")) {
            puts("rate-limiter-c 2.0.0");
            return 0;
        }
        if (!strcmp(key, "--test")) return self_test();
        if (!strcmp(key, "--dashboard")) {
            opt.dashboard = true;
        } else if (++i >= argc || !set_option(&opt, key, argv[i])) {
            fprintf(stderr, "Invalid option or value: %s. See --help.\n", key);
            return 2;
        }
    }
    if (opt.weight > opt.config.capacity) {
        fputs("Request weight exceeds capacity\n", stderr);
        return 2;
    }
    struct sigaction action = {.sa_handler = stop_workers};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    int status = simulate(&opt);
    if (fflush(stdout) == EOF || ferror(stdout)) {
        fputs("Could not write complete report\n", stderr);
        return 1;
    }
    return status;
}
