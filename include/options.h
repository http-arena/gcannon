#pragma once

#include <netinet/in.h>
#include <stdint.h>

#include "stats.h"

#define SKEW_LOOKS 16      /* --skew: readings of the CPU that answers each connection */
#define SKEW_CPUS  4096    /* CPU numbers a reading can name */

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

/* Every setting of the command line once it has been checked, and what the
   checks work out from them */
typedef struct options {
    const char *url;
    const char *raw_files;            /* --raw */
    const char *raw_dir;              /* --raw-dir: every file in it, one template each */
    char        host[256], path[1024];
    int         port;
    int         tls;
    const char *tls_sni;              /* the host's name; NULL for an address */
    struct sockaddr_in addr;
    struct sockaddr_in *addrs;        /* --addr-span: consecutive addresses from addr's */
    int         addr_span;

    int         num_connections;
    int         num_threads;
    int         duration_sec;
    int         pipeline_depth;
    int         requests_per_conn;    /* 0 = keep-alive forever */
    int         expected_status;
    double      rate;                 /* --rate: total req/s; 0 = closed loop */
    int         no_catch_up;          /* --no-catch-up: a late connection skips what it missed */
    uint64_t    interval_ns;          /* --rate: each connection sends once per interval... */
    uint64_t    slot_ns;              /* ...or with --ramp-up, each thread once per slot */
    int         connect_limit;        /* first attempts in flight per thread (for https,
                                         through the handshake) */
    int         warmup_max_sec;
    int         settle_sec;
    uint64_t    seed;                 /* --seed: the same placeholder values every run */
    int         ws_mode;
    const char *ws_message;
    int         recv_buf_size;
    int         cqe_latency;
    int         per_tpl_latency;
    int         tui_mode;
    int         json_mode;
    int         hist_buckets;         /* 0 = default (10) */

    ramp_plan_t ramp;                 /* --ramp-p99; x2 unless --ramp-step */
    int         ramp_up_sec;          /* --ramp-up */
    int         idle_count;           /* --idle: a count... */
    double      idle_pct;             /* ...or a share of -c */
    int         num_idle;             /* what --idle comes to; -c less these is... */
    int         num_active;           /* ...the connections that carry the load */
    int         floor_conns;          /* those open as the window starts */
    int         timeline_on;          /* --idle or --ramp-up */

    double      skew_pct;             /* --skew: of the server's CPUs, those quieted */
    int         skew_keep;            /* --skew-keep: ...or the number that keep their load */
    int         skew_active;          /* --skew-active: busy connections, 0 = all of theirs */
    int         skew_cost;            /* --skew-cost: move the second request, quiet nothing */
    int         skew_settle_sec;      /* --skew-settle */
    const char *skew_cpus;            /* --skew-cpus: the server's CPUs... */
    uint8_t     skew_mask[SKEW_CPUS]; /* ...as a mask */
    int         skew_on;
    const char *skew_flag;            /* the one given, for messages */

    const char *sess_rates;           /* --session-rate, as given... */
    const char *sess_requests;        /* --session-requests */
    const char *sess_think;           /* --session-think */
    const char *sess_mix;             /* --session-mix */
    int         sess_on;
    sess_plan_t sess_plan;            /* ...and parsed */

    /* which were given, for the checks */
    int seed_set, connect_limit_set, warmup_max_set, ramp_start_set, ramp_step_set,
        ramp_tries_set, ramp_up_set, idle_set, skew_settle_set;
} options_t;

/* The command line into o, checked as far as it can be before the target is
   resolved. -1 to go on, or else the exit code: --version, --clear-history,
   usage or a refusal, which it has printed. */
int options_parse(options_t *o, int argc, char **argv);

/* The URL into host, port, path and address, and whether this kernel can do
   https. -1 when it can't, or the host doesn't resolve. */
int options_target(options_t *o);

/* host's IPv4 address into addr; -1 (printed) when it has none */
int options_resolve(const char *host, struct sockaddr_in *addr);

/* The checks that need the templates (how many) and the target, and
   --addr-span's addresses. -1 on a refusal, which it has printed. */
int options_check_run(options_t *o, int num_templates);

void options_free(options_t *o);
