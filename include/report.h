#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "stats.h"

struct ramp_result;
struct timeline;
struct skew_result;
struct sess_result;

void stats_print(const worker_stats_t *s, double elapsed_sec, int num_templates,
                 int ws_mode);
/* ramp is NULL except for --ramp-p99, whose steps it adds; timeline likewise
   for --ramp-up and --idle, skew for --skew and sessions for --session-rate */
void stats_print_json(const worker_stats_t *s, double elapsed_sec,
                      int num_templates, int ws_mode,
                      const char *target, int num_connections, int num_threads,
                      int pipeline_depth, int duration_sec, double target_rate,
                      int no_catch_up,
                      const struct ramp_result *ramp, const struct timeline *timeline,
                      const struct skew_result *skew, const struct sess_result *sessions);
/* --rate only: target vs achieved rate, schedule lag (and with --no-catch-up the
   slots skipped), connections still open */
void stats_print_rate(const worker_stats_t *s, double elapsed_sec,
                      double target_rate, int num_connections, int no_catch_up);

void format_latency(char *buf, size_t sz, uint64_t us);
void format_count(char *buf, size_t sz, uint64_t n);
void format_bytes(char *buf, size_t sz, double bytes_per_sec);

static inline const char *plural(const uint64_t n)
{
    return n == 1 ? "" : "s";
}

/* n a second over sec seconds, 0 over none */
static inline double per_sec(const uint64_t n, const double sec)
{
    return sec > 0 ? n / sec : 0;
}
