#pragma once

#include <pthread.h>
#include <time.h>

#include "options.h"
#include "ramp.h"
#include "sessions.h"
#include "skew.h"
#include "timeline.h"
#include "worker.h"

/* Cleared by Ctrl-C, and as a run ends: every loop of the run, the workers'
   included, stops with it */
extern volatile int g_running;

struct run;

/* A worker thread and its share of the connections */
typedef struct thread_ctx {
    worker_t          worker;
    pthread_t         thread;
    const struct run *run;
    int               num_conns;
    int               num_active;     /* --idle: the rest of num_conns are idle */
    int               active_offset;
    int               ramp_floor;     /* --ramp-up: active connections opened first */
    int               conn_target;    /* --ramp-p99: the first step's share */
} thread_ctx_t;

/* A run: what it was set up from, its workers, and what it measured */
typedef struct run {
    const options_t *o;
    request_tpl_t   *templates;
    int              num_templates;
    thread_ctx_t    *ctxs;
    uint64_t         epoch_ns;      /* --rate: the clock every schedule is laid on */
    worker_stats_t   total;         /* the window the results describe, or with
                                       --ramp-p99 one step's... */
    double           elapsed;
    int              conns;         /* ...the connections it had... */
    double           rate;          /* ...and the rate it was offered */
    ramp_result_t    ramp;
    timeline_t       tl;
    skew_result_t    skew;
    sess_result_t    sess;
} run_t;

/* Print the banner and start the workers */
void run_start(run_t *r, const options_t *o, request_tpl_t *templates, int num_templates);

/* Stop the workers and wait for them; what they hold stays to be read */
void run_join(run_t *r);

/* The modes: --ramp-p99's and --session-rate's steps, or one window (the
   plain run, --skew and the timeline). -1 to report the run, or else the exit
   code. */
int  run_steps(run_t *r);
int  run_window(run_t *r);

/* Save the run to the history and print its results. Returns the exit code. */
int  run_report(run_t *r);

/* Free the run: its workers, joined, its templates and its results */
void run_free(run_t *r);

/* Ask every worker for `bits` (CTL_*) and wait until each has done it */
void ctl_all(thread_ctx_t *ctxs, int num_threads, int bits);

long ms_since(const struct timespec *t0);

/* Seconds from opened until the last worker copied its stats out (snap_at) */
double snap_elapsed(const thread_ctx_t *ctxs, int num_threads, const struct timespec *opened);

int  wait_settled(thread_ctx_t *ctxs, int num_threads, int target, int warmup_max_sec);

/* Sleep for ms, or until Ctrl-C */
void sleep_running(long ms);

/* Worker i's share of n connections, split the way -c is */
int  thread_share(int n, int num_threads, int i);

/* calloc and realloc, which end the run when memory runs out */
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t size);
