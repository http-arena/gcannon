#pragma once

#include <stdint.h>
#include "constants.h"

/*
 * Two-tier latency histogram (~234KB per worker):
 *   Tier 1: 0–9999μs   at 1μs resolution   (10000 buckets)
 *   Tier 2: 10ms–5000ms at 100μs resolution (49900 buckets)
 * Anything > 5s goes into an overflow counter.
 */

#define TIER1_BUCKETS   10000   /* 0–9999μs, 1μs each */
#define TIER2_BUCKETS   49900   /* 10000–4999999μs, 100μs each */
#define TIER1_MAX_US    10000
#define TIER2_STEP_US   100
#define TIER2_MAX_US    (TIER1_MAX_US + TIER2_BUCKETS * TIER2_STEP_US)

/* Per-template latency histogram (same two-tier layout, heap-allocated) */
typedef struct latency_hist {
    uint32_t tier1[TIER1_BUCKETS];
    uint32_t tier2[TIER2_BUCKETS];
    uint32_t overflow;
    uint64_t count;
    uint64_t sum_us;
} latency_hist_t;

typedef struct worker_stats {
    uint64_t requests;
    uint64_t responses;
    uint64_t bytes_read;
    uint64_t connect_errors;
    uint64_t read_errors;
    uint64_t timeouts;
    uint64_t reconnects;
    uint64_t status_2xx;
    uint64_t status_3xx;
    uint64_t status_4xx;
    uint64_t status_5xx;
    uint64_t status_other;
    uint64_t ws_upgrades;
    uint64_t ws_upgrade_failures;  /* upgrades the server refused; kept out of
                                      status_* because those double as the frame
                                      count in WebSocket mode */
    uint32_t tier1[TIER1_BUCKETS];
    uint32_t tier2[TIER2_BUCKETS];
    uint32_t overflow;
    uint64_t latency_count;
    uint64_t latency_sum_us;
    /* indexed by a connection's stat_idx: its template, or with more than
       MAX_TRACKED_TEMPLATES templates the last slot, which nothing reports */
    uint64_t tpl_responses[MAX_TRACKED_TEMPLATES + 1];
    uint64_t tpl_responses_2xx[MAX_TRACKED_TEMPLATES + 1];
    latency_hist_t *tpl_latency;   /* per-template histograms (NULL if disabled) */
    int             num_tpl_latency;
    /* --rate only. A paced request is sent at its scheduled time or as soon
       after it as the connection is free; its latency counts from the
       schedule, so a send that ran late carries the delay in its latency. */
    uint64_t paced_sends;          /* requests sent on a schedule */
    uint64_t paced_late;           /* ...more than 1 ms after it */
    uint64_t paced_lag_max_us;     /* the largest schedule-to-send gap */
    uint64_t paced_skipped;        /* --no-catch-up: slots a connection that fell
                                      behind skipped instead of sending */
    uint64_t conns_active;         /* connections open when the worker stopped
                                      (--ramp-p99: when the step's window closed) */
    /* --ramp-p99 only, counted as a step's window closes */
    uint64_t conns_dead;           /* opened connections left without a socket:
                                      socket() failed, and they never retry */
    uint64_t conns_silent;         /* connections still waiting, past the
                                      threshold, on a request sent before the
                                      window opened: no response all window */
} worker_stats_t;

/* --idle: connections that send one request and are then left alone. Counted
   apart from worker_stats_t, whose figures describe the active connections
   only. */
typedef struct idle_counts {
    uint64_t opened;          /* up, and its one request sent */
    uint64_t answered;        /* ...and answered: parked from here on */
    uint64_t open_now;        /* parked, and not closed yet */
    uint64_t closed;          /* parked, then closed by the server */
    uint64_t failed;          /* never answered: could not connect, or the
                                 server closed it before the response */
    uint64_t connect_errors;  /* ...of which could not connect (or handshake) */
    uint64_t read_errors;     /* ...of which failed reading or parsing it */
    uint64_t bad_status;      /* answered outside the expected class (-s) */
    uint64_t unsolicited;     /* parked connections the server sent data to */
} idle_counts_t;

#define IDLE_AGE_STEP_US  100000   /* how long a parked connection stayed open
                                      before the server closed it: 100 ms... */
#define IDLE_AGE_BUCKETS  36000    /* ...buckets, up to an hour */

typedef struct idle_stats {
    idle_counts_t  c;
    uint64_t       age_count, age_min_us, age_max_us;
    uint32_t       age_hist[IDLE_AGE_BUCKETS];
    uint32_t       age_overflow;
    latency_hist_t first;        /* request sent to response, of the one request */
} idle_stats_t;

void stats_record_latency(worker_stats_t *s, uint64_t latency_us);
void hist_record(latency_hist_t *h, uint64_t latency_us);
void hist_merge(latency_hist_t *dst, const latency_hist_t *src);
uint64_t hist_percentile(const latency_hist_t *h, double pct);
void stats_merge(worker_stats_t *dst, const worker_stats_t *src);
/* Zero s, keeping its per-template histograms (zeroed too) */
void stats_clear(worker_stats_t *s);
/* Copy src into dst, per-template histograms included, into dst's own */
void stats_copy(worker_stats_t *dst, const worker_stats_t *src);
uint64_t stats_percentile(const worker_stats_t *s, double pct);

void idle_age_record(idle_stats_t *s, uint64_t age_us);
uint64_t idle_age_percentile(const idle_stats_t *s, double pct);
void idle_stats_merge(idle_stats_t *dst, const idle_stats_t *src);

/* A zeroed worker_stats_t, with per-template histograms if there are several;
   out of memory ends the run */
worker_stats_t *stats_new(int num_templates);
void stats_free(worker_stats_t *s);

/* Responses outside the expected status class (-s). In WebSocket mode every
   frame counts as a 2xx. */
uint64_t unexpected_responses(const worker_stats_t *s, int expected_status);
