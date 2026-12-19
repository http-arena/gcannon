#pragma once

#include <stdint.h>
#include <stdio.h>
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

/* --skew-cost: one request's figures over one window */
typedef struct skew_tpl {
    uint64_t responses;
    double   ratio;            /* responses over what the window offered it */
    uint64_t p50_us, p99_us, p999_us;
} skew_tpl_t;

/* --skew: the even window, how the connections were grouped by the server CPU
   that answers them, and what went quiet. The results are the skewed window's. */
typedef struct skew_result {
    double   share_pct;        /* --skew: of the server's CPUs, those that go quiet... */
    int      keep;             /* ...or --skew-keep: the number that keep their load */
    int      active;           /* --skew-active: busy connections, 0 = all of theirs */
    int      settle_sec;       /* --skew-settle */
    const char *server_cpus;   /* --skew-cpus, NULL if not given */
    int      looks;            /* readings of the CPU that answers each connection */
    double   agreement;        /* readings naming a connection's usual CPU, of all */
    int      cpus;             /* server CPUs that answer connections */
    int      cpus_quiet;       /* ...whose connections went quiet */
    int      conns;            /* connections */
    int      conns_quiet;      /* ...that went quiet */
    int      conns_unplaced;   /* ...with no reading, a stray one, or reopened: quiet too */
    uint64_t quiet_closed;     /* quiet ones the server closed */
    uint64_t busy_closed;      /* busy ones the server closed, not reopened either */
    double   even_sec, even_rps;
    uint64_t even_p50_us, even_p99_us;
    double   ratio;            /* skewed req/s over even req/s */
    /* --skew-cost: nothing goes quiet. The busy ones switch to the second
       request and every other connection to the first; per request and
       window, its responses, their share of what was offered and latency */
    int      cost;
    int      cpus_switched;    /* the CPUs whose connections took the second request */
    int      conns_switched;   /* ...and the connections that did */
    skew_tpl_t even_tpl[2], skewed_tpl[2];
} skew_result_t;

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
                                  a request was lost twice or cut short */
    uint64_t retried;          /* requests sent again on a new connection, the
                                  server having closed theirs before answering */
    uint64_t open;             /* sessions open */
    uint64_t open_max;         /* ...and the most at once since the last snapshot */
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
    uint64_t       open, open_max, silent;
    uint64_t       requests, responses, samples;
    uint64_t       p50_us, p90_us, p99_us, p999_us;
    uint64_t       connect_p50_us, connect_p99_us, connect_samples;
    uint64_t       reconnects, retried;
    uint64_t       connect_errors, read_errors, timeouts;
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
    int                best;       /* the best window (lowest p99) of the last step
                                      that passed, -1 if none did */
    ramp_verdict_t     stop;       /* why the run ended: RAMP_END when every step ran */
    sess_row_t        *rows;
    int                num_rows;
} sess_result_t;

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
void stats_print(const worker_stats_t *s, double elapsed_sec, int num_templates,
                 int ws_mode);
/* ramp is NULL except for --ramp-p99, whose steps it adds; timeline likewise
   for --ramp-up and --idle, skew for --skew and sessions for --session-rate */
void stats_print_json(const worker_stats_t *s, double elapsed_sec,
                      int num_templates, int ws_mode,
                      const char *target, int num_connections, int num_threads,
                      int pipeline_depth, int duration_sec, double target_rate,
                      int no_catch_up,
                      const ramp_result_t *ramp, const timeline_t *timeline,
                      const skew_result_t *skew, const sess_result_t *sessions);
/* --rate only: target vs achieved rate, schedule lag (and with --no-catch-up the
   slots skipped), connections still open */
void stats_print_rate(const worker_stats_t *s, double elapsed_sec,
                      double target_rate, int num_connections, int no_catch_up);

/* --ramp-p99: the plan for the banner, the step table (a header, then one
   line per window as it is measured) and the outcome after the results */
void ramp_print_plan(int start, double factor, int increment, uint64_t p99_max_us);
void ramp_print_header(FILE *out);
void ramp_print_step(FILE *out, const ramp_step_t *st, uint64_t p99_max_us, int again);
void ramp_print_result(const ramp_result_t *r);

/* --ramp-up/--idle: counters, the table over time, and what came of the
   connections */
void idle_age_record(idle_stats_t *s, uint64_t age_us);
uint64_t idle_age_percentile(const idle_stats_t *s, double pct);
void idle_stats_merge(idle_stats_t *dst, const idle_stats_t *src);
void timeline_print_plan(const timeline_t *r);
void timeline_print_header(FILE *out, int has_idle);
void timeline_print_row(FILE *out, const timeline_row_t *row, int has_idle);
void timeline_print_result(const timeline_t *r);

/* --skew: the plan for the banner, and what came of it after the results */
void skew_print_plan(double share_pct, int keep, int active, int cost, int settle_sec,
                     const char *server_cpus);
void skew_print_result(const skew_result_t *r);

/* --session-rate: add src's counts to dst's. Across workers the open counts
   add up too; over time (later = 1) dst takes src's, the later ones, and the
   higher peak. */
void sess_stats_merge(sess_stats_t *dst, const sess_stats_t *src, int later);
/* The plan for the banner (the lists as given on the command line), the step
   table (a header, then a line per window as it is measured), a line of the
   timeline, and the outcome after the results */
void sess_print_plan(const sess_plan_t *p, const char *requests, const char *think,
                     const char *mix);
void sess_print_header(FILE *out, int num_templates);
void sess_print_step(FILE *out, const sess_step_t *st, uint64_t p99_max_us, int again);
void sess_print_row(FILE *out, const sess_row_t *row);
void sess_print_result(const sess_result_t *r);
