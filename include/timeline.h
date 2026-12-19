#pragma once

#include <stdint.h>
#include <stdio.h>
#include <time.h>

#include "stats.h"

struct run;

/* --ramp-up/--idle: one line of the table over time */
typedef struct timeline_row {
    double   t;                  /* when the interval ended, from the window opening */
    double   elapsed;
    double   rps;                /* active connections' responses per second */
    uint64_t p50_us, p99_us, p999_us;   /* ...and their latency, in the interval */
    uint64_t open_active;        /* connections open as it ended: the active... */
    uint64_t open_idle;          /* ...and the parked ones */
    uint64_t opened, answered, closed, failed;   /* idle, so far */
} timeline_row_t;

/* A stretch of the run: its length, and the active connections' figures in it */
typedef struct timeline_phase {
    double   sec;
    double   rps;
    uint64_t p50_us, p99_us, p999_us;
} timeline_phase_t;

typedef struct timeline {
    int               total_conns;   /* -c */
    int               num_active;    /* ...of which active */
    int               num_idle;      /* ...and idle (0 without --idle) */
    int               floor;         /* active connections opened in the warmup */
    int               ramp_sec;      /* --ramp-up; 0 = none */
    idle_stats_t     *merged;        /* --idle: every worker's, summed */
    uint64_t          pending;       /* idle: neither opened nor failed by the end */
    timeline_row_t   *rows;
    int               num_rows;
    int               has_ramp, has_hold;
    timeline_phase_t  ramp, hold;    /* while the connections open, and after */
} timeline_t;

/* The plan for the banner, the table over time (a header, then a line per
   interval), what came of the connections after the results, and the JSON
   blocks */
void timeline_print_plan(const timeline_t *t);
void timeline_print_header(FILE *out, int has_idle);
void timeline_print_row(FILE *out, const timeline_row_t *row, int has_idle);
void timeline_print_result(const timeline_t *t);
void timeline_print_json(const timeline_t *t);

/* Accumulated figures while the connections open, and after it. */
typedef struct timeline_run {
    worker_stats_t *cur;       /* one interval */
    worker_stats_t *ramp;      /* the ramp's intervals, merged */
    worker_stats_t *hold;      /* ...and those after it */
    double          ramp_sec, hold_sec;
} timeline_run_t;

/* The window, a line of the table per interval, and once the workers have
   stopped, the rest of the last interval and the two stretches */
void run_timeline(struct run *r, timeline_run_t *run, const struct timespec *opened);
void timeline_end(struct run *r, timeline_run_t *run);
