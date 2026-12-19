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
    int                    window_sec;   /* -d */
    uint64_t               p99_us;       /* --ramp-p99, 0 = no threshold */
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

typedef struct sess_result {
    struct sess_step  *steps;      /* every window measured, in order */
    int                num_steps;
    int                best;       /* the passing window of the last step that
                                      passed, -1 if none did */
    ramp_verdict_t     stop;       /* why the run ended: RAMP_END when every step ran */
    struct sess_row   *rows;
    int                num_rows;
} sess_result_t;


/* The plan for the banner (the lists as given on the command line), the step
   table (a header, then a line per window as it is measured), a line of the
   timeline, the outcome after the results, and the JSON block */
void sess_print_plan(const struct run *r);
void sess_print_result(const struct run *r);
void sess_print_json(const struct run *r);

/* --session-rate's steps: the stats the results describe, total or alt, or
   NULL when Ctrl-C came before the first window */
const worker_stats_t *run_sessions(struct run *r, worker_stats_t *alt);
