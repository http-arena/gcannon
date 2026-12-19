#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "stats.h"

struct run;

typedef struct ramp_plan {
    uint64_t p99_us;          /* the threshold; 0 = no ramp */
    int      start;           /* the first step's connections */
    double   factor;          /* x<factor> multiplies each step's connections... */
    int      increment;       /* ...or +<n> adds to them (factor is then 0) */
    int      ceiling;         /* -c, the last step */
    int      window_sec;      /* -d, each step's window */
    int      settle_sec;      /* --settle, before each step's window */
    int      warmup_max_sec;  /* --warmup-max, for each step's new connections */
    int      expected_status; /* -s */
    int      reconnect_quota; /* -r: reconnects are gcannon's own, not drops */
    int      tries;           /* --ramp-tries: the windows a failing step may take,
                                 and the last step, at -c, always takes */
} ramp_plan_t;

/* --ramp-p99: how a step's window went. A step passes on RAMP_OK; anything
   else fails it, checked in this order. The last three only end the ramp.
   --session-rate's steps fail the same ways, where they apply. */
typedef enum {
    RAMP_OK = 0,
    RAMP_SOCKETS,       /* connections that could not get a socket */
    RAMP_SETUP,         /* connections not set up within --warmup-max */
    RAMP_DROPPED,       /* connections the server closed (not counted with -r);
                           with --session-rate, sessions with no free slot */
    RAMP_RESPONSES,     /* no responses at all */
    RAMP_SILENT,        /* connections with no response all window */
    RAMP_STATUS,        /* responses with an unexpected status */
    RAMP_ERRORS,        /* connect or read errors, refused WebSocket upgrades */
    RAMP_P99,           /* p99 over the threshold */
    RAMP_CEILING,       /* every step passed, up to -c */
    RAMP_INTERRUPTED,   /* Ctrl-C */
    RAMP_END,           /* --session-rate: every step passed */
} ramp_verdict_t;

typedef struct ramp_step {
    int            connections;   /* the step's connection count */
    int            set_up;        /* ...of which settled before the window opened */
    int            retry;         /* the second window of a step whose first failed */
    ramp_verdict_t verdict;
    double         elapsed_sec;
    uint64_t       responses;
    uint64_t       samples;
    uint64_t       p50_us, p90_us, p99_us, p999_us;
    uint64_t       active;        /* connections open when the window closed */
    uint64_t       dead;          /* see conns_dead */
    uint64_t       silent;        /* see conns_silent */
    uint64_t       errors;        /* connect + read errors + refused upgrades */
    uint64_t       unexpected;    /* responses outside the expected status class */
    uint64_t       dropped;       /* connections the server closed, so reopened */
} ramp_step_t;

typedef struct ramp_result {
    uint64_t       p99_max_us;    /* the threshold */
    ramp_step_t   *steps;         /* every window measured, in order */
    int            num_steps;
    int            best;          /* the best window (lowest p99) of the last step
                                     that passed, -1 if none did */
    ramp_verdict_t stop;          /* why the ramp ended */
} ramp_result_t;

/* The word --json reports for a verdict */
const char *ramp_verdict_name(ramp_verdict_t v);
/* Why a window failed, for the verdicts --ramp-p99 and --session-rate
   describe alike: no responses, unexpected statuses, errors, p99. "" for the
   others, which each describes in its own words. */
void ramp_verdict_describe(char *buf, size_t sz, ramp_verdict_t v, uint64_t unexpected,
                           uint64_t errors, uint64_t p99_max_us);

/* The plan for the banner, the step table (a header, then one line per window
   as it is measured), the outcome after the results, and the JSON block */
void ramp_print_plan(int start, double factor, int increment, uint64_t p99_max_us);
void ramp_print_header(FILE *out);
void ramp_print_step(FILE *out, const ramp_step_t *st, uint64_t p99_max_us, int again);
void ramp_print_result(const ramp_result_t *r);
void ramp_print_json(const ramp_result_t *r);

/* --ramp-p99's steps: the stats the results describe, total or alt, or NULL
   when Ctrl-C came before the first window */
const worker_stats_t *run_ramp(struct run *r, worker_stats_t *alt);
