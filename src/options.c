#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "options.h"
#include "constants.h"
#include "history.h"
#include "ktls.h"

/* A duration in seconds: "30", "30s" or "2m" */
static int parse_duration(const char *s)
{
    const int val = atoi(s);
    const int len = strlen(s);
    if (len > 0 && (s[len-1] == 's' || s[len-1] == 'S'))
        return val;
    if (len > 0 && (s[len-1] == 'm' || s[len-1] == 'M'))
        return val * 60;
    return val;
}

/* "5ms", "500us", "1.5s" -> microseconds. The unit is required: a bare number
   means seconds everywhere else on the command line. */
static int parse_latency(const char *s, uint64_t *out_us)
{
    char *end;
    errno = 0;
    const double v = strtod(s, &end);
    if (end == s || errno || !(v > 0))
        return -1;
    double us;
    if (strcmp(end, "us") == 0)      us = v;
    else if (strcmp(end, "ms") == 0) us = v * 1e3;
    else if (strcmp(end, "s") == 0)  us = v * 1e6;
    else                             return -1;
    if (!(us >= 1) || us > 1e12)
        return -1;
    *out_us = (uint64_t)(us + 0.5);
    return 0;
}

/* "x2" (x1.5, ...) multiplies each step's connections, "+256" adds to them */
static int parse_ramp_step(const char *s, double *factor, int *increment)
{
    char *end;
    errno = 0;
    if (s[0] == 'x' || s[0] == 'X') {
        const double f = strtod(s + 1, &end);
        if (end == s + 1 || *end || errno || !(f > 1.0) || f > 1e6)
            return -1;
        *factor = f;
        *increment = 0;
        return 0;
    }
    if (s[0] == '+') {
        const long n = strtol(s + 1, &end, 10);
        if (end == s + 1 || *end || errno || n < 1 || n > INT_MAX)
            return -1;
        *factor = 0;
        *increment = (int)n;
        return 0;
    }
    return -1;
}

/* "900000" -> the count, "90%" -> that share of -c once it is known */
static int parse_idle(const char *s, int *count, double *pct)
{
    char *end;
    errno = 0;
    *count = -1;
    *pct = 0;
    const double v = strtod(s, &end);
    if (end == s || errno || !(v > 0))
        return -1;
    if (strcmp(end, "%") == 0) {
        if (v > 100) return -1;
        *pct = v;
        return 0;
    }
    if (*end != '\0' || v > INT_MAX || v != (double)(long)v)
        return -1;
    *count = (int)v;
    return 0;
}

/* "50%" or "50": the share of the server's CPUs whose connections go quiet */
static int parse_skew(const char *s, double *pct)
{
    char *end;
    errno = 0;
    const double v = strtod(s, &end);
    if (end == s || errno || !(v > 0) || !(v < 100))
        return -1;
    if (*end == '%')
        end++;
    if (*end != '\0')
        return -1;
    *pct = v;
    return 0;
}

/* A count: digits only, 1 to max. -1 when it isn't one. */
static int parse_count(const char *s, const long max, int *out)
{
    if (*s < '0' || *s > '9')
        return -1;
    char *end;
    errno = 0;
    const long v = strtol(s, &end, 10);
    if (errno || *end != '\0' || v < 1 || v > max)
        return -1;
    *out = (int)v;
    return 0;
}

/* "0-31,64-95": CPU numbers and ranges, comma-separated, into mask (SKEW_CPUS
   of them). -1 when it isn't one. */
static int parse_cpu_list(const char *s, uint8_t *mask)
{
    memset(mask, 0, SKEW_CPUS);
    const char *p = s;
    for (;;) {
        char *end;
        if (*p < '0' || *p > '9')
            return -1;
        errno = 0;
        const long a = strtol(p, &end, 10);
        if (errno || a >= SKEW_CPUS)
            return -1;
        long b = a;
        p = end;
        if (*p == '-') {
            const char *q = p + 1;
            if (*q < '0' || *q > '9')
                return -1;
            errno = 0;
            b = strtol(q, &end, 10);
            if (errno || b < a || b >= SKEW_CPUS)
                return -1;
            p = end;
        }
        for (long c = a; c <= b; c++)
            mask[c] = 1;
        if (*p == '\0')
            return 0;
        if (*p != ',')
            return -1;
        p++;
    }
}

/* The items of a comma-separated list, which may have empty ones */
static int count_items(const char *s)
{
    int n = 1;
    for (; *s; s++)
        n += *s == ',';
    return n;
}

/* A weight: a positive number, nothing (a space, a sign) before its digits */
static int parse_weight(const char *s, double *w)
{
    char *end;
    errno = 0;
    *w = strtod(s, &end);
    return !isdigit((unsigned char)*s) || *end || errno || !(*w > 0) || *w > 1e12 ? -1 : 0;
}

/* Cut an item's ":<weight>" off (1 without one) */
static int split_weight(char *item, double *w)
{
    char *colon = strchr(item, ':');
    *w = 1;
    if (!colon)
        return 0;
    *colon = '\0';
    return parse_weight(colon + 1, w);
}

/* A comma-separated list, each item parsed into out by item(out, k, text):
   how many there are, or -1 if one doesn't parse */
static int parse_list(const char *s, int (*item)(void *out, int k, char *text), void *out)
{
    char *dup = strdup(s), *p = dup, *text;
    int n = 0;
    if (!dup)
        return -1;
    while (n >= 0 && (text = strsep(&p, ",")))
        n = item(out, n, text) < 0 ? -1 : n + 1;
    free(dup);
    return n;
}

/* --session-rate's items: new sessions a second, a step each */
static int rate_item(void *out, const int k, char *text)
{
    return parse_count(text, 10000000, &((int *)out)[k]);
}

/* --session-requests' items: a range of counts ("1-9:20") or one count
   ("25:15"), with a weight */
static int requests_item(void *out, const int k, char *text)
{
    sess_requests_t *r = &((sess_requests_t *)out)[k];
    char *dash = strchr(text, '-');
    if (dash)
        *dash = '\0';
    if (split_weight(dash ? dash + 1 : text, &r->weight) < 0 ||
        parse_count(text, 1000000000, &r->lo) < 0 ||
        (dash && parse_count(dash + 1, 1000000000, &r->hi) < 0))
        return -1;
    if (!dash)
        r->hi = r->lo;
    return r->hi < r->lo ? -1 : 0;
}

/* --session-think's items: the mean of an exponential gap ("250ms"), with a
   weight ("10ms:50"); 0, with a unit or without, is no gap */
static int think_item(void *out, const int k, char *text)
{
    sess_think_t *t = &((sess_think_t *)out)[k];
    uint64_t us = 0;
    char *end;
    if (split_weight(text, &t->weight) < 0 || !isdigit((unsigned char)*text))
        return -1;
    if (strtod(text, &end) != 0) {
        if (parse_latency(text, &us) < 0)
            return -1;
    } else if (*end && strcmp(end, "us") && strcmp(end, "ms") && strcmp(end, "s")) {
        return -1;
    }
    t->mean_ns = us * 1000;
    return 0;
}

/* --session-mix's items: a template's weight */
static int mix_item(void *out, const int k, char *text)
{
    return parse_weight(text, &((double *)out)[k]);
}

/* -1 to go on, or the exit code */
static int parse_args(options_t *o, const int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            o->url = argv[i];
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            o->num_connections = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            o->num_threads = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            o->duration_sec = parse_duration(argv[++i]);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            o->pipeline_depth = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            o->requests_per_conn = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            o->expected_status = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--raw") == 0 || strcmp(argv[i], "-R") == 0) && i + 1 < argc) {
            o->raw_files = argv[++i];
        } else if (strcmp(argv[i], "--raw-dir") == 0 && i + 1 < argc) {
            o->raw_dir = argv[++i];
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            errno = 0;
            const unsigned long long n = isdigit((unsigned char)v[0]) ? strtoull(v, &end, 10) : 0;
            if (!isdigit((unsigned char)v[0]) || !end || *end || errno == ERANGE) {
                fprintf(stderr, "Error: --seed takes an unsigned 64-bit integer (got '%s')\n", v);
                return 1;
            }
            o->seed = (uint64_t)n;
            o->seed_set = 1;
        } else if (strcmp(argv[i], "--ws") == 0) {
            o->ws_mode = 1;
        } else if (strcmp(argv[i], "--ws-msg") == 0 && i + 1 < argc) {
            o->ws_message = argv[++i];
            o->ws_mode = 1;
        } else if (strcmp(argv[i], "--tui") == 0) {
            o->tui_mode = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            o->json_mode = 1;
        } else if ((strcmp(argv[i], "--buckets") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc) {
            o->hist_buckets = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--cqe-latency") == 0) {
            o->cqe_latency = 1;
        } else if (strcmp(argv[i], "--recv-buf") == 0 && i + 1 < argc) {
            o->recv_buf_size = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--per-tpl-latency") == 0) {
            o->per_tpl_latency = 1;
        } else if (strcmp(argv[i], "--no-catch-up") == 0) {
            o->no_catch_up = 1;
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            o->rate = atof(argv[++i]);
            if (o->rate <= 0) {
                fprintf(stderr, "Error: --rate must be a positive number of requests/s\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--addr-span") == 0 && i + 1 < argc) {
            o->addr_span = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--connect-limit") == 0 && i + 1 < argc) {
            o->connect_limit = atoi(argv[++i]);
            o->connect_limit_set = 1;
        } else if (strcmp(argv[i], "--session-rate") == 0 && i + 1 < argc) {
            o->sess_rates = argv[++i];
        } else if (strcmp(argv[i], "--session-requests") == 0 && i + 1 < argc) {
            o->sess_requests = argv[++i];
        } else if (strcmp(argv[i], "--session-think") == 0 && i + 1 < argc) {
            o->sess_think = argv[++i];
        } else if (strcmp(argv[i], "--session-mix") == 0 && i + 1 < argc) {
            o->sess_mix = argv[++i];
        } else if (strcmp(argv[i], "--warmup-max") == 0 && i + 1 < argc) {
            o->warmup_max_sec = parse_duration(argv[++i]);
            o->warmup_max_set = 1;
        } else if (strcmp(argv[i], "--settle") == 0 && i + 1 < argc) {
            o->settle_sec = parse_duration(argv[++i]);
        } else if (strcmp(argv[i], "--ramp-p99") == 0 && i + 1 < argc) {
            if (parse_latency(argv[++i], &o->ramp.p99_us) < 0) {
                fprintf(stderr, "Error: --ramp-p99 takes a latency with its unit, "
                                "like 5ms, 500us or 1.5s (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--ramp") == 0 && i + 1 < argc) {
            o->ramp.start = atoi(argv[++i]);
            o->ramp_start_set = 1;
        } else if (strcmp(argv[i], "--idle") == 0 && i + 1 < argc) {
            if (parse_idle(argv[++i], &o->idle_count, &o->idle_pct) < 0) {
                fprintf(stderr, "Error: --idle takes a number of connections or a "
                                "percentage of -c, like 900000 or 90%% (got '%s')\n", argv[i]);
                return 1;
            }
            o->idle_set = 1;
        } else if (strcmp(argv[i], "--ramp-up") == 0 && i + 1 < argc) {
            o->ramp_up_sec = parse_duration(argv[++i]);
            o->ramp_up_set = 1;
        } else if (strcmp(argv[i], "--ramp-step") == 0 && i + 1 < argc) {
            if (parse_ramp_step(argv[++i], &o->ramp.factor, &o->ramp.increment) < 0) {
                fprintf(stderr, "Error: --ramp-step takes x<factor> above 1 or "
                                "+<connections> (got '%s')\n", argv[i]);
                return 1;
            }
            o->ramp_step_set = 1;
        } else if (strcmp(argv[i], "--ramp-tries") == 0 && i + 1 < argc) {
            char *end;
            errno = 0;
            const long v = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || errno || v < 1 || v > 10) {
                fprintf(stderr, "Error: --ramp-tries takes a number of windows from 1 to 10 "
                                "(got '%s')\n", argv[i]);
                return 1;
            }
            o->ramp.tries = (int)v;
            o->ramp_tries_set = 1;
        } else if (strcmp(argv[i], "--skew") == 0 && i + 1 < argc) {
            if (parse_skew(argv[++i], &o->skew_pct) < 0) {
                fprintf(stderr, "Error: --skew takes a share of the server's CPUs, above 0 "
                                "and below 100%%, like 50%% (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-keep") == 0 && i + 1 < argc) {
            if (parse_count(argv[++i], SKEW_CPUS, &o->skew_keep) < 0) {
                fprintf(stderr, "Error: --skew-keep takes a number of the server's CPUs, "
                                "1 or more (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-active") == 0 && i + 1 < argc) {
            if (parse_count(argv[++i], INT_MAX, &o->skew_active) < 0) {
                fprintf(stderr, "Error: --skew-active takes a number of connections, "
                                "1 or more (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-settle") == 0 && i + 1 < argc) {
            o->skew_settle_sec = parse_duration(argv[++i]);
            o->skew_settle_set = 1;
        } else if (strcmp(argv[i], "--skew-cpus") == 0 && i + 1 < argc) {
            if (parse_cpu_list(argv[++i], o->skew_mask) < 0) {
                fprintf(stderr, "Error: --skew-cpus takes the server's CPUs as a list like "
                                "0-31,64-95 (got '%s')\n", argv[i]);
                return 1;
            }
            o->skew_cpus = argv[i];
        } else if (strcmp(argv[i], "--skew-cost") == 0) {
            o->skew_cost = 1;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("gcannon %s\n", GCANNON_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--clear-history") == 0) {
            history_clear();
            printf("Run history cleared.\n");
            return 0;
        } else {
            fprintf(stderr, "Usage: gcannon <url> -c <conns> -t <threads> "
                            "-d <duration> [-p <pipeline>] [-r <req/conn>] "
                            "[-s <status>] [-R|--raw file1,file2,...|--raw-dir <dir>] [--seed <n>] "
                            "[--ws [--ws-msg <message>]] [--tui] [--json] [-b <buckets>] "
                            "[--recv-buf <bytes>] [--cqe-latency] [--rate <req/s> [--no-catch-up]] "
                            "[--addr-span <n>] [--connect-limit <n>] "
                            "[--warmup-max <duration>] [--settle <duration>] "
                            "[--ramp-p99 <latency> [--ramp <conns>] [--ramp-step x2|+<n>] [--ramp-tries <n>]] "
                            "[--idle <conns>|<n>%%] [--ramp <conns> --ramp-up <duration>] "
                            "[--skew <n>%%|--skew-keep <n> [--skew-active <n> [--skew-cost]] "
                            "[--skew-settle <duration>] [--skew-cpus <list>]] "
                            "[--session-rate <r1,r2,...> --session-requests <n|lo-hi:w,...> "
                            "[--session-think <dur|dur:w,...>] [--session-mix <w1,w2,...>]] "
                            "[--version]\n");
            return 1;
        }
    }
    return -1;
}

static int check_counts(const options_t *o)
{
    if (o->raw_files && o->raw_dir) {
        fprintf(stderr, "Error: --raw and --raw-dir cannot be combined\n");
        return -1;
    }
    if (!o->url && !o->raw_files && !o->raw_dir) {
        fprintf(stderr, "Usage: gcannon <url> -c <conns> -t <threads> "
                        "-d <duration> [-p <pipeline>] [-r <req/conn>] "
                        "[-R|--raw file1,file2,...|--raw-dir <dir>] [--tui] [--json]\n");
        return -1;
    }

    /* Validate counts before anything derives from them. num_threads in
       particular is a divisor below, so -t 0 used to die with SIGFPE. */
    if (o->num_threads < 1) {
        fprintf(stderr, "Error: -t must be at least 1 (got %d)\n", o->num_threads);
        return -1;
    }
    if (o->num_connections < 1) {
        fprintf(stderr, "Error: -c must be at least 1 (got %d)\n", o->num_connections);
        return -1;
    }
    if (o->pipeline_depth < 1) {
        fprintf(stderr, "Error: -p must be at least 1 (got %d)\n", o->pipeline_depth);
        return -1;
    }
    if (o->duration_sec < 1) {
        fprintf(stderr, "Error: -d must be at least 1 second (got %d)\n", o->duration_sec);
        return -1;
    }
    if (o->requests_per_conn < 0) {
        fprintf(stderr, "Error: -r must not be negative (got %d)\n", o->requests_per_conn);
        return -1;
    }
    if (o->num_connections < o->num_threads) {
        /* Threads past the remainder would get zero connections and spin in
           the event loop doing nothing, quietly producing a slower run than
           the flags suggest. */
        fprintf(stderr, "Error: -c (%d) must be at least -t (%d); every thread "
                        "needs at least one connection\n",
                o->num_connections, o->num_threads);
        return -1;
    }
    return 0;
}

/* --session-rate: sessions arrive, send their requests one at a time and
   leave, so -c is the most open at once, -d and --settle are each step's,
   and --ramp-p99 only a step's threshold. Its steps are its ramp, and its
   sessions open and close their connections as they come and go, so
   nothing that shapes a fixed fleet applies. */
static int check_sessions(options_t *o)
{
    o->sess_on = o->sess_rates != NULL;
    if (!o->sess_on && (o->sess_requests || o->sess_think || o->sess_mix)) {
        fprintf(stderr, "Error: %s needs --session-rate\n",
                o->sess_requests ? "--session-requests" : o->sess_think ? "--session-think"
                                                                        : "--session-mix");
        return -1;
    }
    if (o->ramp.p99_us >= TIER2_MAX_US) {
        fprintf(stderr, "Error: --ramp-p99 must be under %ds, the top of the "
                        "latency histogram\n", TIER2_MAX_US / 1000000);
        return -1;
    }
    if (!o->sess_on)
        return 0;

    const char *other = o->rate > 0 ? "--rate" : o->requests_per_conn > 0 ? "-r"
                      : o->ws_mode ? "--ws" : o->idle_set ? "--idle"
                      : o->ramp_up_set ? "--ramp-up" : o->ramp_start_set ? "--ramp"
                      : o->ramp_step_set ? "--ramp-step" : o->skew_pct > 0 ? "--skew"
                      : o->skew_keep > 0 ? "--skew-keep" : o->tui_mode ? "--tui"
                      : o->connect_limit_set ? "--connect-limit"
                      : o->warmup_max_set ? "--warmup-max" : NULL;
    if (other) {
        fprintf(stderr, "Error: --session-rate cannot be combined with %s\n", other);
        return -1;
    }
    if (o->pipeline_depth != 1) {
        fprintf(stderr, "Error: --session-rate needs -p 1 (got -p %d): a session has one "
                        "request in flight at a time\n", o->pipeline_depth);
        return -1;
    }
    if (!o->sess_requests) {
        fprintf(stderr, "Error: --session-rate needs --session-requests, the requests each "
                        "session sends\n");
        return -1;
    }
    sess_plan_t *p = &o->sess_plan;
    int *rates = calloc(count_items(o->sess_rates), sizeof(*rates));
    sess_requests_t *req = calloc(count_items(o->sess_requests), sizeof(*req));
    sess_think_t *think = calloc(o->sess_think ? count_items(o->sess_think) : 1, sizeof(*think));
    p->rates = rates;
    p->req = req;
    p->think = think;
    if (!rates || !req || !think) {
        fprintf(stderr, "Error: out of memory\n");
        return -1;
    }
    if ((p->num_rates = parse_list(o->sess_rates, rate_item, rates)) < 0) {
        fprintf(stderr, "Error: --session-rate takes new sessions a second for each step, "
                        "comma-separated, like 640,1590,2540 (got '%s')\n", o->sess_rates);
        return -1;
    }
    if ((p->num_req = parse_list(o->sess_requests, requests_item, req)) < 0) {
        fprintf(stderr, "Error: --session-requests takes counts and ranges with weights, "
                        "like 1-9:20,25:15,26-99:25 (got '%s')\n", o->sess_requests);
        return -1;
    }
    if (!o->sess_think) {
        think[0] = (sess_think_t){ .mean_ns = 0, .weight = 1 };
        p->num_think = 1;
    } else if ((p->num_think = parse_list(o->sess_think, think_item, think)) < 0) {
        fprintf(stderr, "Error: --session-think takes a mean time with its unit, like 250ms, "
                        "or 0, or several with weights, like 10ms:50,2s:50 (got '%s')\n",
                o->sess_think);
        return -1;
    }
    /* Each list's running shares, which the workers draw from */
    double total = 0, run = 0;
    for (int i = 0; i < p->num_req; i++) total += req[i].weight;
    for (int i = 0; i < p->num_req; i++) req[i].cum = (run += req[i].weight) / total;
    total = run = 0;
    for (int i = 0; i < p->num_think; i++) total += think[i].weight;
    for (int i = 0; i < p->num_think; i++) think[i].cum = (run += think[i].weight) / total;
    p->settle_sec     = o->settle_sec;
    p->window_sec      = o->duration_sec;
    p->tries           = o->ramp.tries;
    p->p99_us          = o->ramp.p99_us;
    p->expected_status = o->expected_status;
    p->max_open        = o->num_connections;
    o->ramp.p99_us = 0;        /* the threshold is the plan's: no --ramp-p99 ramp */
    o->per_tpl_latency = 1;    /* the step table gives each template's p99 */
    return 0;
}

static int check_pace(const options_t *o)
{
    /* --rate paces requests one at a time per connection: a pipeline would
       send several on one schedule slot, and a per-connection quota would end
       a connection's schedule early. */
    if (o->rate > 0 && o->pipeline_depth != 1) {
        fprintf(stderr, "Error: --rate needs -p 1 (got -p %d)\n", o->pipeline_depth);
        return -1;
    }
    if (o->rate > 0 && o->requests_per_conn > 0) {
        fprintf(stderr, "Error: --rate cannot be combined with -r\n");
        return -1;
    }
    /* --no-catch-up changes how a connection's own schedule goes on after a late
       answer; with --ramp-up a thread's requests go to whichever connection is
       free, and none has a schedule of its own */
    if (o->no_catch_up && o->rate <= 0) {
        fprintf(stderr, "Error: --no-catch-up needs --rate\n");
        return -1;
    }
    if (o->no_catch_up && o->ramp_up_set) {
        fprintf(stderr, "Error: --no-catch-up cannot be combined with --ramp-up\n");
        return -1;
    }
    if (o->addr_span < 1 || o->addr_span > 65536) {
        fprintf(stderr, "Error: --addr-span must be 1..65536 (got %d)\n", o->addr_span);
        return -1;
    }
    if (o->connect_limit < 0) {
        fprintf(stderr, "Error: --connect-limit must not be negative (got %d)\n",
                o->connect_limit);
        return -1;
    }
    if (o->warmup_max_sec < 1) {
        fprintf(stderr, "Error: --warmup-max must be at least 1 second\n");
        return -1;
    }
    if (o->settle_sec < 0) {
        fprintf(stderr, "Error: --settle must not be negative (got %d)\n", o->settle_sec);
        return -1;
    }
    return 0;
}

/* --idle: -c counts them too, and what is left carries the load. --ramp-up
   opens the rest of the connections, the idle ones included, inside the
   measured window, after a floor of active ones. */
static int check_timeline(options_t *o)
{
    if (o->idle_set) {
        o->num_idle = o->idle_pct > 0 ? (int)(o->num_connections * o->idle_pct / 100.0 + 0.5)
                                      : o->idle_count;
        if (o->num_idle < 1) {
            fprintf(stderr, "Error: --idle comes to no connections out of -c (%d)\n",
                    o->num_connections);
            return -1;
        }
        if (o->ws_mode || o->tui_mode || o->ramp.p99_us) {
            fprintf(stderr, "Error: --idle cannot be combined with %s\n",
                    o->ws_mode ? "--ws" : o->tui_mode ? "--tui" : "--ramp-p99");
            return -1;
        }
        if (o->num_connections - o->num_idle < o->num_threads) {
            fprintf(stderr, "Error: --idle (%d) leaves %d of -c (%d) active, fewer than -t "
                            "(%d); every thread needs at least one\n",
                    o->num_idle, o->num_connections - o->num_idle, o->num_connections,
                    o->num_threads);
            return -1;
        }
    }
    o->num_active = o->num_connections - o->num_idle;

    if (!o->ramp.p99_us && !o->ramp_up_set && o->ramp_start_set) {
        fprintf(stderr, "Error: --ramp needs --ramp-p99 or --ramp-up\n");
        return -1;
    }
    if (!o->ramp.p99_us && o->ramp_step_set) {
        fprintf(stderr, "Error: --ramp-step needs --ramp-p99\n");
        return -1;
    }
    if (!o->ramp.p99_us && o->ramp_tries_set && !o->sess_on) {
        fprintf(stderr, "Error: --ramp-tries needs --ramp-p99\n");
        return -1;
    }
    if (o->ramp_up_set) {
        if (o->ramp.p99_us || o->tui_mode || o->ws_mode) {
            fprintf(stderr, "Error: --ramp-up cannot be combined with %s\n",
                    o->ramp.p99_us ? "--ramp-p99" : o->tui_mode ? "--tui" : "--ws");
            return -1;
        }
        if (o->ramp_up_sec < 1) {
            fprintf(stderr, "Error: --ramp-up must be at least 1 second (got %d)\n",
                    o->ramp_up_sec);
            return -1;
        }
        if (!o->ramp_start_set) {
            fprintf(stderr, "Error: --ramp-up needs --ramp <n>, the active connections that "
                            "open first\n");
            return -1;
        }
        if (o->ramp.start < o->num_threads) {
            fprintf(stderr, "Error: --ramp (%d) must be at least -t (%d); every "
                            "thread needs at least one connection\n",
                    o->ramp.start, o->num_threads);
            return -1;
        }
        if (o->ramp.start > o->num_active) {
            fprintf(stderr, "Error: --ramp (%d) must not be above the %d active connections\n",
                    o->ramp.start, o->num_active);
            return -1;
        }
        if (o->ramp_up_sec > o->duration_sec) {
            fprintf(stderr, "Error: --ramp-up (%ds) must not be longer than -d (%ds), the "
                            "window it runs inside\n", o->ramp_up_sec, o->duration_sec);
            return -1;
        }
    }
    o->timeline_on = o->idle_set || o->ramp_up_set;
    o->floor_conns = o->ramp_up_set ? o->ramp.start : o->num_active;
    return 0;
}

/* --ramp-p99: -c is the ceiling and -d each step's window. With --rate, every
   connection keeps the pace -c and --rate give it - one request every c/rate - so
   a step of n connections offers n/c of the rate, and the slots are laid out so
   that the connections of any step spread evenly over the interval (worker.c,
   conn_start_requests). --tui's progress bar counts down one fixed duration. */
static int check_ramp(options_t *o)
{
    ramp_plan_t *r = &o->ramp;
    if (!r->p99_us)
        return 0;
    if (o->tui_mode) {
        fprintf(stderr, "Error: --ramp-p99 cannot be combined with --tui\n");
        return -1;
    }
    if (!o->ramp_start_set)
        r->start = o->num_threads;
    if (r->start < o->num_threads) {
        fprintf(stderr, "Error: --ramp (%d) must be at least -t (%d); every "
                        "thread needs at least one connection\n",
                r->start, o->num_threads);
        return -1;
    }
    if (r->start > o->num_connections) {
        fprintf(stderr, "Error: --ramp (%d) must not be above -c (%d), where "
                        "the ramp stops\n", r->start, o->num_connections);
        return -1;
    }
    r->ceiling         = o->num_connections;
    r->window_sec      = o->duration_sec;
    r->settle_sec      = o->settle_sec;
    r->warmup_max_sec  = o->warmup_max_sec;
    r->expected_status = o->expected_status;
    r->reconnect_quota = o->requests_per_conn > 0;
    return 0;
}

/* --skew: a closed loop, each connection kept for as long as the server
   keeps it, so that it stays with the server thread it was placed on */
static int check_skew(options_t *o)
{
    if (o->skew_pct > 0 && o->skew_keep > 0) {
        fprintf(stderr, "Error: --skew and --skew-keep cannot be combined: one quiets a share "
                        "of the server's CPUs, the other keeps a number of them\n");
        return -1;
    }
    o->skew_on = o->skew_pct > 0 || o->skew_keep > 0;
    o->skew_flag = o->skew_keep > 0 ? "--skew-keep" : "--skew";
    if (o->skew_settle_set && !o->skew_on) {
        fprintf(stderr, "Error: --skew-settle needs --skew or --skew-keep\n");
        return -1;
    }
    if (o->skew_cpus && !o->skew_on) {
        fprintf(stderr, "Error: --skew-cpus needs --skew or --skew-keep\n");
        return -1;
    }
    if (o->skew_active && !o->skew_on) {
        fprintf(stderr, "Error: --skew-active needs --skew or --skew-keep\n");
        return -1;
    }
    if (o->skew_cost && !o->skew_active) {
        fprintf(stderr, "Error: --skew-cost needs --skew-active, the connections that take "
                        "the second request\n");
        return -1;
    }
    if (o->skew_cost && o->rate <= 0) {
        fprintf(stderr, "Error: --skew-cost needs --rate: in a closed loop every CPU of the "
                        "server stays busy, and none is left to take work\n");
        return -1;
    }
    if (o->skew_cost)
        o->per_tpl_latency = 1;   /* the two requests are what it compares */
    if (!o->skew_on)
        return 0;
    /* --skew-cost changes what is sent, not whether, so it takes --rate */
    const char *other = o->rate > 0 && !o->skew_cost ? "--rate" : o->idle_set ? "--idle"
                      : o->ramp.p99_us ? "--ramp-p99" : o->ramp_up_set ? "--ramp-up"
                      : o->ws_mode ? "--ws" : o->tui_mode ? "--tui"
                      : o->requests_per_conn > 0 ? "-r" : NULL;
    if (other) {
        fprintf(stderr, "Error: %s cannot be combined with %s\n", o->skew_flag, other);
        return -1;
    }
    if (o->skew_active >= o->num_connections) {
        fprintf(stderr, "Error: --skew-active (%d) must be below -c (%d)\n",
                o->skew_active, o->num_connections);
        return -1;
    }
    if (o->skew_settle_sec < 0) {
        fprintf(stderr, "Error: --skew-settle must not be negative (got %d)\n",
                o->skew_settle_sec);
        return -1;
    }
    return 0;
}

static int check_buffers(options_t *o)
{
    if (o->pipeline_depth > PIPELINE_DEPTH_MAX)
        o->pipeline_depth = PIPELINE_DEPTH_MAX;

    if (o->recv_buf_size < 512) {
        fprintf(stderr, "Error: --recv-buf must be at least 512\n");
        return -1;
    }
    if (o->recv_buf_size > 4 * 1024 * 1024) {
        /* Each worker pre-allocates BUF_RING_ENTRIES buffers of this size, so an
           unbounded value (e.g. --recv-buf 1000000000) asks for hundreds of GB
           per worker. Reject obviously-wrong sizes up front. */
        fprintf(stderr, "Error: --recv-buf must be at most %d (each worker "
                        "pre-allocates %d buffers of this size)\n",
                        4 * 1024 * 1024, BUF_RING_ENTRIES);
        return -1;
    }
    return 0;
}

int options_parse(options_t *o, const int argc, char **argv)
{
    *o = (options_t){
        .num_connections = 100, .num_threads = 1, .duration_sec = 10, .pipeline_depth = 1,
        .expected_status = 200, .recv_buf_size = RECV_BUF_SIZE_DEFAULT, .addr_span = 1,
        .warmup_max_sec = WARMUP_MAX_MS / 1000, .ramp = { .factor = 2.0, .tries = 2 },
        .idle_count = -1, .skew_settle_sec = 10, .ws_message = "hello",
        .path = "/", .port = 80, .addr = { .sin_family = AF_INET },
    };
    const int rc = parse_args(o, argc, argv);
    if (rc >= 0)
        return rc;
    if (check_counts(o) < 0 || check_sessions(o) < 0 || check_pace(o) < 0 ||
        check_timeline(o) < 0 || check_ramp(o) < 0 || check_skew(o) < 0 ||
        check_buffers(o) < 0)
        return 1;

    /* --rate: each connection sends once per interval, so together they send
       at the rate asked for */
    if (o->rate > 0) {
        o->interval_ns = (uint64_t)((double)o->num_active * 1e9 / o->rate);
        if (o->interval_ns == 0) o->interval_ns = 1;
    }
    /* ...but with --ramp-up the active connections come and go, so each thread
       has its own share of the rate to send on whichever are open */
    if (o->rate > 0 && o->ramp_up_set) {
        o->slot_ns = (uint64_t)(o->num_threads * 1e9 / o->rate);
        if (o->slot_ns == 0) o->slot_ns = 1;
    }
    return -1;
}

static int parse_url(const char *url, char *host, int host_sz,
                     int *port, char *path, int path_sz, int *tls)
{
    const char *hp;
    if (strncmp(url, "http://", 7) == 0) {
        hp = url + 7;
        *tls = 0;
    } else if (strncmp(url, "https://", 8) == 0) {
        hp = url + 8;
        *tls = 1;
    } else {
        fprintf(stderr, "Error: only http:// and https:// URLs supported\n");
        return -1;
    }
    const char *slash = strchr(hp, '/');
    const char *colon = strchr(hp, ':');

    if (slash) {
        snprintf(path, path_sz, "%s", slash);
    } else {
        snprintf(path, path_sz, "/");
        slash = hp + strlen(hp);
    }

    if (colon && colon < slash) {
        int hlen = (int)(colon - hp);
        if (hlen >= host_sz) hlen = host_sz - 1;
        memcpy(host, hp, hlen);
        host[hlen] = '\0';
        *port = atoi(colon + 1);
    } else {
        int hlen = (int)(slash - hp);
        if (hlen >= host_sz) hlen = host_sz - 1;
        memcpy(host, hp, hlen);
        host[hlen] = '\0';
        *port = *tls ? 443 : 80;
    }
    return 0;
}

int options_resolve(const char *host, struct sockaddr_in *addr)
{
    if (inet_pton(AF_INET, host, &addr->sin_addr) == 1)
        return 0;
    struct hostent *he = gethostbyname(host);
    if (!he) {
        fprintf(stderr, "Error: cannot resolve host '%s'\n", host);
        return -1;
    }
    memcpy(&addr->sin_addr, he->h_addr_list[0], he->h_length);
    return 0;
}

int options_target(options_t *o)
{
    if (o->url) {
        if (parse_url(o->url, o->host, sizeof(o->host), &o->port, o->path, sizeof(o->path),
                      &o->tls) < 0)
            return -1;
        o->addr.sin_port = htons(o->port);
        if (options_resolve(o->host, &o->addr) < 0)
            return -1;
    }

    /* https:// hands the record layer to kernel TLS. Check the kernel can do
       it before connecting anything, or every connection would handshake and
       then fail. */
    if (o->tls) {
        const int rc = ktls_probe();
        if (rc < 0) {
            fprintf(stderr, "Error: https:// needs kernel TLS, which this kernel "
                            "refused (%s)%s\n", strerror(-rc),
                    rc == -ENOENT ? " - is the tls module loaded?" : "");
            return -1;
        }
        /* SNI carries host names only, never an address (RFC 6066) */
        struct in_addr ip;
        if (inet_pton(AF_INET, o->host, &ip) != 1)
            o->tls_sni = o->host;
    }
    return 0;
}

/* Whether addr is one of this host's own: binding to it works only then */
static int is_local_address(const struct sockaddr_in *addr)
{
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return 0;
    struct sockaddr_in a = *addr;
    a.sin_port = 0;
    const int ok = bind(fd, (const struct sockaddr *)&a, sizeof(a)) == 0;
    close(fd);
    return ok;
}

/* Whether Receive Packet Steering is on for lo. It takes a packet in on
   another CPU than the one that sent it, and SO_INCOMING_CPU would name that
   one. mask gets the setting. */
static int lo_rps_on(char *mask, const size_t sz)
{
    mask[0] = '\0';
    FILE *f = fopen("/sys/class/net/lo/queues/rx-0/rps_cpus", "r");
    if (!f)
        return 0;
    const int got = fgets(mask, (int)sz, f) != NULL;
    fclose(f);
    if (!got)
        return 0;
    mask[strcspn(mask, "\n")] = '\0';
    for (const char *p = mask; *p; p++)
        if (*p != '0' && *p != ',')
            return 1;
    return 0;
}

int options_check_run(options_t *o, const int num_templates)
{
    /* Each template's latency histogram is ~234 KB per thread, and past
       MAX_TRACKED_TEMPLATES nothing is reported per template anyway */
    if (o->per_tpl_latency && num_templates > MAX_TRACKED_TEMPLATES) {
        fprintf(stderr, "Error: per-template latency takes at most %d templates (got %d): "
                        "each keeps a latency histogram of its own\n",
                MAX_TRACKED_TEMPLATES, num_templates);
        return -1;
    }

    /* --session-rate: each session draws its template by --session-mix's
       weights (even without it), and each template's latency is reported */
    if (o->sess_on) {
        sess_plan_t *p = &o->sess_plan;
        double *mix = calloc(o->sess_mix ? count_items(o->sess_mix) : num_templates,
                             sizeof(double));
        double *cum = calloc(num_templates, sizeof(double));
        p->mix = mix;
        p->mix_cum = cum;
        if (!mix || !cum) {
            fprintf(stderr, "Error: out of memory\n");
            return -1;
        }
        int n = num_templates;
        if (!o->sess_mix) {
            for (int i = 0; i < n; i++)
                mix[i] = 1;
        } else if ((n = parse_list(o->sess_mix, mix_item, mix)) < 0) {
            fprintf(stderr, "Error: --session-mix takes a weight for each template, like "
                            "80,15,4,1 (got '%s')\n", o->sess_mix);
            return -1;
        } else if (n != num_templates) {
            fprintf(stderr, "Error: --session-mix has %d weight%s for %d template%s\n",
                    n, n == 1 ? "" : "s", num_templates, num_templates == 1 ? "" : "s");
            return -1;
        }
        double total = 0, run = 0;
        for (int i = 0; i < n; i++) total += mix[i];
        for (int i = 0; i < n; i++) cum[i] = (run += mix[i]) / total;
        p->num_mix = n;
    }

    if (o->skew_cost && num_templates != 2) {
        fprintf(stderr, "Error: --skew-cost takes two --raw templates: the request every "
                        "connection sends, then the one --skew-active of them take (got %d)\n",
                num_templates);
        return -1;
    }

    /* --skew reads which CPU answered each connection, which only means the
       server's CPU over loopback: the kernel takes a packet in on the CPU that
       sent it, unless Receive Packet Steering moves it */
    if (o->skew_on) {
        char mask[128];
        if (o->tls) {
            fprintf(stderr, "Error: %s takes http:// only\n", o->skew_flag);
            return -1;
        }
        if (!is_local_address(&o->addr)) {
            fprintf(stderr, "Error: %s needs the server on this host, reached over "
                            "loopback; %s is not one of its addresses\n", o->skew_flag, o->host);
            return -1;
        }
        if (lo_rps_on(mask, sizeof(mask))) {
            fprintf(stderr, "Error: %s can't tell which CPU answers: Receive Packet "
                            "Steering is on for lo (rps_cpus %s)\n", o->skew_flag, mask);
            return -1;
        }
    }

    /* --addr-span: consecutive IPv4 addresses from the target's. One source
       address holds at most ~64K connections to one destination address and
       port; every 127.x.y.z is local, so a server listening on 0.0.0.0 takes
       a larger fleet spread over 127.0.0.1, .2, ... */
    const uint32_t base_ip = ntohl(o->addr.sin_addr.s_addr);
    if ((uint64_t)base_ip + (uint64_t)(o->addr_span - 1) > 0xFFFFFFFFULL) {
        fprintf(stderr, "Error: --addr-span %d runs past 255.255.255.255\n", o->addr_span);
        return -1;
    }
    o->addrs = calloc(o->addr_span, sizeof(*o->addrs));
    if (!o->addrs) {
        fprintf(stderr, "Error: out of memory\n");
        return -1;
    }
    for (int i = 0; i < o->addr_span; i++) {
        o->addrs[i] = o->addr;
        o->addrs[i].sin_addr.s_addr = htonl(base_ip + (uint32_t)i);
    }
    return 0;
}

void options_free(options_t *o)
{
    free((void *)o->sess_plan.rates);
    free((void *)o->sess_plan.req);
    free((void *)o->sess_plan.think);
    free((void *)o->sess_plan.mix);
    free((void *)o->sess_plan.mix_cum);
    free(o->addrs);
}
