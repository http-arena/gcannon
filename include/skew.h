#pragma once

#include <stdint.h>

#define SKEW_LOOKS 16      /* readings of the CPU that answers each connection */
#define SKEW_CPUS  4096    /* CPU numbers a reading can name */

struct run;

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

/* The plan for the banner, what came of it after the results, and the JSON
   block */
void skew_print_plan(double share_pct, int keep, int active, int cost, int settle_sec,
                     const char *server_cpus);
void skew_print_result(const skew_result_t *r);
void skew_print_json(const skew_result_t *r);

/* Before the skewed window: the even one, the readings and the quiet
   connections. 0, or -1 when the run can't go on. */
int  run_skew(struct run *r);
/* After it, once the workers have stopped and total holds the window */
void skew_end(struct run *r);
