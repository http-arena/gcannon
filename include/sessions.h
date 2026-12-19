#pragma once

#include <stdint.h>
#include <stdio.h>
#include "constants.h"
#include "ramp.h"
#include "stats.h"

struct run;

/* --session-rate: what sessions are drawn from. Each list is picked from by
   weight; cum is the share of the list's weight up to and including the
   entry. */
typedef struct sess_requests {
    int      lo, hi;           /* a session sends lo..hi requests, any of them alike */
    double   weight, cum;
} sess_requests_t;

typedef struct sess_think {
    uint64_t mean_ns;          /* the gap before a session's next request is
                                  exponential with this mean; 0 = none */
    double   weight, cum;
} sess_think_t;

typedef struct sess_plan {
    const int             *rates;        /* new sessions a second, one step each */
    int                    num_rates;
    int                    settle_sec;   /* --settle, before each step's window */
    int                    window_sec;   /* -d */
    int                    tries;        /* --ramp-tries: windows a failing step may take */
    uint64_t               p99_us;       /* --ramp-p99, 0 = no threshold */
    int                    expected_status;
    int                    max_open;     /* -c */
    const sess_requests_t *req;
    int                    num_req;
    const sess_think_t    *think;
    int                    num_think;
    const double          *mix;          /* --session-mix: a weight per template... */
    const double          *mix_cum;      /* ...and their running shares */
    int                    num_mix;
} sess_plan_t;

/* --session-rate: what one worker's sessions came to since its last
   snapshot, and how many are open */
typedef struct sess_stats {
    uint64_t arrivals;         /* sessions that arrived... */
    uint64_t dropped;          /* ...of which found every slot (-c) taken */
    uint64_t completed;        /* sessions that got every response they asked for */
    uint64_t failed;           /* ...and those given up: they could not connect, or
                                  a request was lost and not sent again (twice,
                                  cut short, or not idempotent) */
    uint64_t retried;          /* requests sent again on a new connection: theirs
                                  closed before any answer, or a 408 crossed them */
    uint64_t open;             /* sessions open */
    uint64_t silent;           /* at the snapshot: open sessions whose request has
                                  waited -d or more */
    latency_hist_t connect;    /* from a session's arrival until its connection is
                                  up (and keyed, over https) */
} sess_stats_t;

/* --session-rate: one template's figures in a window */
typedef struct sess_tpl {
    uint64_t responses;
    uint64_t p50_us, p99_us, p999_us;
} sess_tpl_t;

/* --session-rate: one window of a step */
typedef struct sess_step {
    int            step;           /* 1-based; a window measured again keeps it */
    int            rate;
    int            retry;          /* a later window of a step whose first failed */
    ramp_verdict_t verdict;
    double         elapsed_sec;
    uint64_t       arrivals, dropped, completed, failed;
    uint64_t       open, silent;
    uint64_t       requests, responses, samples;
    uint64_t       p50_us, p90_us, p99_us, p999_us;
    uint64_t       connect_p50_us, connect_p99_us, connect_samples;
    uint64_t       reconnects, retried;
    uint64_t       connect_errors, read_errors;
    uint64_t       status_2xx, status_3xx, status_4xx, status_5xx, status_other;
    uint64_t       unexpected;     /* responses outside the expected status class */
    int            num_tpl;
    sess_tpl_t     tpl[MAX_TRACKED_TEMPLATES];
} sess_step_t;

/* --session-rate: a line of the timeline */
typedef struct sess_row {
    double   t;                /* when it was cut, from the first step's start */
    int      step;
    uint64_t open;             /* sessions open then */
    uint64_t arrivals, completed;   /* in the interval */
    double   rps;
    uint64_t p50_us, p99_us;
} sess_row_t;

typedef struct sess_result {
    const sess_plan_t *plan;
    sess_step_t       *steps;      /* every window measured, in order */
    int                num_steps;
    int                best;       /* the passing window of the last step that
                                      passed, -1 if none did */
    ramp_verdict_t     stop;       /* why the run ended: RAMP_END when every step ran */
    sess_row_t        *rows;
    int                num_rows;
} sess_result_t;

/* Add src's counts to dst's. Across workers the open counts add up too; over
   time (later = 1) dst takes src's, the later ones. */
void sess_stats_merge(sess_stats_t *dst, const sess_stats_t *src, int later);

/* The plan for the banner (the lists as given on the command line), the step
   table (a header, then a line per window as it is measured), a line of the
   timeline, the outcome after the results, and the JSON block */
void sess_print_plan(const sess_plan_t *p, const char *requests, const char *think,
                     const char *mix);
void sess_print_header(FILE *out, int num_templates);
void sess_print_step(FILE *out, const sess_step_t *st, uint64_t p99_max_us, int again);
void sess_print_row(FILE *out, const sess_row_t *row);
void sess_print_result(const sess_result_t *r);
void sess_print_json(const sess_result_t *r);

/* --session-rate's steps: the stats the results describe, total or alt, or
   NULL when Ctrl-C came before the first window */
const worker_stats_t *run_sessions(struct run *r, worker_stats_t *alt);
