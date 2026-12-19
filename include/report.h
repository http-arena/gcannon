#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "stats.h"

struct run;

void stats_print(const worker_stats_t *s, double elapsed_sec, int num_templates,
                 int ws_mode);
/* The run's --json, with its mode's block */
void report_json(const struct run *r);
/* --rate only: target vs achieved rate, schedule lag (and with --no-catch-up the
   slots skipped), connections still open */
void stats_print_rate(const worker_stats_t *s, double elapsed_sec,
                      double target_rate, int num_connections, int no_catch_up);

void format_latency(char *buf, size_t sz, uint64_t us);
void format_count(char *buf, size_t sz, uint64_t n);
void format_bytes(char *buf, size_t sz, double bytes_per_sec);
/* A window's req/s, p50, p90, p99 and p99.9, as the step tables give them */
void format_window(char col[5][32], const window_figs_t *w);

static inline const char *plural(const uint64_t n)
{
    return n == 1 ? "" : "s";
}

/* n a second over sec seconds, 0 over none */
static inline double per_sec(const uint64_t n, const double sec)
{
    return sec > 0 ? n / sec : 0;
}
