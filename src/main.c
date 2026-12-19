#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <sched.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <time.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>

#include "constants.h"
#include "worker.h"
#include "http.h"
#include "stats.h"
#include "tui.h"
#include "history.h"

/* ── globals ───────────────────────────────────────────────────────── */

static volatile int g_running = 1;

typedef struct thread_ctx {
    worker_t         worker;
    request_tpl_t   *templates;
    int              num_templates;
    int              pipeline_depth;
    int              num_conns;
    int              requests_per_conn;
    int              expected_status;
    int              ws_mode;
    int              recv_buf_size;
    int              cqe_latency;
    int              per_tpl_latency;
    int              tls;
    const char      *tls_sni;
    const char      *ws_host;
    int              ws_port;
    const char      *ws_path;
    const uint8_t   *ws_payload;
    int              ws_payload_len;
    const struct sockaddr_in *addrs;
    int              num_addrs;
    uint64_t         interval_ns;
    uint64_t         epoch_ns;
    int              total_conns;
    int              connect_limit;
    int              conn_target;     /* --ramp-p99: the first step's share */
    uint64_t         ramp_p99_us;
    int              num_active;      /* --idle: the rest of num_conns are idle */
    int              active_offset;
    int              total_active;
    int              ramp_floor;      /* --ramp-up: active connections opened first */
    uint64_t         ramp_up_ns;
    double           ramp_frac;
    uint64_t         slot_ns;         /* --ramp-up with --rate: the thread's period */
    uint64_t         slot_base_ns;
    int              spread_slots;    /* the step ramp with --rate */
    int              skew_looks;      /* --skew: readings per connection, 0 = off */
    int              cost_heavy;      /* --skew-cost: connections on the second template... */
    int              cost_total;      /* ...out of these; 0 = off */
    uint64_t         seed;            /* --seed, if seed_set */
    int              seed_set;
    int              no_catch_up;     /* --no-catch-up */
    const sess_plan_t *sess_plan;     /* --session-rate, NULL otherwise */
} thread_ctx_t;

/* ── URL parser ────────────────────────────────────────────────────── */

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

/* ── placeholder scanning for {RAND:min:max} and {SEQ:start} ──────── */

static int count_digits(uint64_t n)
{
    if (n == 0) return 1;
    int d = 0;
    while (n > 0) { d++; n /= 10; }
    return d;
}

/*
 * Scan raw template bytes for every {RAND:min:max} and {SEQ:start}
 * placeholder, up to MAX_PLACEHOLDERS. Each is replaced in place with
 * zero-padded digits of its width and recorded in *out, in byte order, at
 * its offset in the final buffer. The buffer is reallocated when a
 * placeholder's text and its width differ - the caller must use the
 * returned buf/len, which stay NUL-terminated. *out is NULL and *num 0 when
 * there are none. Returns 0 on success, -1 on a parse error or too many.
 */
static int scan_placeholders(char **buf, int *len, placeholder_t **out, int *num,
                             const char *path)
{
    placeholder_t *phs = NULL;
    int n = 0, cap = 0, from = 0;
    *out = NULL;
    *num = 0;

    for (;;) {
        /* find the next {RAND: or {SEQ: */
        int at = -1;
        for (int i = from; i < *len - 5; i++) {
            if ((*buf)[i] == '{' &&
                (memcmp(*buf + i, "{RAND:", 6) == 0 ||
                 memcmp(*buf + i, "{SEQ:",  5) == 0)) {
                at = i;
                break;
            }
        }
        if (at < 0) break;

        if (n == MAX_PLACEHOLDERS) {
            fprintf(stderr, "Error: '%s' has more than %d placeholders\n",
                    path, MAX_PLACEHOLDERS);
            free(phs);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            placeholder_t *grown = realloc(phs, (size_t)cap * sizeof(*phs));
            if (!grown) {
                fprintf(stderr, "Error: out of memory\n");
                free(phs);
                return -1;
            }
            phs = grown;
        }
        placeholder_t *ph = &phs[n];
        memset(ph, 0, sizeof(*ph));

        /* find closing } */
        const char *p = *buf + at;
        const char *end = memchr(p, '}', *len - at);
        if (!end) {
            fprintf(stderr, "Error: unclosed placeholder in '%s'\n", path);
            free(phs);
            return -1;
        }
        const int ph_len = (int)(end - p) + 1; /* includes { and } */

        /* parse type and params */
        char tmp[128];
        const int tlen = ph_len < (int)sizeof(tmp) ? ph_len : (int)sizeof(tmp) - 1;
        memcpy(tmp, p, tlen);
        tmp[tlen] = '\0';

        if (strncmp(tmp, "{RAND:", 6) == 0) {
            ph->type = SUB_RAND;
            uint64_t mn = 0, mx = 0;
            if (sscanf(tmp, "{RAND:%lu:%lu}", &mn, &mx) != 2 || mx < mn) {
                fprintf(stderr, "Error: bad {RAND:min:max} syntax in '%s': %s\n", path, tmp);
                free(phs);
                return -1;
            }
            ph->min = mn;
            ph->max = mx;
            ph->width = count_digits(mx);
        } else {
            ph->type = SUB_SEQ;
            uint64_t start = 0;
            if (sscanf(tmp, "{SEQ:%lu}", &start) != 1) {
                fprintf(stderr, "Error: bad {SEQ:start} syntax in '%s': %s\n", path, tmp);
                free(phs);
                return -1;
            }
            ph->min = start;
            ph->max = 0;
            atomic_store(&ph->seq, start);
            /* Width matches digits(start) so the first emitted value has no
             * leading zeros. JSON number fields reject leading zeros per
             * RFC 8259, so anything else silently corrupts POST bodies.
             * Users who need the counter to grow past 10^digits(start)
             * must pick a start with enough digit headroom — e.g.
             * {SEQ:10000001} covers ~89M increments with 8-digit width. */
            ph->width = count_digits(start);
        }
        ph->offset = at;

        /* replace the placeholder text with zero-padded digits; when its
           length and the width differ, the rest of the buffer moves */
        const int delta = ph->width - ph_len;
        if (delta != 0) {
            const int new_len = *len + delta;
            char *new_buf = malloc((size_t)new_len + 1);
            if (!new_buf) {
                fprintf(stderr, "Error: out of memory\n");
                free(phs);
                return -1;
            }
            memcpy(new_buf, *buf, at);
            memset(new_buf + at, '0', ph->width);
            memcpy(new_buf + at + ph->width, *buf + at + ph_len, *len - at - ph_len);
            new_buf[new_len] = '\0';
            free(*buf);
            *buf = new_buf;
            *len = new_len;
        } else {
            memset(*buf + at, '0', ph->width);
        }
        from = at + ph->width;
        n++;
    }

    *out = phs;
    *num = n;
    return 0;
}

/* ── raw request file loading ──────────────────────────────────────── */

static char *load_file(const char *path, int *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: cannot open raw request file '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    /* one byte more, NUL: the Host header fallback reads it with strstr */
    char *buf = malloc(sz + 1);
    if (!buf) {
        fprintf(stderr, "Error: out of memory reading '%s'\n", path);
        fclose(f);
        return NULL;
    }
    if ((long)fread(buf, 1, sz, f) != sz) {
        fprintf(stderr, "Error: failed to read '%s'\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[sz] = '\0';
    *out_len = (int)sz;
    return buf;
}

/* A template's buffers */
static void free_template(request_tpl_t *tpl)
{
    free(tpl->pipeline_buf);
    free(tpl->ph);
}

static void free_paths(char **paths, const int n)
{
    for (int i = 0; i < n; i++)
        free(paths[i]);
    free(paths);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* --raw: the comma-separated list, empty fields skipped */
static int split_raw_list(const char *list, char ***out, int *count)
{
    char **paths = NULL;
    int n = 0, cap = 0;
    char *dup = strdup(list);
    if (!dup) { fprintf(stderr, "Error: out of memory\n"); return -1; }
    char *saveptr;
    for (char *tok = strtok_r(dup, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
        if (n == MAX_TEMPLATES) {
            fprintf(stderr, "Error: at most %d --raw templates supported (got more)\n",
                    MAX_TEMPLATES);
            free(dup); free_paths(paths, n);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = realloc(paths, (size_t)cap * sizeof(*paths));
            if (!grown) { fprintf(stderr, "Error: out of memory\n"); free(dup); free_paths(paths, n); return -1; }
            paths = grown;
        }
        if (!(paths[n] = strdup(tok))) {
            fprintf(stderr, "Error: out of memory\n");
            free(dup); free_paths(paths, n);
            return -1;
        }
        n++;
    }
    free(dup);
    *out = paths;
    *count = n;
    return 0;
}

/* --raw-dir: every regular file in the directory whose name does not start
   with '.', sorted by name in byte order - so a run takes the same templates
   in the same order on any machine and any filesystem */
static int list_raw_dir(const char *dir, char ***out, int *count)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "Error: --raw-dir: cannot open '%s' (%s)\n", dir, strerror(errno));
        return -1;
    }
    char **paths = NULL;
    int n = 0, cap = 0;
    const size_t dlen = strlen(dir);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        const size_t plen = dlen + 1 + strlen(e->d_name) + 1;
        char *path = malloc(plen);
        if (!path) { fprintf(stderr, "Error: out of memory\n"); closedir(d); free_paths(paths, n); return -1; }
        snprintf(path, plen, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            free(path);
            continue;
        }
        if (n == MAX_TEMPLATES) {
            fprintf(stderr, "Error: --raw-dir %s holds more than %d templates\n", dir, MAX_TEMPLATES);
            free(path); closedir(d); free_paths(paths, n);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            char **grown = realloc(paths, (size_t)cap * sizeof(*paths));
            if (!grown) { fprintf(stderr, "Error: out of memory\n"); free(path); closedir(d); free_paths(paths, n); return -1; }
            paths = grown;
        }
        paths[n++] = path;
    }
    closedir(d);
    /* the same directory prefix on every path: their order is the names'.
       An empty directory leaves paths NULL, which qsort may not be given */
    if (n > 1)
        qsort(paths, n, sizeof(*paths), cmp_str);
    *out = paths;
    *count = n;
    return 0;
}

static int build_pipeline_from_raw(const char *raw, int raw_len,
                                   int pipeline_depth, request_tpl_t *tpl)
{
    tpl->request_len  = raw_len;
    tpl->pipeline_len = raw_len * pipeline_depth;
    tpl->pipeline_buf = malloc(tpl->pipeline_len);
    if (!tpl->pipeline_buf) {
        fprintf(stderr, "Error: out of memory building pipeline\n");
        return -1;
    }
    memcpy(tpl->pipeline_buf, raw, raw_len);
    for (int i = 1; i < pipeline_depth; i++)
        memcpy(tpl->pipeline_buf + i * raw_len, raw, raw_len);
    return 0;
}

/* ── worker thread entry ───────────────────────────────────────────── */

static void *worker_thread(void *arg)
{
    thread_ctx_t *ctx = arg;
    worker_init(&ctx->worker, ctx->worker.id, ctx->addrs, ctx->num_addrs,
                ctx->templates, ctx->num_templates, ctx->pipeline_depth,
                ctx->num_conns, ctx->worker.conn_offset,
                ctx->requests_per_conn, ctx->expected_status,
                ctx->ws_mode, ctx->ws_host, ctx->ws_port, ctx->ws_path,
                ctx->ws_payload, ctx->ws_payload_len,
                ctx->recv_buf_size,
                ctx->cqe_latency, ctx->per_tpl_latency,
                ctx->tls, ctx->tls_sni,
                ctx->interval_ns, ctx->epoch_ns, ctx->total_conns,
                ctx->connect_limit, ctx->conn_target, ctx->ramp_p99_us,
                ctx->num_active, ctx->active_offset, ctx->total_active,
                ctx->ramp_floor, ctx->ramp_up_ns, ctx->ramp_frac,
                ctx->slot_ns, ctx->slot_base_ns, ctx->spread_slots,
                ctx->skew_looks, ctx->cost_heavy, ctx->cost_total,
                ctx->seed, ctx->seed_set, ctx->no_catch_up, ctx->sess_plan, &g_running);
    if (ctx->sess_plan)
        session_loop(&ctx->worker);
    else
        worker_loop(&ctx->worker);
    worker_close_all(&ctx->worker);
    return NULL;
}

/* ── signal handler ────────────────────────────────────────────────── */

static void sigint_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

/* ── phases ────────────────────────────────────────────────────────── */

/* Ask every worker for `bits` (CTL_*) and wait until each has done it. A
   worker that saw Ctrl-C has left its loop without doing it, so stop waiting
   once g_running drops; otherwise this waits forever. */
static void ctl_all(thread_ctx_t *ctxs, const int num_threads, const int bits)
{
    for (int i = 0; i < num_threads; i++)
        atomic_fetch_or_explicit(&ctxs[i].worker.ctl, bits, memory_order_release);
    for (int i = 0; i < num_threads; i++)
        while ((atomic_load_explicit(&ctxs[i].worker.ctl, memory_order_acquire) & bits) &&
               g_running)
            nanosleep(&(struct timespec){ .tv_sec = 0, .tv_nsec = 100000 }, NULL); /* 100us */
}

static long ms_since(const struct timespec *t0)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t0->tv_sec) * 1000L + (now.tv_nsec - t0->tv_nsec) / 1000000L;
}

/* Wait for the first `target` connections to settle (become ready, or fail
 * once and retry): at least WARMUP_MIN_MS, then until they all have, for at
 * most warmup_max_sec in all. Returns how many had. A fixed sleep let slow
 * setup — a WebSocket upgrade the server answers late — run into the measured
 * window, where those connections sat idle and dragged the rate down. Capped
 * so a server that never answers can't stall the run. */
static int wait_settled(thread_ctx_t *ctxs, const int num_threads, const int target,
                        const int warmup_max_sec)
{
    nanosleep(&(struct timespec){ .tv_sec = 0, .tv_nsec = WARMUP_MIN_MS * 1000000L }, NULL);
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        int settled = 0;
        for (int i = 0; i < num_threads; i++)
            settled += atomic_load_explicit(&ctxs[i].worker.conns_settled,
                                            memory_order_relaxed);
        if (settled >= target || !g_running)
            return settled;
        if (ms_since(&start) >= (long)warmup_max_sec * 1000L - WARMUP_MIN_MS)
            return settled;
        nanosleep(&(struct timespec){ .tv_sec = 0, .tv_nsec = 1000000 }, NULL); /* 1ms */
    }
}

/* Grow this process's file table to hold n descriptors, so nothing has to
   later. It never shrinks. Past the limit (ulimit -n) the call fails, and so
   does nothing. */
static void reserve_files(const int n)
{
    const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    const int high = fcntl(fd, F_DUPFD_CLOEXEC, n);
    if (high >= 0) close(high);
    close(fd);
}

/* Sleep for ms, or until Ctrl-C */
static void sleep_running(const long ms)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (g_running) {
        const long left = ms - ms_since(&start);
        if (left <= 0)
            break;
        nanosleep(&(struct timespec){ .tv_sec = 0,
                                      .tv_nsec = (left < 50 ? left : 50) * 1000000L }, NULL);
    }
}

/* Responses outside the expected status class (-s). In WebSocket mode every
   frame counts as a 2xx. */
static uint64_t unexpected_responses(const worker_stats_t *s, const int expected_status)
{
    uint64_t expected = 0;
    if (expected_status >= 200 && expected_status < 300)      expected = s->status_2xx;
    else if (expected_status >= 300 && expected_status < 400) expected = s->status_3xx;
    else if (expected_status >= 400 && expected_status < 500) expected = s->status_4xx;
    else if (expected_status >= 500 && expected_status < 600) expected = s->status_5xx;

    /* Saturating: expected is a separate counter, so any accounting bug that
       pushes it above `responses` would otherwise wrap this to ~2^64 and
       print a nonsense warning instead of a small, believable one. */
    return s->responses > expected ? s->responses - expected : 0;
}

/* ── --ramp-p99 ────────────────────────────────────────────────────── */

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

/* The step after n connections: always more, never past the ceiling */
static int ramp_next(const ramp_plan_t *p, const int n)
{
    double next;
    if (p->increment > 0) {
        next = (double)n + p->increment;
    } else {
        next = (double)(long long)((double)n * p->factor);
        if (next < (double)n * p->factor) next += 1;   /* round up */
    }
    if (next < (double)n + 1) next = (double)n + 1;
    if (next > p->ceiling)    next = p->ceiling;
    return (int)next;
}

/* Worker i's share of a fleet of n, split the way -c is */
static int ramp_share(const int n, const int num_threads, const int i)
{
    return n / num_threads + (i < n % num_threads ? 1 : 0);
}

/* One window of a step, from the workers' merged copies: its figures and
   whether it passed. settled is how many of the step's connections had set
   up when the window opened. */
static ramp_step_t ramp_evaluate(const worker_stats_t *s, const ramp_plan_t *p,
                                 const int n, const int settled, const int retry,
                                 const double elapsed)
{
    ramp_step_t st = {
        .connections = n,
        .set_up      = settled,
        .retry       = retry,
        .elapsed_sec = elapsed,
        .responses   = s->responses,
        .samples     = s->latency_count,
        .p50_us      = stats_percentile(s, 0.50),
        .p90_us      = stats_percentile(s, 0.90),
        .p99_us      = stats_percentile(s, 0.99),
        .p999_us     = stats_percentile(s, 0.999),
        .active      = s->conns_active,
        .dead        = s->conns_dead,
        .silent      = s->conns_silent,
        .errors      = s->connect_errors + s->read_errors + s->ws_upgrade_failures,
        .unexpected  = unexpected_responses(s, p->expected_status),
        .dropped     = p->reconnect_quota ? 0 : s->reconnects,
    };
    if (st.dead)                    st.verdict = RAMP_SOCKETS;
    else if (settled < n)           st.verdict = RAMP_SETUP;
    else if (st.dropped)            st.verdict = RAMP_DROPPED;
    else if (!st.responses)         st.verdict = RAMP_RESPONSES;
    else if (st.silent)             st.verdict = RAMP_SILENT;
    else if (st.unexpected)         st.verdict = RAMP_STATUS;
    else if (st.errors)             st.verdict = RAMP_ERRORS;
    else if (st.p99_us > p->p99_us) st.verdict = RAMP_P99;
    else                            st.verdict = RAMP_OK;
    return st;
}

/* --ramp-p99: grow one fleet a step at a time, until a step fails or -c is
 * reached. A step opens its new connections and waits for them as the warmup
 * does, runs --settle, then measures one -d window: the workers zero their
 * stats as it opens and copy them out as it closes, and main merges the copies
 * and works out p99 from them, once per window. Connections stay open from
 * one step to the next, so a step only opens the difference.
 *
 * A failing step is measured again, straight away, up to --ramp-tries windows
 * in all (2 by default), and passes if one of them does: p99 isn't strictly
 * monotonic in the connection count, a server that has just taken a step's
 * connections (a runtime with a garbage collector, say) may still be settling,
 * and one noisy window shouldn't end the ramp. Not when connections lost their
 * sockets, though, which they never get back. The last step, at -c, always
 * takes every window, and the results are the best of them, so they never
 * rest on one window either.
 *
 * a and b take turns holding a window's merged stats. Returns the one holding
 * the last step that passed, or else the last window measured; NULL if Ctrl-C
 * came before any. */
static worker_stats_t *run_ramp(thread_ctx_t *ctxs, const int num_threads,
                                const ramp_plan_t *p, FILE *out,
                                worker_stats_t *a, worker_stats_t *b,
                                ramp_result_t *res)
{
    worker_stats_t *cur = a, *best = NULL;
    int cap = 0;
    res->p99_max_us = p->p99_us;
    res->best = -1;
    res->stop = RAMP_INTERRUPTED;

    ramp_print_header(out);
    for (int n = p->start, step = 0; ; step++) {
        if (step > 0) {
            for (int i = 0; i < num_threads; i++)
                ctxs[i].worker.conn_target_next = ramp_share(n, num_threads, i);
            ctl_all(ctxs, num_threads, CTL_GROW);
        }
        /* A step takes up to p->tries windows: a failing one is measured again,
           and the last step takes them all. The results are the best passing
           window (lowest p99) of the last step that passed. */
        const int last = n >= p->ceiling;
        int passed = 0;
        ramp_verdict_t failed = RAMP_OK;
        for (int w = 0; w < p->tries; w++) {
            const int settled = wait_settled(ctxs, num_threads, n, p->warmup_max_sec);
            if (!w && p->settle_sec > 0)
                sleep_running(p->settle_sec * 1000L);
            if (!g_running) goto out;

            ctl_all(ctxs, num_threads, CTL_RESET);
            struct timespec opened;
            clock_gettime(CLOCK_MONOTONIC, &opened);
            /* The window's edges, for whoever reads the server's own counters
               (CPU, memory) over exactly the steps measured */
            fprintf(stderr, "gcannon: step %d window open, %d connections\n", res->num_steps + 1, n);
            sleep_running(p->window_sec * 1000L);
            if (!g_running) goto out;   /* a window cut short says nothing */
            ctl_all(ctxs, num_threads, CTL_SNAPSHOT);
            fprintf(stderr, "gcannon: step %d window closed\n", res->num_steps + 1);
            if (!g_running) goto out;

            /* The window closed when the last worker copied its stats out */
            stats_clear(cur);
            struct timespec closed = opened;
            for (int i = 0; i < num_threads; i++) {
                const worker_t *w = &ctxs[i].worker;
                stats_merge(cur, w->snap);
                if (w->snap_at.tv_sec > closed.tv_sec ||
                    (w->snap_at.tv_sec == closed.tv_sec && w->snap_at.tv_nsec > closed.tv_nsec))
                    closed = w->snap_at;
            }
            const double elapsed = (closed.tv_sec - opened.tv_sec)
                                 + (closed.tv_nsec - opened.tv_nsec) / 1e9;

            if (res->num_steps == cap) {
                cap = cap ? cap * 2 : 16;
                ramp_step_t *grown = realloc(res->steps, (size_t)cap * sizeof(*grown));
                if (!grown) {
                    fprintf(stderr, "Error: out of memory\n");
                    exit(1);
                }
                res->steps = grown;
            }
            const ramp_step_t st = ramp_evaluate(cur, p, n, settled, w > 0, elapsed);
            res->steps[res->num_steps++] = st;

            const int ok = st.verdict == RAMP_OK;
            /* Another window: one that failed has tries left (lost sockets never
               come back), and the last step takes every one */
            const int again = w + 1 < p->tries && (ok ? last : st.verdict != RAMP_SOCKETS);
            ramp_print_step(out, &st, p->p99_us, again);
            if (ok) {
                /* The step's best window so far: its first to pass, or a lower p99.
                   best keeps it; cur moves to the other buffer */
                if (!passed || st.p99_us < res->steps[res->best].p99_us) {
                    res->best = res->num_steps - 1;
                    best = cur;
                    cur = cur == a ? b : a;
                }
                passed = 1;
            } else {
                failed = st.verdict;
            }
            if (!again) break;
        }
        if (!passed) {
            res->stop = failed;
            goto out;
        }
        if (last) {
            res->stop = RAMP_CEILING;
            goto out;
        }
        n = ramp_next(p, n);
    }
out:
    return best ? best : (res->num_steps ? cur : NULL);
}

/* ── --ramp-up and --idle ──────────────────────────────────────────── */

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

/* The spacing of the table's rows: a round number of seconds, about 30 rows
   in all, such that a row ends with the ramp */
static double timeline_interval(const int duration_sec, const int ramp_sec)
{
    static const int nice[] = { 1, 2, 5, 10, 15, 30, 60, 120, 300, 600, 1800, 3600 };
    const int want = (duration_sec + 29) / 30;
    int pick = nice[sizeof(nice) / sizeof(nice[0]) - 1];
    for (size_t i = 0; i < sizeof(nice) / sizeof(nice[0]); i++)
        if (nice[i] >= want) { pick = nice[i]; break; }
    if (ramp_sec <= 0)
        return pick;
    return (double)ramp_sec / ((ramp_sec + pick - 1) / pick);
}

/* Merge the workers' counters and copies into an interval's line. cur holds
   the stats of the active connections, zeroed by the caller. */
static void timeline_collect(thread_ctx_t *ctxs, const int num_threads,
                             timeline_row_t *row, worker_stats_t *cur)
{
    memset(row, 0, sizeof(*row));
    for (int i = 0; i < num_threads; i++) {
        const worker_t *w = &ctxs[i].worker;
        stats_merge(cur, w->snap);
        row->open_active += w->snap->conns_active;
        if (w->idle) {
            row->open_idle += w->idle_snap.open_now;
            row->opened    += w->idle_snap.opened;
            row->answered  += w->idle_snap.answered;
            row->closed    += w->idle_snap.closed;
            row->failed    += w->idle_snap.failed;
        }
    }
}

static void timeline_fill_row(timeline_row_t *row, const worker_stats_t *cur,
                              const double t, const double elapsed)
{
    row->t       = t;
    row->elapsed = elapsed;
    row->rps     = elapsed > 0 ? cur->responses / elapsed : 0;
    row->p50_us  = stats_percentile(cur, 0.50);
    row->p99_us  = stats_percentile(cur, 0.99);
    row->p999_us = stats_percentile(cur, 0.999);
}

static void phase_fill(timeline_phase_t *ph, const worker_stats_t *s, const double sec)
{
    ph->sec     = sec;
    ph->rps     = sec > 0 ? s->responses / sec : 0;
    ph->p50_us  = stats_percentile(s, 0.50);
    ph->p99_us  = stats_percentile(s, 0.99);
    ph->p999_us = stats_percentile(s, 0.999);
}

/* Append to the table's rows, whose array grows as needed */
static void timeline_add(timeline_t *t, const timeline_row_t *row)
{
    if (t->num_rows % 64 == 0) {
        timeline_row_t *grown = realloc(t->rows, (size_t)(t->num_rows + 64) * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "Error: out of memory\n");
            exit(1);
        }
        t->rows = grown;
    }
    t->rows[t->num_rows++] = *row;
}

/* Accumulated figures while the connections open, and after it. */
typedef struct timeline_run {
    worker_stats_t *cur;       /* one interval */
    worker_stats_t *ramp;      /* the ramp's intervals, merged */
    worker_stats_t *hold;      /* ...and those after it */
    double          ramp_sec, hold_sec;
} timeline_run_t;

static void timeline_account(timeline_run_t *run, timeline_t *t, const worker_stats_t *cur,
                             const double row_t, const double elapsed)
{
    if (t->ramp_sec > 0 && row_t <= t->ramp_sec + 1e-6) {
        stats_merge(run->ramp, cur);
        run->ramp_sec += elapsed;
    } else {
        stats_merge(run->hold, cur);
        run->hold_sec += elapsed;
    }
}

/* --ramp-up and --idle: the measured window, cut into intervals. Each ends
 * with the workers copying their stats out and zeroing them (the same control
 * word as --ramp-p99), from which main makes a line of the table: how many
 * connections are open, what the idle ones have come to, and the active ones'
 * rate and latency over the interval. Returns when the window ends or Ctrl-C
 * comes. opened is when the window opened, total gathers everything. */
static void run_timeline(thread_ctx_t *ctxs, const int num_threads, const int duration_sec,
                         FILE *out, timeline_t *t, timeline_run_t *run,
                         worker_stats_t *total, const struct timespec *opened)
{
    const double iv = timeline_interval(duration_sec, t->ramp_sec);
    int rows = (int)(duration_sec / iv + 0.5);
    if (rows < 1) rows = 1;

    timeline_print_header(out, t->num_idle > 0);
    double prev = 0;
    for (int k = 1; k <= rows && g_running; k++) {
        const double at = k == rows ? duration_sec : k * iv;
        sleep_running((long)(at * 1000.0) - ms_since(opened));
        if (!g_running) break;
        ctl_all(ctxs, num_threads, CTL_SNAPSHOT | CTL_RESET);
        if (!g_running) break;

        timeline_row_t row;
        stats_clear(run->cur);
        timeline_collect(ctxs, num_threads, &row, run->cur);
        const double now_s = ms_since(opened) / 1000.0;
        timeline_fill_row(&row, run->cur, now_s, now_s - prev);
        prev = now_s;
        timeline_add(t, &row);
        timeline_print_row(out, &row, t->num_idle > 0);

        run->cur->conns_active = 0;   /* a count, not a sum: the end's is what is reported */
        timeline_account(run, t, run->cur, at, row.elapsed);
        stats_merge(total, run->cur);
    }
}

/* ── --skew ────────────────────────────────────────────────────────── */

#define SKEW_LOOKS 16      /* readings of the CPU that answers each connection */
#define SKEW_CPUS  4096    /* CPU numbers a reading can name */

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

/* The core cpu is on, as the lowest CPU among its SMT siblings; cpu itself if
   sysfs doesn't say */
static int core_of(const int cpu)
{
    char path[96];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    int first = cpu;
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &first) != 1 || first < 0 || first >= SKEW_CPUS)
            first = cpu;
        fclose(f);
    }
    return first;
}

/* The CPU a connection's readings name most often (the lowest on a tie), with
   how many name it (hits) and how many it has (valid); -1 if it has none, or
   was reopened between them. With --skew-cpus, a reading that names another
   CPU than the server's is left out. */
static int skew_mode(const int16_t *row, const uint8_t *server_cpus, int *hits, int *valid)
{
    int mode = -1;
    *hits = *valid = 0;
    for (int k = 0; k < SKEW_LOOKS; k++) {
        if (row[k] == -2) {
            *hits = *valid = 0;
            return -1;
        }
        if (row[k] < 0 || (server_cpus && (row[k] >= SKEW_CPUS || !server_cpus[row[k]])))
            continue;
        (*valid)++;
        int n = 0;
        for (int j = 0; j < SKEW_LOOKS; j++)
            n += row[j] == row[k];
        if (n > *hits || (n == *hits && row[k] < mode)) {
            *hits = n;
            mode = row[k];
        }
    }
    return mode;
}

static int cmp_int(const void *a, const void *b)
{
    const int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* A server CPU and the connections placed on it: most first, then CPU order */
typedef struct { int cpu, conns; } cpu_conns_t;

static int cmp_conns_desc(const void *a, const void *b)
{
    const cpu_conns_t *x = a, *y = b;
    if (x->conns != y->conns)
        return x->conns > y->conns ? -1 : 1;
    return (x->cpu > y->cpu) - (x->cpu < y->cpu);
}

/* --skew-cost: request t's figures from one window's stats, against what the
   window offered it */
static void skew_tpl_fill(skew_tpl_t *out, const worker_stats_t *s, const int t,
                          const double offered)
{
    out->responses = s->tpl_responses[t];
    out->ratio = offered > 0 ? (double)s->tpl_responses[t] / offered : 0;
    if (s->tpl_latency && t < s->num_tpl_latency && s->tpl_latency[t].count) {
        out->p50_us  = hist_percentile(&s->tpl_latency[t], 0.50);
        out->p99_us  = hist_percentile(&s->tpl_latency[t], 0.99);
        out->p999_us = hist_percentile(&s->tpl_latency[t], 0.999);
    }
}

/* --skew, once the warmup and --settle are over. First a window of -d with
 * every connection busy, the even one. Then SKEW_LOOKS readings of the CPU that
 * last answered each connection, a couple of its response times apart, and
 * each connection is placed on the CPU its readings name most often: the server
 * thread that writes its responses runs there. A connection's thread never
 * changes, so connections served by one thread are placed together however
 * that thread moves between CPUs, as long as it mostly stays put; a server that
 * hands requests to any thread scatters its connections at random.
 *
 * Then share_pct of those CPUs, whole ones, go quiet (with --skew-keep, all but
 * that many): their connections stop sending and stay open. The CPUs that keep their load are spread over as many
 * cores as there are, so that a server pinned to its CPUs loses what one the
 * scheduler places would. A CPU with under a quarter of the median CPU's
 * connections is no CPU of the server's, but a stray reading. Only connections
 * placed on a CPU that keeps its load stay busy: those on a stray CPU, with no
 * reading, or reopened in between go quiet too, so every server keeps the
 * same share of its connections busy, wherever its readings fall. With
 * --skew-active, exactly that many of them stay busy, as evenly as they can
 * over the CPUs that keep their load, picked in a shuffled order so that they
 * are spread over gcannon's threads and not its first connections. The run
 * fails when those CPUs hold fewer.
 *
 * --skew-cost quiets nothing: the --skew-active busy ones take the second
 * request and every other connection the first, so the work stays the same and
 * only where it lands changes. Its readings run in a closed loop, which keeps
 * a server's threads on their CPUs where the --rate pace would let them roam.
 *
 * Then settle_sec, for the server to do whatever it does about it, and the
 * caller measures the skewed window. Returns 0, or -1 when Ctrl-C came, or the
 * even window had no responses, or no reading placed a connection anywhere. */
static int run_skew(thread_ctx_t *ctxs, const int num_threads, const int window_sec,
                    const uint8_t *server_cpus, skew_result_t *res)
{
    worker_stats_t *even = calloc(1, sizeof(*even));
    if (!even) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    /* --skew-cost compares the two requests: keep their histograms too */
    const int ntpl = ctxs[0].worker.stats.num_tpl_latency;
    if (res->cost && ntpl > 0) {
        even->tpl_latency = calloc(ntpl, sizeof(latency_hist_t));
        even->num_tpl_latency = ntpl;
        if (!even->tpl_latency) {
            fprintf(stderr, "Error: out of memory\n");
            exit(1);
        }
    }
    ctl_all(ctxs, num_threads, CTL_RESET);
    struct timespec opened;
    clock_gettime(CLOCK_MONOTONIC, &opened);
    fprintf(stderr, "gcannon: even window open\n");
    sleep_running(window_sec * 1000L);
    if (g_running)
        ctl_all(ctxs, num_threads, CTL_SNAPSHOT);
    if (!g_running) {
        free(even);
        return -1;
    }
    fprintf(stderr, "gcannon: even window closed\n");

    struct timespec closed = opened;
    for (int i = 0; i < num_threads; i++) {
        const worker_t *w = &ctxs[i].worker;
        stats_merge(even, w->snap);
        if (w->snap_at.tv_sec > closed.tv_sec ||
            (w->snap_at.tv_sec == closed.tv_sec && w->snap_at.tv_nsec > closed.tv_nsec))
            closed = w->snap_at;
    }
    res->even_sec = (closed.tv_sec - opened.tv_sec) + (closed.tv_nsec - opened.tv_nsec) / 1e9;
    res->even_rps = res->even_sec > 0 ? even->responses / res->even_sec : 0;
    res->even_p50_us = stats_percentile(even, 0.50);
    res->even_p99_us = stats_percentile(even, 0.99);
    if (res->cost) {
        /* Until the skew, --skew-active connections send the second request */
        int fleet = 0;
        for (int i = 0; i < num_threads; i++)
            fleet += ctxs[i].worker.num_active;
        const double each = res->even_sec * 1e9 / (double)ctxs[0].worker.interval_ns;
        skew_tpl_fill(&res->even_tpl[0], even, 0, (fleet - res->active) * each);
        skew_tpl_fill(&res->even_tpl[1], even, 1, res->active * each);
    }
    const uint64_t answered = even->responses;
    free(even->tpl_latency);
    free(even);
    if (!answered) {
        fprintf(stderr, "Error: --skew: no responses in the even window\n");
        return -1;
    }

    /* The readings. A connection is answered every conns/rps seconds; two of
       those apart, it has had a response since the last, kept within 20 ms
       to 250 ms. */
    int conns = 0;
    for (int i = 0; i < num_threads; i++)
        conns += ctxs[i].worker.num_active;
    long gap_ms = (long)(2000.0 * conns / res->even_rps);
    if (gap_ms < 20)  gap_ms = 20;
    if (gap_ms > 250) gap_ms = 250;
    /* --skew-cost: the readings in a closed loop. The paced load leaves the
       server room to spare, and threads it hasn't pinned then move from CPU to
       CPU, so a reading would name no thread; busy, each stays put. A second
       of it first, for them to settle. */
    if (res->cost) {
        fprintf(stderr, "gcannon: closed loop for the readings\n");
        ctl_all(ctxs, num_threads, CTL_BURST);
        sleep_running(1000);
    }
    for (int k = 0; k < SKEW_LOOKS && g_running; k++) {
        if (k) sleep_running(gap_ms);
        for (int i = 0; i < num_threads; i++)
            ctxs[i].worker.look_next = k;
        ctl_all(ctxs, num_threads, CTL_LOOK);
    }
    if (!g_running) return -1;
    res->looks = SKEW_LOOKS;
    res->conns = conns;

    /* Each connection's CPU, and each CPU's connections */
    int *count = calloc(SKEW_CPUS, sizeof(int));
    int *sizes = calloc(SKEW_CPUS, sizeof(int));
    uint8_t *server = calloc(SKEW_CPUS, 1), *keep = calloc(SKEW_CPUS, 1),
            *core_kept = calloc(SKEW_CPUS, 1);
    int16_t *place = malloc((size_t)conns * sizeof(*place));
    if (!count || !sizes || !server || !keep || !core_kept || !place) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    uint64_t hits_sum = 0, valid_sum = 0;
    for (int t = 0, j = 0; t < num_threads; t++) {
        const worker_t *w = &ctxs[t].worker;
        for (int i = 0; i < w->num_active; i++, j++) {
            int hits, valid;
            int cpu = skew_mode(&w->look_cpu[(size_t)i * SKEW_LOOKS], server_cpus, &hits, &valid);
            if (cpu >= SKEW_CPUS) cpu = -1;   /* past what is counted: not placed */
            place[j] = (int16_t)cpu;
            if (cpu < 0) continue;
            count[cpu]++;
            hits_sum += hits;
            valid_sum += valid;
        }
    }
    res->agreement = valid_sum ? (double)hits_sum / valid_sum : 0;

    /* The server's CPUs: those with a quarter of the median CPU's connections */
    int n = 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (count[c]) sizes[n++] = count[c];
    qsort(sizes, n, sizeof(int), cmp_int);
    const int median = n ? sizes[n / 2] : 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (count[c] && 4 * count[c] >= median) {
            server[c] = 1;
            res->cpus++;
        }
    if (!res->cpus) {
        fprintf(stderr, "Error: --skew: no reading placed a connection on a CPU\n");
        free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
        return -1;
    }

    /* Those that keep their load: the ones holding the most connections, one
       per core first, then the rest of the cores' siblings if more are needed.
       Not the lowest-numbered: where a runtime spreads its work over its
       threads, the readings place connections unevenly, and those CPUs can
       hold fewer than --skew-active. */
    if (res->keep > 0)
        res->cpus_quiet = res->cpus > res->keep ? res->cpus - res->keep : 0;
    else
        res->cpus_quiet = (int)(res->cpus * res->share_pct / 100.0);
    cpu_conns_t *order = malloc((size_t)res->cpus * sizeof(*order));
    if (!order) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    int ranked = 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (server[c])
            order[ranked++] = (cpu_conns_t){ c, count[c] };
    qsort(order, ranked, sizeof(*order), cmp_conns_desc);
    int kept = 0, kept_cpu[SKEW_CPUS];
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < ranked && kept < res->cpus - res->cpus_quiet; k++) {
            const int c = order[k].cpu;
            if (keep[c]) continue;
            const int core = core_of(c);
            if (pass == 0 && core_kept[core]) continue;
            core_kept[core] = 1;
            keep[c] = 1;
            kept_cpu[kept++] = c;
        }
    free(order);

    /* --skew-active: each CPU kept takes its even share of the busy ones, as
       far as it holds them, and those with more make up what others lack */
    int *quota = calloc(SKEW_CPUS, sizeof(int));
    if (!quota) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    if (res->active > 0) {
        int left = res->active;
        for (int k = 0; k < kept; k++) {
            const int c = kept_cpu[k];
            const int want = res->active / kept + (k < res->active % kept);
            quota[c] = want < count[c] ? want : count[c];
            left -= quota[c];
        }
        for (int k = 0; k < kept && left > 0; k++) {
            const int c = kept_cpu[k];
            const int more = count[c] - quota[c] < left ? count[c] - quota[c] : left;
            quota[c] += more;
            left -= more;
        }
        if (left > 0) {
            int held = 0;
            for (int k = 0; k < kept; k++)
                held += count[kept_cpu[k]];
            if (kept == 1)
                fprintf(stderr, "Error: --skew-active: the CPU that keeps its load holds %d "
                                "connections, fewer than %d\n", held, res->active);
            else
                fprintf(stderr, "Error: --skew-active: the %d CPUs that keep their load hold %d "
                                "connections, fewer than %d\n", kept, held, res->active);
            free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
            free(quota);
            return -1;
        }
    }

    /* Every connection, in a shuffled order (a fixed seed, so a run can be
       repeated), which --skew-active takes its busy ones from */
    int *ord_t = malloc((size_t)conns * sizeof(int)), *ord_i = malloc((size_t)conns * sizeof(int));
    if (!ord_t || !ord_i) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    for (int t = 0, j = 0; t < num_threads; t++)
        for (int i = 0; i < ctxs[t].worker.num_active; i++, j++) {
            ord_t[j] = t;
            ord_i[j] = i;
        }
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    for (int j = conns - 1; j > 0; j--) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        const int r = (int)(rng % (uint64_t)(j + 1));
        const int st = ord_t[j], si = ord_i[j];
        ord_t[j] = ord_t[r]; ord_i[j] = ord_i[r];
        ord_t[r] = st;       ord_i[r] = si;
    }
    int *offset = calloc(num_threads, sizeof(int));
    if (!offset) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    for (int t = 1; t < num_threads; t++)
        offset[t] = offset[t - 1] + ctxs[t - 1].worker.num_active;
    for (int j = 0; j < conns; j++) {
        worker_t *w = &ctxs[ord_t[j]].worker;
        const int i = ord_i[j];
        const int cpu = place[offset[ord_t[j]] + i];
        const int placed = cpu >= 0 && server[cpu];
        int busy = placed && keep[cpu];
        if (busy && res->active > 0) {
            busy = quota[cpu] > 0;
            if (busy) quota[cpu]--;
        }
        w->quiet[i] = !busy;
        res->conns_unplaced += !placed;
    }
    free(ord_t); free(ord_i); free(offset); free(quota);
    ctl_all(ctxs, num_threads, res->cost ? CTL_SWITCH | CTL_PACE : CTL_QUIET);
    /* A worker unmarks the ones it couldn't park (reopening just then) */
    for (int t = 0; t < num_threads; t++) {
        const worker_t *w = &ctxs[t].worker;
        for (int i = 0; i < w->num_active; i++)
            res->conns_quiet += w->quiet[i];
    }
    free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
    if (!g_running) return -1;

    if (res->cost) {
        /* Nothing went quiet: the ones left unmarked took the second request */
        res->conns_switched = conns - res->conns_quiet;
        res->cpus_switched  = res->cpus - res->cpus_quiet;
        res->conns_quiet = 0;
        res->cpus_quiet  = 0;
        fprintf(stderr, "gcannon: skew: %d connections on %d of %d server CPUs took the second "
                        "request, the other %d the first; settling for %ds\n",
                res->conns_switched, res->cpus_switched, res->cpus,
                conns - res->conns_switched, res->settle_sec);
    } else {
        fprintf(stderr, "gcannon: skew: %d of %d server CPUs quiet, %d of %d connections; "
                        "settling for %ds\n",
                res->cpus_quiet, res->cpus, res->conns_quiet, conns, res->settle_sec);
    }
    sleep_running(res->settle_sec * 1000L);
    return g_running ? 0 : -1;
}

/* ── --session-rate ────────────────────────────────────────────────── */

#define SESS_ROW_MS 5000   /* the timeline's spacing */

/* The items of a comma-separated list, which may have empty ones */
static int count_items(const char *s)
{
    int n = 1;
    for (; *s; s++)
        n += *s == ',';
    return n;
}

/* A weight: a positive number */
static int parse_weight(const char *s, double *w)
{
    char *end;
    errno = 0;
    *w = strtod(s, &end);
    return end == s || *end || errno || !(*w > 0) || *w > 1e12 ? -1 : 0;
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

/* --session-rate "640,1590,2540": new sessions a second, a step each */
static int parse_rates(const char *s, int *out)
{
    char *dup = strdup(s), *p = dup, *tok;
    int n = 0;
    while (dup && (tok = strsep(&p, ",")))
        if (parse_count(tok, 10000000, &out[n++]) < 0) {
            free(dup);
            return -1;
        }
    free(dup);
    return dup ? n : -1;
}

/* --session-requests "1-9:20,25:15": a range of counts or one count, with a
   weight each */
static int parse_requests(const char *s, sess_requests_t *out)
{
    char *dup = strdup(s), *p = dup, *tok;
    int n = 0;
    while (dup && (tok = strsep(&p, ","))) {
        sess_requests_t *r = &out[n++];
        char *dash = strchr(tok, '-');
        if (dash)
            *dash = '\0';
        if (split_weight(dash ? dash + 1 : tok, &r->weight) < 0 ||
            parse_count(tok, 1000000000, &r->lo) < 0 ||
            (dash && parse_count(dash + 1, 1000000000, &r->hi) < 0)) {
            free(dup);
            return -1;
        }
        if (!dash)
            r->hi = r->lo;
        if (r->hi < r->lo) {
            free(dup);
            return -1;
        }
    }
    free(dup);
    return dup ? n : -1;
}

/* --think "250ms", or "10ms:50,2s:50": the mean of an exponential gap, with a
   weight each; 0 is no gap */
static int parse_think(const char *s, sess_think_t *out)
{
    char *dup = strdup(s), *p = dup, *tok;
    int n = 0;
    while (dup && (tok = strsep(&p, ","))) {
        sess_think_t *t = &out[n++];
        uint64_t us = 0;
        if (split_weight(tok, &t->weight) < 0 ||
            (strcmp(tok, "0") != 0 && parse_latency(tok, &us) < 0)) {
            free(dup);
            return -1;
        }
        t->mean_ns = us * 1000;
    }
    free(dup);
    return dup ? n : -1;
}

/* --session-mix "80,15,4,1": a weight per template */
static int parse_mix(const char *s, double *out)
{
    char *dup = strdup(s), *p = dup, *tok;
    int n = 0;
    while (dup && (tok = strsep(&p, ",")))
        if (parse_weight(tok, &out[n++]) < 0) {
            free(dup);
            return -1;
        }
    free(dup);
    return dup ? n : -1;
}

/* A zeroed worker_stats_t, with per-template histograms if there are several */
static worker_stats_t *stats_new(const int num_templates)
{
    worker_stats_t *s = calloc(1, sizeof(*s));
    if (s && num_templates > 1) {
        s->tpl_latency = calloc(num_templates, sizeof(latency_hist_t));
        s->num_tpl_latency = num_templates;
    }
    if (!s || (num_templates > 1 && !s->tpl_latency)) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    return s;
}

static void stats_free(worker_stats_t *s)
{
    if (s)
        free(s->tpl_latency);
    free(s);
}

/* The figures of a stretch of the run: the stats, and the sessions' counters */
typedef struct sess_acc {
    worker_stats_t *s;
    sess_stats_t   *ss;
} sess_acc_t;

typedef struct sess_run {
    thread_ctx_t      *ctxs;
    int                num_threads;
    int                num_templates;
    const sess_plan_t *plan;
    FILE              *out;          /* the step table */
    struct timespec    t0;           /* when the first step began */
    sess_acc_t         piece;        /* the workers' copies at a cut, summed */
    sess_acc_t         row;          /* since the timeline's last row */
    sess_acc_t         win;          /* since the window opened */
    worker_stats_t    *a, *b;        /* win.s takes turns between these, so the best
                                        window passed is kept */
    int                in_window;
    int                rows;         /* the next row is due at (rows + 1) * SESS_ROW_MS */
    long               row_ms;       /* when the last one was cut */
    int                step;         /* the step running, 1-based */
    sess_result_t     *res;
} sess_run_t;

/* Every worker copies its figures out and starts them again (CTL_SNAPSHOT |
   CTL_RESET), as --ramp-up's timeline does. The copies, summed, go to the
   timeline's row, and to the window while one is open. */
static void sess_cut(sess_run_t *r)
{
    ctl_all(r->ctxs, r->num_threads, CTL_SNAPSHOT | CTL_RESET);
    stats_clear(r->piece.s);
    memset(r->piece.ss, 0, sizeof(*r->piece.ss));
    for (int i = 0; i < r->num_threads; i++) {
        const worker_t *w = &r->ctxs[i].worker;
        stats_merge(r->piece.s, w->snap);
        sess_stats_merge(r->piece.ss, w->ss_snap, 0);
    }
    stats_merge(r->row.s, r->piece.s);
    sess_stats_merge(r->row.ss, r->piece.ss, 1);
    if (r->in_window) {
        stats_merge(r->win.s, r->piece.s);
        sess_stats_merge(r->win.ss, r->piece.ss, 1);
    }
}

/* A line of the timeline, on stderr: what the interval since the last
   brought */
static void sess_row(sess_run_t *r)
{
    sess_cut(r);
    const long now = ms_since(&r->t0);
    const sess_row_t row = {
        .t         = now / 1000.0,
        .step      = r->step,
        .open      = r->row.ss->open,
        .arrivals  = r->row.ss->arrivals,
        .completed = r->row.ss->completed,
        .rps       = now > r->row_ms ? r->row.s->responses * 1000.0 / (now - r->row_ms) : 0,
        .p50_us    = stats_percentile(r->row.s, 0.50),
        .p99_us    = stats_percentile(r->row.s, 0.99),
    };
    sess_result_t *res = r->res;
    if (res->num_rows % 64 == 0) {
        sess_row_t *grown = realloc(res->rows, (size_t)(res->num_rows + 64) * sizeof(*grown));
        if (!grown) {
            fprintf(stderr, "Error: out of memory\n");
            exit(1);
        }
        res->rows = grown;
    }
    res->rows[res->num_rows++] = row;
    sess_print_row(stderr, &row);
    stats_clear(r->row.s);
    memset(r->row.ss, 0, sizeof(*r->row.ss));
    r->row_ms = now;
    r->rows++;
}

/* Run until until_ms from the first step's start, cutting a row of the
   timeline at every SESS_ROW_MS on the way. 0, or -1 on Ctrl-C. */
static int sess_wait(sess_run_t *r, const long until_ms)
{
    while (g_running) {
        const long row_at = (long)(r->rows + 1) * SESS_ROW_MS;
        const long to = row_at < until_ms ? row_at : until_ms;
        sleep_running(to - ms_since(&r->t0));
        if (!g_running)
            break;
        if (to == row_at)
            sess_row(r);
        if (to == until_ms)
            return 0;
    }
    return -1;
}

/* One window's figures, and whether it passed */
static sess_step_t sess_evaluate(const sess_run_t *r, const worker_stats_t *s,
                                 const sess_stats_t *ss, const int retry, const double elapsed)
{
    const sess_plan_t *p = r->plan;
    sess_step_t st = {
        .step            = r->step,
        .rate            = p->rates[r->step - 1],
        .retry           = retry,
        .elapsed_sec     = elapsed,
        .arrivals        = ss->arrivals,
        .dropped         = ss->dropped,
        .completed       = ss->completed,
        .failed          = ss->failed,
        .open            = ss->open,
        .open_max        = ss->open_max,
        .silent          = ss->silent,
        .requests        = s->requests,
        .responses       = s->responses,
        .samples         = s->latency_count,
        .p50_us          = stats_percentile(s, 0.50),
        .p90_us          = stats_percentile(s, 0.90),
        .p99_us          = stats_percentile(s, 0.99),
        .p999_us         = stats_percentile(s, 0.999),
        .connect_p50_us  = hist_percentile(&ss->connect, 0.50),
        .connect_p99_us  = hist_percentile(&ss->connect, 0.99),
        .connect_samples = ss->connect.count,
        .reconnects      = s->reconnects,
        .retried         = ss->retried,
        .connect_errors  = s->connect_errors,
        .read_errors     = s->read_errors,
        .timeouts        = s->timeouts,
        .status_2xx      = s->status_2xx,
        .status_3xx      = s->status_3xx,
        .status_4xx      = s->status_4xx,
        .status_5xx      = s->status_5xx,
        .status_other    = s->status_other,
        .unexpected      = unexpected_responses(s, p->expected_status),
        .num_tpl         = r->num_templates,
    };
    for (int t = 0; t < r->num_templates; t++) {
        st.tpl[t].responses = s->tpl_responses[t];
        if (s->tpl_latency) {
            st.tpl[t].p50_us  = hist_percentile(&s->tpl_latency[t], 0.50);
            st.tpl[t].p99_us  = hist_percentile(&s->tpl_latency[t], 0.99);
            st.tpl[t].p999_us = hist_percentile(&s->tpl_latency[t], 0.999);
        } else {   /* one template: every request is its */
            st.tpl[t].p50_us  = st.p50_us;
            st.tpl[t].p99_us  = st.p99_us;
            st.tpl[t].p999_us = st.p999_us;
        }
    }
    if (st.dropped)                                  st.verdict = RAMP_DROPPED;
    else if (!st.responses)                          st.verdict = RAMP_RESPONSES;
    else if (st.silent)                              st.verdict = RAMP_SILENT;
    else if (st.unexpected)                          st.verdict = RAMP_STATUS;
    else if (st.connect_errors || st.read_errors)    st.verdict = RAMP_ERRORS;
    else if (p->p99_us && st.p99_us > p->p99_us)     st.verdict = RAMP_P99;
    else                                             st.verdict = RAMP_OK;
    return st;
}

/* --session-rate: the steps, back to back. Each sets the rate sessions
 * arrive at, keeps the load running --settle while the open sessions grow to
 * their new number (none at the rate of the step before, where they are
 * there already), then measures one -d window. The workers copy their
 * figures out every SESS_ROW_MS for the timeline and at both edges of the
 * window, and a window is the cuts inside it, summed. A failing window is
 * measured again straight away, up to --ramp-tries in all, and the run stops
 * after a step none of whose windows passed.
 *
 * Returns the stats of the last window that passed, or else of the last
 * window measured; NULL if Ctrl-C came before any. */
static worker_stats_t *run_sessions(sess_run_t *r)
{
    const sess_plan_t *p = r->plan;
    sess_result_t *res = r->res;
    worker_stats_t *cur = r->a, *best = NULL;
    int cap = 0;
    res->plan = p;
    res->best = -1;
    res->stop = RAMP_INTERRUPTED;

    /* No warmup: wait only for every worker's loop to run, so the first
       CTL_STEP reaches it */
    for (int i = 0; i < r->num_threads && g_running; i++)
        while (!atomic_load_explicit(&r->ctxs[i].worker.sess_up, memory_order_acquire) &&
               g_running)
            nanosleep(&(struct timespec){ .tv_sec = 0, .tv_nsec = 100000 }, NULL);
    sess_print_header(r->out, r->num_templates);
    clock_gettime(CLOCK_MONOTONIC, &r->t0);
    for (int k = 0; k < p->num_rates; k++) {
        const int rate = p->rates[k];
        for (int i = 0; i < r->num_threads; i++)
            r->ctxs[i].worker.arr_rate_next = (double)rate / r->num_threads;
        ctl_all(r->ctxs, r->num_threads, CTL_STEP);
        r->step = k + 1;
        fprintf(stderr, "gcannon: step %d begins, %d sessions/s\n", r->step, rate);
        const long settle_ms = k > 0 && rate == p->rates[k - 1] ? 0 : p->settle_sec * 1000L;
        if (sess_wait(r, ms_since(&r->t0) + settle_ms) < 0)
            goto out;

        int passed = 0;
        ramp_verdict_t failed = RAMP_OK;
        for (int t = 0; t < p->tries && !passed; t++) {
            sess_cut(r);   /* the window opens */
            r->win.s = cur;
            stats_clear(cur);
            memset(r->win.ss, 0, sizeof(*r->win.ss));
            r->in_window = 1;
            struct timespec opened;
            clock_gettime(CLOCK_MONOTONIC, &opened);
            fprintf(stderr, "gcannon: step %d window open, %d sessions/s\n", r->step, rate);
            if (sess_wait(r, ms_since(&r->t0) + p->window_sec * 1000L) < 0)
                goto out;   /* a window cut short says nothing */
            sess_cut(r);   /* ...and closes when the last worker has copied its figures */
            r->in_window = 0;
            fprintf(stderr, "gcannon: step %d window closed\n", r->step);
            struct timespec closed = opened;
            for (int i = 0; i < r->num_threads; i++) {
                const struct timespec *at = &r->ctxs[i].worker.snap_at;
                if (at->tv_sec > closed.tv_sec ||
                    (at->tv_sec == closed.tv_sec && at->tv_nsec > closed.tv_nsec))
                    closed = *at;
            }
            const double elapsed = (closed.tv_sec - opened.tv_sec)
                                 + (closed.tv_nsec - opened.tv_nsec) / 1e9;

            if (res->num_steps == cap) {
                cap = cap ? cap * 2 : 16;
                sess_step_t *grown = realloc(res->steps, (size_t)cap * sizeof(*grown));
                if (!grown) {
                    fprintf(stderr, "Error: out of memory\n");
                    exit(1);
                }
                res->steps = grown;
            }
            const sess_step_t st = sess_evaluate(r, cur, r->win.ss, t > 0, elapsed);
            res->steps[res->num_steps++] = st;
            passed = st.verdict == RAMP_OK;
            sess_print_step(r->out, &st, p->p99_us, !passed && t + 1 < p->tries);
            if (passed) {
                /* best keeps it; the windows after it go to the other buffer */
                res->best = res->num_steps - 1;
                best = cur;
                cur = cur == r->a ? r->b : r->a;
            } else {
                failed = st.verdict;
            }
        }
        if (!passed) {
            res->stop = failed;
            goto out;
        }
    }
    res->stop = RAMP_END;
out:
    /* The rest of the last interval, unless Ctrl-C cut it */
    if (g_running && ms_since(&r->t0) - r->row_ms > 200)
        sess_row(r);
    return best ? best : (res->num_steps ? cur : NULL);
}

/* ── main ──────────────────────────────────────────────────────────── */

int main(int argc, char **argv)
{
    int num_connections = 100;
    int num_threads = 1;
    int duration_sec = 10;
    int pipeline_depth = 1;
    int requests_per_conn = 0; /* 0 = keep-alive forever */
    int expected_status = 200; /* expected HTTP status code */
    int ws_mode = 0;
    int tui_mode = 0;
    int json_mode = 0;
    int cqe_latency = 0;
    int per_tpl_latency = 0;
    int recv_buf_size = RECV_BUF_SIZE_DEFAULT;
    int hist_buckets = 0; /* 0 = default (10) */
    double rate = 0;          /* --rate: total req/s; 0 = closed loop */
    int addr_span = 1;        /* --addr-span: consecutive target addresses */
    int connect_limit = 0;    /* --connect-limit: first attempts in flight per thread
                                 (for https, through the handshake) */
    int warmup_max_sec = WARMUP_MAX_MS / 1000;
    int settle_sec = 0;
    ramp_plan_t ramp = { .factor = 2.0, .tries = 2 };   /* --ramp-p99; x2 unless --ramp-step */
    int ramp_start_set = 0, ramp_step_set = 0, ramp_tries_set = 0;
    int ramp_up_sec = 0, ramp_up_set = 0;   /* --ramp-up */
    int idle_count = -1;                    /* --idle: a count... */
    double idle_pct = 0;                    /* ...or a share of -c */
    int idle_set = 0;
    double skew_pct = 0;                    /* --skew: of the server's CPUs, those quieted */
    int skew_keep = 0;                      /* --skew-keep: ...or the number that keep their load */
    int skew_active = 0;                    /* --skew-active: busy connections, 0 = all of theirs */
    int skew_cost = 0;                      /* --skew-cost: move the second request, quiet nothing */
    int skew_settle_sec = 10, skew_settle_set = 0;   /* --skew-settle */
    const char *skew_cpus = NULL;           /* --skew-cpus: the server's CPUs... */
    static uint8_t skew_mask[SKEW_CPUS];    /* ...as a mask */
    const char *ws_message = "hello";
    const char *url = NULL;
    const char *raw_files = NULL;
    const char *raw_dir = NULL;                 /* --raw-dir: every file in it, one template each */
    uint64_t seed = 0;                          /* --seed: the same placeholder values every run */
    int seed_set = 0;
    int no_catch_up = 0;                        /* --no-catch-up: a late connection skips what it missed */
    const char *sess_rates = NULL;              /* --session-rate, as given... */
    const char *sess_requests = NULL;           /* --session-requests */
    const char *sess_think = NULL;              /* --think */
    const char *sess_mix = NULL;                /* --session-mix */
    int connect_limit_set = 0;

    /* Parse CLI args */
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') {
            url = argv[i];
        } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            num_connections = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            num_threads = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) {
            duration_sec = parse_duration(argv[++i]);
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            pipeline_depth = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            requests_per_conn = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            expected_status = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--raw") == 0 || strcmp(argv[i], "-R") == 0) && i + 1 < argc) {
            raw_files = argv[++i];
        } else if (strcmp(argv[i], "--raw-dir") == 0 && i + 1 < argc) {
            raw_dir = argv[++i];
        } else if (strcmp(argv[i], "--seed") == 0 && i + 1 < argc) {
            const char *v = argv[++i];
            char *end = NULL;
            errno = 0;
            const unsigned long long n = isdigit((unsigned char)v[0]) ? strtoull(v, &end, 10) : 0;
            if (!isdigit((unsigned char)v[0]) || !end || *end || errno == ERANGE) {
                fprintf(stderr, "Error: --seed takes an unsigned 64-bit integer (got '%s')\n", v);
                return 1;
            }
            seed = (uint64_t)n;
            seed_set = 1;
        } else if (strcmp(argv[i], "--ws") == 0) {
            ws_mode = 1;
        } else if (strcmp(argv[i], "--ws-msg") == 0 && i + 1 < argc) {
            ws_message = argv[++i];
            ws_mode = 1;
        } else if (strcmp(argv[i], "--tui") == 0) {
            tui_mode = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_mode = 1;
        } else if ((strcmp(argv[i], "--buckets") == 0 || strcmp(argv[i], "-b") == 0) && i + 1 < argc) {
            hist_buckets = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--cqe-latency") == 0) {
            cqe_latency = 1;
        } else if (strcmp(argv[i], "--recv-buf") == 0 && i + 1 < argc) {
            recv_buf_size = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--per-tpl-latency") == 0) {
            per_tpl_latency = 1;
        } else if (strcmp(argv[i], "--no-catch-up") == 0) {
            no_catch_up = 1;
        } else if (strcmp(argv[i], "--rate") == 0 && i + 1 < argc) {
            rate = atof(argv[++i]);
            if (rate <= 0) {
                fprintf(stderr, "Error: --rate must be a positive number of requests/s\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--addr-span") == 0 && i + 1 < argc) {
            addr_span = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--connect-limit") == 0 && i + 1 < argc) {
            connect_limit = atoi(argv[++i]);
            connect_limit_set = 1;
        } else if (strcmp(argv[i], "--session-rate") == 0 && i + 1 < argc) {
            sess_rates = argv[++i];
        } else if (strcmp(argv[i], "--session-requests") == 0 && i + 1 < argc) {
            sess_requests = argv[++i];
        } else if (strcmp(argv[i], "--think") == 0 && i + 1 < argc) {
            sess_think = argv[++i];
        } else if (strcmp(argv[i], "--session-mix") == 0 && i + 1 < argc) {
            sess_mix = argv[++i];
        } else if (strcmp(argv[i], "--warmup-max") == 0 && i + 1 < argc) {
            warmup_max_sec = parse_duration(argv[++i]);
        } else if (strcmp(argv[i], "--settle") == 0 && i + 1 < argc) {
            settle_sec = parse_duration(argv[++i]);
        } else if (strcmp(argv[i], "--ramp-p99") == 0 && i + 1 < argc) {
            if (parse_latency(argv[++i], &ramp.p99_us) < 0) {
                fprintf(stderr, "Error: --ramp-p99 takes a latency with its unit, "
                                "like 5ms, 500us or 1.5s (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--ramp") == 0 && i + 1 < argc) {
            ramp.start = atoi(argv[++i]);
            ramp_start_set = 1;
        } else if (strcmp(argv[i], "--idle") == 0 && i + 1 < argc) {
            if (parse_idle(argv[++i], &idle_count, &idle_pct) < 0) {
                fprintf(stderr, "Error: --idle takes a number of connections or a "
                                "percentage of -c, like 900000 or 90%% (got '%s')\n", argv[i]);
                return 1;
            }
            idle_set = 1;
        } else if (strcmp(argv[i], "--ramp-up") == 0 && i + 1 < argc) {
            ramp_up_sec = parse_duration(argv[++i]);
            ramp_up_set = 1;
        } else if (strcmp(argv[i], "--ramp-step") == 0 && i + 1 < argc) {
            if (parse_ramp_step(argv[++i], &ramp.factor, &ramp.increment) < 0) {
                fprintf(stderr, "Error: --ramp-step takes x<factor> above 1 or "
                                "+<connections> (got '%s')\n", argv[i]);
                return 1;
            }
            ramp_step_set = 1;
        } else if (strcmp(argv[i], "--ramp-tries") == 0 && i + 1 < argc) {
            char *end;
            errno = 0;
            const long v = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || errno || v < 1 || v > 10) {
                fprintf(stderr, "Error: --ramp-tries takes a number of windows from 1 to 10 "
                                "(got '%s')\n", argv[i]);
                return 1;
            }
            ramp.tries = (int)v;
            ramp_tries_set = 1;
        } else if (strcmp(argv[i], "--skew") == 0 && i + 1 < argc) {
            if (parse_skew(argv[++i], &skew_pct) < 0) {
                fprintf(stderr, "Error: --skew takes a share of the server's CPUs, above 0 "
                                "and below 100%%, like 50%% (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-keep") == 0 && i + 1 < argc) {
            if (parse_count(argv[++i], SKEW_CPUS, &skew_keep) < 0) {
                fprintf(stderr, "Error: --skew-keep takes a number of the server's CPUs, "
                                "1 or more (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-active") == 0 && i + 1 < argc) {
            if (parse_count(argv[++i], INT_MAX, &skew_active) < 0) {
                fprintf(stderr, "Error: --skew-active takes a number of connections, "
                                "1 or more (got '%s')\n", argv[i]);
                return 1;
            }
        } else if (strcmp(argv[i], "--skew-settle") == 0 && i + 1 < argc) {
            skew_settle_sec = parse_duration(argv[++i]);
            skew_settle_set = 1;
        } else if (strcmp(argv[i], "--skew-cpus") == 0 && i + 1 < argc) {
            if (parse_cpu_list(argv[++i], skew_mask) < 0) {
                fprintf(stderr, "Error: --skew-cpus takes the server's CPUs as a list like "
                                "0-31,64-95 (got '%s')\n", argv[i]);
                return 1;
            }
            skew_cpus = argv[i];
        } else if (strcmp(argv[i], "--skew-cost") == 0) {
            skew_cost = 1;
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
                            "[--think <dur|dur:w,...>] [--session-mix <w1,w2,...>]] "
                            "[--version]\n");
            return 1;
        }
    }

    if (raw_files && raw_dir) {
        fprintf(stderr, "Error: --raw and --raw-dir cannot be combined\n");
        return 1;
    }
    if (!url && !raw_files && !raw_dir) {
        fprintf(stderr, "Usage: gcannon <url> -c <conns> -t <threads> "
                        "-d <duration> [-p <pipeline>] [-r <req/conn>] "
                        "[-R|--raw file1,file2,...|--raw-dir <dir>] [--tui] [--json]\n");
        return 1;
    }

    /* Validate counts before anything derives from them. num_threads in
       particular is a divisor below, so -t 0 used to die with SIGFPE. */
    if (num_threads < 1) {
        fprintf(stderr, "Error: -t must be at least 1 (got %d)\n", num_threads);
        return 1;
    }
    if (num_connections < 1) {
        fprintf(stderr, "Error: -c must be at least 1 (got %d)\n", num_connections);
        return 1;
    }
    if (pipeline_depth < 1) {
        fprintf(stderr, "Error: -p must be at least 1 (got %d)\n", pipeline_depth);
        return 1;
    }
    if (duration_sec < 1) {
        fprintf(stderr, "Error: -d must be at least 1 second (got %d)\n", duration_sec);
        return 1;
    }
    if (requests_per_conn < 0) {
        fprintf(stderr, "Error: -r must not be negative (got %d)\n", requests_per_conn);
        return 1;
    }
    if (num_connections < num_threads) {
        /* Threads past the remainder would get zero connections and spin in
           the event loop doing nothing, quietly producing a slower run than
           the flags suggest. */
        fprintf(stderr, "Error: -c (%d) must be at least -t (%d); every thread "
                        "needs at least one connection\n",
                num_connections, num_threads);
        return 1;
    }

    /* --session-rate: sessions arrive, send their requests one at a time and
       leave, so -c is the most open at once, -d and --settle are each step's,
       and --ramp-p99 only a step's threshold. Its steps are its ramp, and its
       sessions open and close their connections as they come and go, so
       nothing that shapes a fixed fleet applies. */
    const int sess_on = sess_rates != NULL;
    if (!sess_on && (sess_requests || sess_think || sess_mix)) {
        fprintf(stderr, "Error: %s needs --session-rate\n",
                sess_requests ? "--session-requests" : sess_think ? "--think" : "--session-mix");
        return 1;
    }
    sess_plan_t sess_plan = {0};
    int *sess_rate_list = NULL;
    sess_requests_t *sess_req = NULL;
    sess_think_t *sess_th = NULL;
    double *sess_mix_w = NULL, *sess_mix_cum = NULL;
    if (sess_on) {
        const char *other = rate > 0 ? "--rate" : requests_per_conn > 0 ? "-r"
                          : ws_mode ? "--ws" : idle_set ? "--idle" : ramp_up_set ? "--ramp-up"
                          : ramp_start_set ? "--ramp" : ramp_step_set ? "--ramp-step"
                          : skew_pct > 0 ? "--skew" : skew_keep > 0 ? "--skew-keep"
                          : skew_active ? "--skew-active" : skew_cost ? "--skew-cost"
                          : skew_settle_set ? "--skew-settle" : skew_cpus ? "--skew-cpus"
                          : tui_mode ? "--tui" : raw_dir ? "--raw-dir"
                          : connect_limit_set ? "--connect-limit"
                          : no_catch_up ? "--no-catch-up" : NULL;
        if (other) {
            fprintf(stderr, "Error: --session-rate cannot be combined with %s\n", other);
            return 1;
        }
        if (pipeline_depth != 1) {
            fprintf(stderr, "Error: --session-rate needs -p 1 (got -p %d): a session has one "
                            "request in flight at a time\n", pipeline_depth);
            return 1;
        }
        if (!sess_requests) {
            fprintf(stderr, "Error: --session-rate needs --session-requests, the requests each "
                            "session sends\n");
            return 1;
        }
        sess_rate_list = calloc(count_items(sess_rates), sizeof(*sess_rate_list));
        sess_req = calloc(count_items(sess_requests), sizeof(*sess_req));
        sess_th = calloc(sess_think ? count_items(sess_think) : 1, sizeof(*sess_th));
        if (!sess_rate_list || !sess_req || !sess_th) {
            fprintf(stderr, "Error: out of memory\n");
            return 1;
        }
        if ((sess_plan.num_rates = parse_rates(sess_rates, sess_rate_list)) < 0) {
            fprintf(stderr, "Error: --session-rate takes new sessions a second for each step, "
                            "comma-separated, like 640,1590,2540 (got '%s')\n", sess_rates);
            return 1;
        }
        if ((sess_plan.num_req = parse_requests(sess_requests, sess_req)) < 0) {
            fprintf(stderr, "Error: --session-requests takes counts and ranges with weights, "
                            "like 1-9:20,25:15,26-99:25 (got '%s')\n", sess_requests);
            return 1;
        }
        if (!sess_think) {
            sess_th[0] = (sess_think_t){ .mean_ns = 0, .weight = 1 };
            sess_plan.num_think = 1;
        } else if ((sess_plan.num_think = parse_think(sess_think, sess_th)) < 0) {
            fprintf(stderr, "Error: --think takes a mean time with its unit, like 250ms, or 0, "
                            "or several with weights, like 10ms:50,2s:50 (got '%s')\n", sess_think);
            return 1;
        }
        if (ramp.p99_us >= TIER2_MAX_US) {
            fprintf(stderr, "Error: --ramp-p99 must be under %ds, the top of the "
                            "latency histogram\n", TIER2_MAX_US / 1000000);
            return 1;
        }
        /* Each list's running shares, which the workers draw from */
        double total = 0, run = 0;
        for (int i = 0; i < sess_plan.num_req; i++) total += sess_req[i].weight;
        for (int i = 0; i < sess_plan.num_req; i++) sess_req[i].cum = (run += sess_req[i].weight) / total;
        total = run = 0;
        for (int i = 0; i < sess_plan.num_think; i++) total += sess_th[i].weight;
        for (int i = 0; i < sess_plan.num_think; i++) sess_th[i].cum = (run += sess_th[i].weight) / total;
        sess_plan.rates           = sess_rate_list;
        sess_plan.req             = sess_req;
        sess_plan.think           = sess_th;
        sess_plan.settle_sec      = settle_sec;
        sess_plan.window_sec      = duration_sec;
        sess_plan.tries           = ramp.tries;
        sess_plan.p99_us          = ramp.p99_us;
        sess_plan.expected_status = expected_status;
        sess_plan.max_open        = num_connections;
        ramp.p99_us = 0;   /* the threshold is the plan's: no --ramp-p99 ramp */
        per_tpl_latency = 1;   /* the step table gives each template's p99 */
    }

    /* --rate paces requests one at a time per connection: a pipeline would
       send several on one schedule slot, and a per-connection quota would end
       a connection's schedule early. */
    if (rate > 0 && pipeline_depth != 1) {
        fprintf(stderr, "Error: --rate needs -p 1 (got -p %d)\n", pipeline_depth);
        return 1;
    }
    if (rate > 0 && requests_per_conn > 0) {
        fprintf(stderr, "Error: --rate cannot be combined with -r\n");
        return 1;
    }
    /* --no-catch-up changes how a connection's own schedule goes on after a late
       answer; with --ramp-up a thread's requests go to whichever connection is
       free, and none has a schedule of its own */
    if (no_catch_up && rate <= 0) {
        fprintf(stderr, "Error: --no-catch-up needs --rate\n");
        return 1;
    }
    if (no_catch_up && ramp_up_set) {
        fprintf(stderr, "Error: --no-catch-up cannot be combined with --ramp-up\n");
        return 1;
    }
    if (addr_span < 1 || addr_span > 65536) {
        fprintf(stderr, "Error: --addr-span must be 1..65536 (got %d)\n", addr_span);
        return 1;
    }
    if (connect_limit < 0) {
        fprintf(stderr, "Error: --connect-limit must not be negative (got %d)\n",
                connect_limit);
        return 1;
    }
    if (warmup_max_sec < 1) {
        fprintf(stderr, "Error: --warmup-max must be at least 1 second\n");
        return 1;
    }
    if (settle_sec < 0) {
        fprintf(stderr, "Error: --settle must not be negative (got %d)\n", settle_sec);
        return 1;
    }

    /* --idle: -c counts them too, and what is left carries the load */
    int num_idle = 0;
    if (idle_set) {
        num_idle = idle_pct > 0 ? (int)(num_connections * idle_pct / 100.0 + 0.5) : idle_count;
        if (num_idle < 1) {
            fprintf(stderr, "Error: --idle comes to no connections out of -c (%d)\n",
                    num_connections);
            return 1;
        }
        if (ws_mode || tui_mode || ramp.p99_us) {
            fprintf(stderr, "Error: --idle cannot be combined with %s\n",
                    ws_mode ? "--ws" : tui_mode ? "--tui" : "--ramp-p99");
            return 1;
        }
        if (num_connections - num_idle < num_threads) {
            fprintf(stderr, "Error: --idle (%d) leaves %d of -c (%d) active, fewer than -t "
                            "(%d); every thread needs at least one\n",
                    num_idle, num_connections - num_idle, num_connections, num_threads);
            return 1;
        }
    }
    const int num_active = num_connections - num_idle;

    /* --ramp-up: opens the rest of the connections, the idle ones included,
       inside the measured window, after a floor of active ones */
    if (!ramp.p99_us && !ramp_up_set && ramp_start_set) {
        fprintf(stderr, "Error: --ramp needs --ramp-p99 or --ramp-up\n");
        return 1;
    }
    if (!ramp.p99_us && ramp_step_set) {
        fprintf(stderr, "Error: --ramp-step needs --ramp-p99\n");
        return 1;
    }
    if (!ramp.p99_us && ramp_tries_set && !sess_on) {
        fprintf(stderr, "Error: --ramp-tries needs --ramp-p99\n");
        return 1;
    }
    if (ramp_up_set) {
        if (ramp.p99_us || tui_mode || ws_mode) {
            fprintf(stderr, "Error: --ramp-up cannot be combined with %s\n",
                    ramp.p99_us ? "--ramp-p99" : tui_mode ? "--tui" : "--ws");
            return 1;
        }
        if (ramp_up_sec < 1) {
            fprintf(stderr, "Error: --ramp-up must be at least 1 second (got %d)\n", ramp_up_sec);
            return 1;
        }
        if (!ramp_start_set) {
            fprintf(stderr, "Error: --ramp-up needs --ramp <n>, the active connections that "
                            "open first\n");
            return 1;
        }
        if (ramp.start < num_threads) {
            fprintf(stderr, "Error: --ramp (%d) must be at least -t (%d); every "
                            "thread needs at least one connection\n",
                    ramp.start, num_threads);
            return 1;
        }
        if (ramp.start > num_active) {
            fprintf(stderr, "Error: --ramp (%d) must not be above the %d active connections\n",
                    ramp.start, num_active);
            return 1;
        }
        if (ramp_up_sec > duration_sec) {
            fprintf(stderr, "Error: --ramp-up (%ds) must not be longer than -d (%ds), the "
                            "window it runs inside\n", ramp_up_sec, duration_sec);
            return 1;
        }
    }
    const int timeline_on = idle_set || ramp_up_set;
    const int floor_conns = ramp_up_set ? ramp.start : num_active;

    /* --ramp-p99: -c is the ceiling and -d each step's window. With --rate, every
       connection keeps the pace -c and --rate give it - one request every c/rate - so
       a step of n connections offers n/c of the rate, and the slots are laid out so
       that the connections of any step spread evenly over the interval (worker.c,
       conn_start_requests). --tui's progress bar counts down one fixed duration. */
    if (ramp.p99_us) {
        if (ramp.p99_us >= TIER2_MAX_US) {
            fprintf(stderr, "Error: --ramp-p99 must be under %ds, the top of the "
                            "latency histogram\n", TIER2_MAX_US / 1000000);
            return 1;
        }
        if (tui_mode) {
            fprintf(stderr, "Error: --ramp-p99 cannot be combined with --tui\n");
            return 1;
        }
        if (!ramp_start_set)
            ramp.start = num_threads;
        if (ramp.start < num_threads) {
            fprintf(stderr, "Error: --ramp (%d) must be at least -t (%d); every "
                            "thread needs at least one connection\n",
                    ramp.start, num_threads);
            return 1;
        }
        if (ramp.start > num_connections) {
            fprintf(stderr, "Error: --ramp (%d) must not be above -c (%d), where "
                            "the ramp stops\n", ramp.start, num_connections);
            return 1;
        }
        ramp.ceiling         = num_connections;
        ramp.window_sec      = duration_sec;
        ramp.settle_sec      = settle_sec;
        ramp.warmup_max_sec  = warmup_max_sec;
        ramp.expected_status = expected_status;
        ramp.reconnect_quota = requests_per_conn > 0;
    }

    /* --skew: a closed loop, each connection kept for as long as the server
       keeps it, so that it stays with the server thread it was placed on */
    if (skew_pct > 0 && skew_keep > 0) {
        fprintf(stderr, "Error: --skew and --skew-keep cannot be combined: one quiets a share "
                        "of the server's CPUs, the other keeps a number of them\n");
        return 1;
    }
    const int skew_on = skew_pct > 0 || skew_keep > 0;
    const char *skew_flag = skew_keep > 0 ? "--skew-keep" : "--skew";
    if (skew_settle_set && !skew_on) {
        fprintf(stderr, "Error: --skew-settle needs --skew or --skew-keep\n");
        return 1;
    }
    if (skew_cpus && !skew_on) {
        fprintf(stderr, "Error: --skew-cpus needs --skew or --skew-keep\n");
        return 1;
    }
    if (skew_active && !skew_on) {
        fprintf(stderr, "Error: --skew-active needs --skew or --skew-keep\n");
        return 1;
    }
    if (skew_cost && !skew_active) {
        fprintf(stderr, "Error: --skew-cost needs --skew-active, the connections that take "
                        "the second request\n");
        return 1;
    }
    if (skew_cost && rate <= 0) {
        fprintf(stderr, "Error: --skew-cost needs --rate: in a closed loop every CPU of the "
                        "server stays busy, and none is left to take work\n");
        return 1;
    }
    if (skew_cost)
        per_tpl_latency = 1;   /* the two requests are what it compares */
    if (skew_on) {
        /* --skew-cost changes what is sent, not whether, so it takes --rate */
        const char *other = rate > 0 && !skew_cost ? "--rate" : idle_set ? "--idle"
                          : ramp.p99_us ? "--ramp-p99" : ramp_up_set ? "--ramp-up"
                          : ws_mode ? "--ws" : tui_mode ? "--tui"
                          : requests_per_conn > 0 ? "-r" : NULL;
        if (other) {
            fprintf(stderr, "Error: %s cannot be combined with %s\n", skew_flag, other);
            return 1;
        }
        if (skew_active >= num_connections) {
            fprintf(stderr, "Error: --skew-active (%d) must be below -c (%d)\n",
                    skew_active, num_connections);
            return 1;
        }
        if (skew_settle_sec < 0) {
            fprintf(stderr, "Error: --skew-settle must not be negative (got %d)\n",
                    skew_settle_sec);
            return 1;
        }
    }

    if (pipeline_depth > PIPELINE_DEPTH_MAX)
        pipeline_depth = PIPELINE_DEPTH_MAX;

    if (recv_buf_size < 512) {
        fprintf(stderr, "Error: --recv-buf must be at least 512\n");
        return 1;
    }
    if (recv_buf_size > 4 * 1024 * 1024) {
        /* Each worker pre-allocates BUF_RING_ENTRIES buffers of this size, so an
           unbounded value (e.g. --recv-buf 1000000000) asks for hundreds of GB
           per worker. Reject obviously-wrong sizes up front. */
        fprintf(stderr, "Error: --recv-buf must be at most %d (each worker "
                        "pre-allocates %d buffers of this size)\n",
                        4 * 1024 * 1024, BUF_RING_ENTRIES);
        return 1;
    }

    /* Resolve target host */
    char host[256] = {0}, path[1024] = "/";
    int port = 80;
    int tls = 0;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;

    if (url) {
        if (parse_url(url, host, sizeof(host), &port, path, sizeof(path), &tls) < 0)
            return 1;
        addr.sin_port = htons(port);
        if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
            struct hostent *he = gethostbyname(host);
            if (!he) {
                fprintf(stderr, "Error: cannot resolve host '%s'\n", host);
                return 1;
            }
            memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
        }
    }

    /* https:// hands the record layer to kernel TLS. Check the kernel can do
       it before connecting anything, or every connection would handshake and
       then fail. */
    const char *tls_sni = NULL;
    if (tls) {
        const int rc = ktls_probe();
        if (rc < 0) {
            fprintf(stderr, "Error: https:// needs kernel TLS, which this kernel "
                            "refused (%s)%s\n", strerror(-rc),
                    rc == -ENOENT ? " - is the tls module loaded?" : "");
            return 1;
        }
        /* SNI carries host names only, never an address (RFC 6066) */
        struct in_addr ip;
        if (inet_pton(AF_INET, host, &ip) != 1)
            tls_sni = host;
    }

    /* Build request templates */
    request_tpl_t *templates = NULL;
    int num_templates = 0;

    if (raw_files || raw_dir) {
        /* --raw's list, or every template file in --raw-dir */
        char **paths = NULL;
        int count = 0;
        if ((raw_dir ? list_raw_dir(raw_dir, &paths, &count)
                     : split_raw_list(raw_files, &paths, &count)) != 0)
            return 1;
        /* strtok_r skips empty fields, so --raw "" and --raw ",,," both get
           here with nothing loaded. num_templates is a divisor in
           start_connect's template assignment, so zero is a SIGFPE. */
        if (count == 0) {
            if (raw_dir)
                fprintf(stderr, "Error: --raw-dir %s holds no template files\n", raw_dir);
            else
                fprintf(stderr, "Error: --raw listed no template files\n");
            free(paths);
            return 1;
        }

        templates = calloc(count, sizeof(request_tpl_t));
        if (!templates) { fprintf(stderr, "Error: out of memory\n"); free_paths(paths, count); return 1; }

        for (int f = 0; f < count; f++) {
            int raw_len;
            char *raw = load_file(paths[f], &raw_len);
            if (!raw) { free_paths(paths, count); return 1; }

            /* If no URL was given, extract host:port from the first raw file's Host header */
            if (!url && num_templates == 0) {
                char *host_hdr = strstr(raw, "Host: ");
                if (!host_hdr) host_hdr = strstr(raw, "host: ");
                if (host_hdr) {
                    host_hdr += 6;
                    char *eol = strstr(host_hdr, "\r\n");
                    int hlen = eol ? (int)(eol - host_hdr) : (int)strlen(host_hdr);
                    if (hlen >= (int)sizeof(host)) hlen = sizeof(host) - 1;
                    memcpy(host, host_hdr, hlen);
                    host[hlen] = '\0';
                    /* Parse host:port */
                    char *colon = strchr(host, ':');
                    if (colon) {
                        *colon = '\0';
                        port = atoi(colon + 1);
                    }
                    addr.sin_port = htons(port);
                    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
                        struct hostent *he = gethostbyname(host);
                        if (!he) {
                            fprintf(stderr, "Error: cannot resolve host '%s'\n", host);
                            free(raw); free_paths(paths, count); return 1;
                        }
                        memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
                    }
                }
            }

            /* Every {RAND:min:max} and {SEQ:start} placeholder: substituted in
             * place (may reallocate raw), and listed in the template */
            request_tpl_t *tpl = &templates[num_templates];
            if (scan_placeholders(&raw, &raw_len, &tpl->ph, &tpl->num_ph, paths[f]) != 0) {
                free(raw); free_paths(paths, count); return 1;
            }

            build_pipeline_from_raw(raw, raw_len, pipeline_depth, tpl);
            num_templates++;
            free(raw);
        }
        free_paths(paths, count);
    } else {
        /* Build GET request from URL */
        templates = calloc(1, sizeof(request_tpl_t));
        if (!templates) { fprintf(stderr, "Error: out of memory\n"); return 1; }
        num_templates = 1;

        char *single_buf;
        int request_len = http_build_pipeline(host, port, path, 1, &single_buf);
        free(single_buf);

        char *pipeline_buf;
        http_build_pipeline(host, port, path, pipeline_depth, &pipeline_buf);

        templates[0].pipeline_buf = pipeline_buf;
        templates[0].request_len  = request_len;
        templates[0].pipeline_len = request_len * pipeline_depth;
    }

    /* --session-rate: each session draws its template by --session-mix's
       weights (even without it), and each template's latency is reported */
    if (sess_on) {
        if (num_templates > MAX_TRACKED_TEMPLATES) {
            fprintf(stderr, "Error: --session-rate takes at most %d templates (got %d): each "
                            "keeps a latency histogram of its own\n",
                    MAX_TRACKED_TEMPLATES, num_templates);
            return 1;
        }
        sess_mix_w = calloc(sess_mix ? count_items(sess_mix) : num_templates, sizeof(double));
        sess_mix_cum = calloc(num_templates, sizeof(double));
        if (!sess_mix_w || !sess_mix_cum) {
            fprintf(stderr, "Error: out of memory\n");
            return 1;
        }
        int n = num_templates;
        if (!sess_mix) {
            for (int i = 0; i < n; i++)
                sess_mix_w[i] = 1;
        } else if ((n = parse_mix(sess_mix, sess_mix_w)) < 0) {
            fprintf(stderr, "Error: --session-mix takes a weight for each template, like "
                            "80,15,4,1 (got '%s')\n", sess_mix);
            return 1;
        } else if (n != num_templates) {
            fprintf(stderr, "Error: --session-mix has %d weight%s for %d template%s\n",
                    n, n == 1 ? "" : "s", num_templates, num_templates == 1 ? "" : "s");
            return 1;
        }
        double total = 0, run = 0;
        for (int i = 0; i < n; i++) total += sess_mix_w[i];
        for (int i = 0; i < n; i++) sess_mix_cum[i] = (run += sess_mix_w[i]) / total;
        sess_plan.mix     = sess_mix_w;
        sess_plan.mix_cum = sess_mix_cum;
        sess_plan.num_mix = n;
    }

    /* Each template's latency histogram is ~234 KB per thread, and past
       MAX_TRACKED_TEMPLATES nothing is reported per template anyway */
    if (per_tpl_latency && num_templates > MAX_TRACKED_TEMPLATES) {
        fprintf(stderr, "Error: --per-tpl-latency takes at most %d templates (got %d): "
                        "each keeps a latency histogram of its own\n",
                MAX_TRACKED_TEMPLATES, num_templates);
        return 1;
    }

    if (skew_cost && num_templates != 2) {
        fprintf(stderr, "Error: --skew-cost takes two --raw templates: the request every "
                        "connection sends, then the one --skew-active of them take (got %d)\n",
                num_templates);
        return 1;
    }

    /* --skew reads which CPU answered each connection, which only means the
       server's CPU over loopback: the kernel takes a packet in on the CPU that
       sent it, unless Receive Packet Steering moves it */
    if (skew_on) {
        char mask[128];
        if (tls) {
            fprintf(stderr, "Error: %s takes http:// only\n", skew_flag);
            return 1;
        }
        if (!is_local_address(&addr)) {
            fprintf(stderr, "Error: %s needs the server on this host, reached over "
                            "loopback; %s is not one of its addresses\n", skew_flag, host);
            return 1;
        }
        if (lo_rps_on(mask, sizeof(mask))) {
            fprintf(stderr, "Error: %s can't tell which CPU answers: Receive Packet "
                            "Steering is on for lo (rps_cpus %s)\n", skew_flag, mask);
            return 1;
        }
    }

    /* --addr-span: consecutive IPv4 addresses from the target's. One source
       address holds at most ~64K connections to one destination address and
       port; every 127.x.y.z is local, so a server listening on 0.0.0.0 takes
       a larger fleet spread over 127.0.0.1, .2, ... */
    const uint32_t base_ip = ntohl(addr.sin_addr.s_addr);
    if ((uint64_t)base_ip + (uint64_t)(addr_span - 1) > 0xFFFFFFFFULL) {
        fprintf(stderr, "Error: --addr-span %d runs past 255.255.255.255\n", addr_span);
        return 1;
    }
    struct sockaddr_in *addrs = calloc(addr_span, sizeof(*addrs));
    if (!addrs) { fprintf(stderr, "Error: out of memory\n"); return 1; }
    for (int i = 0; i < addr_span; i++) {
        addrs[i] = addr;
        addrs[i].sin_addr.s_addr = htonl(base_ip + (uint32_t)i);
    }

    /* --rate: each connection sends once per interval, so together they send
       at the rate asked for */
    uint64_t interval_ns = 0;
    if (rate > 0) {
        interval_ns = (uint64_t)((double)num_active * 1e9 / rate);
        if (interval_ns == 0) interval_ns = 1;
    }
    /* ...but with --ramp-up the active connections come and go, so each thread
       has its own share of the rate to send on whichever are open */
    uint64_t slot_ns = 0;
    if (rate > 0 && ramp_up_set) {
        slot_ns = (uint64_t)(num_threads * 1e9 / rate);
        if (slot_ns == 0) slot_ns = 1;
    }

    timeline_t tl = {
        .total_conns = num_connections, .num_active = num_active, .num_idle = num_idle,
        .floor = floor_conns, .ramp_sec = ramp_up_set ? ramp_up_sec : 0,
    };

    int conns_per_thread = num_connections / num_threads;
    int extra = num_connections % num_threads;

    if (!json_mode) {
        printf("gcannon v%s", GCANNON_VERSION);
        if (ws_mode || tui_mode || cqe_latency || per_tpl_latency) {
            printf(" [");
            int first = 1;
            if (ws_mode)        { printf("WS");             first = 0; }
            if (tui_mode)       { printf("%sTUI",   first ? "" : ", "); first = 0; }
            if (cqe_latency)    { printf("%sCQE",   first ? "" : ", "); first = 0; }
            if (per_tpl_latency){ printf("%sTPL",   first ? "" : ", "); first = 0; }
            printf("]");
        }
        printf("\n");
        printf("  Target:    %s:%d%s\n", host, port, path);
        if (tls)
            printf("  TLS:       1.3 via kernel TLS (certificate not verified)\n");
        printf("  Threads:   %d\n", num_threads);
        printf("  Conns:     %s%d (%.0f/thread)\n", ramp.p99_us || sess_on ? "up to " : "",
               num_connections, (double)num_connections / num_threads);
        printf("  Pipeline:  %d\n", pipeline_depth);
        if (requests_per_conn > 0)
            printf("  Req/conn:  %d\n", requests_per_conn);
        else if (!sess_on)
            printf("  Req/conn:  unlimited (keep-alive)\n");
        if (num_templates > 1)
            printf("  Templates: %d\n", num_templates);
        printf("  Expected:  %d\n", expected_status);
        printf("  Duration:  %ds%s\n", duration_sec, ramp.p99_us || sess_on ? " per step"
                                                  : skew_on ? " each, even then skewed" : "");
        if (addr_span > 1) {
            char first[INET_ADDRSTRLEN], last[INET_ADDRSTRLEN];
            inet_ntop(AF_INET, &addrs[0].sin_addr, first, sizeof(first));
            inet_ntop(AF_INET, &addrs[addr_span - 1].sin_addr, last, sizeof(last));
            printf("  Addresses: %s - %s (%d)\n", first, last, addr_span);
        }
        if (slot_ns)
            printf("  Rate:      %.0f req/s, over whichever active connections are open\n",
                   rate);
        else if (rate > 0)
            printf("  Rate:      %.0f req/s, one request per connection every %.3fs%s\n",
                   rate, interval_ns / 1e9,
                   no_catch_up ? ", missed ones skipped" : "");
        if (timeline_on)
            timeline_print_plan(&tl);
        if (ramp.p99_us)
            ramp_print_plan(ramp.start, ramp.factor, ramp.increment, ramp.p99_us);
        if (skew_on)
            skew_print_plan(skew_pct, skew_keep, skew_active, skew_cost, skew_settle_sec,
                            skew_cpus);
        if (sess_on)
            sess_print_plan(&sess_plan, sess_requests, sess_think, sess_mix);
        printf("\n");
    }

    signal(SIGINT, sigint_handler);
    signal(SIGPIPE, SIG_IGN);

    /* --ramp-up, --idle and --session-rate open connections inside the
       measured window, and the kernel grows the file table as they do: with
       several threads sharing it, that waits out an RCU grace period, 5-15 ms
       at each power of two, inside a worker. Grow it once now, while there is
       one thread. */
    if (timeline_on || sess_on)
        reserve_files(num_connections + num_threads * 4 + 64);

    /* Spawn worker threads */
    thread_ctx_t *ctxs = calloc(num_threads, sizeof(thread_ctx_t));
    pthread_t *threads = calloc(num_threads, sizeof(pthread_t));
    if (!ctxs || !threads) {
        fprintf(stderr, "Error: out of memory\n");
        return 1;
    }

    /* --rate: the shared clock every connection's schedule is laid on */
    struct timespec epoch_ts;
    clock_gettime(CLOCK_MONOTONIC, &epoch_ts);
    const uint64_t epoch_ns = (uint64_t)epoch_ts.tv_sec * 1000000000ULL
                            + (uint64_t)epoch_ts.tv_nsec;

    int conn_offset = 0, active_offset = 0;
    for (int i = 0; i < num_threads; i++) {
        ctxs[i].worker.id        = i;
        ctxs[i].worker.conn_offset = conn_offset;
        ctxs[i].templates        = templates;
        ctxs[i].num_templates    = num_templates;
        ctxs[i].pipeline_depth   = pipeline_depth;
        ctxs[i].num_conns        = conns_per_thread + (i < extra ? 1 : 0);
        ctxs[i].requests_per_conn = requests_per_conn;
        ctxs[i].expected_status   = expected_status;
        ctxs[i].ws_mode           = ws_mode;
        ctxs[i].recv_buf_size    = recv_buf_size;
        ctxs[i].cqe_latency      = cqe_latency;
        ctxs[i].per_tpl_latency  = per_tpl_latency;
        ctxs[i].tls              = tls;
        ctxs[i].tls_sni          = tls_sni;
        ctxs[i].ws_host           = host;
        ctxs[i].ws_port           = port;
        ctxs[i].ws_path           = path;
        ctxs[i].ws_payload        = (const uint8_t *)ws_message;
        ctxs[i].ws_payload_len    = strlen(ws_message);
        ctxs[i].addrs             = addrs;
        ctxs[i].num_addrs         = addr_span;
        ctxs[i].interval_ns       = interval_ns;
        ctxs[i].epoch_ns          = epoch_ns;
        ctxs[i].total_conns       = num_connections;
        ctxs[i].connect_limit     = connect_limit;
        const int active = ramp_share(num_active, num_threads, i);
        ctxs[i].ramp_p99_us       = ramp.p99_us;
        ctxs[i].num_active        = active;
        ctxs[i].active_offset     = active_offset;
        ctxs[i].total_active      = num_active;
        ctxs[i].ramp_floor        = ramp_up_set ? ramp_share(floor_conns, num_threads, i)
                                                : active;
        ctxs[i].ramp_up_ns        = (uint64_t)ramp_up_sec * 1000000000ULL * ramp_up_set;
        ctxs[i].ramp_frac         = (i + 0.5) / num_threads;
        ctxs[i].slot_ns           = slot_ns;
        ctxs[i].slot_base_ns      = epoch_ns + (uint64_t)(slot_ns * (i / (double)num_threads));
        ctxs[i].spread_slots      = ramp.p99_us && interval_ns > 0;
        ctxs[i].skew_looks        = skew_on ? SKEW_LOOKS : 0;
        ctxs[i].cost_heavy        = skew_cost ? skew_active : 0;
        ctxs[i].cost_total        = skew_cost ? num_connections : 0;
        ctxs[i].seed              = seed;
        ctxs[i].seed_set          = seed_set;
        ctxs[i].no_catch_up       = no_catch_up;
        ctxs[i].sess_plan         = sess_on ? &sess_plan : NULL;
        ctxs[i].conn_target       = ramp.p99_us ? ramp_share(ramp.start, num_threads, i)
                                                : ctxs[i].ramp_floor;
        active_offset += active;
        conn_offset += ctxs[i].num_conns;
        pthread_create(&threads[i], NULL, worker_thread, &ctxs[i]);
    }

    /* What the results describe: the window, or with --ramp-p99 one step's
       window, and how many connections it had */
    worker_stats_t total = {0};
    if (per_tpl_latency && num_templates > 1) {
        total.tpl_latency = calloc(num_templates, sizeof(latency_hist_t));
        total.num_tpl_latency = num_templates;
    }
    double elapsed = 0;
    int report_conns = num_connections;
    double report_rate = rate;   /* what the reported window was offered */
    uint64_t *rps_history = NULL;
    ramp_result_t ramp_res = {0};
    skew_result_t skew = { .share_pct = skew_pct, .keep = skew_keep, .active = skew_active,
                           .settle_sec = skew_settle_sec, .server_cpus = skew_cpus,
                           .cost = skew_cost };
    sess_result_t sess_res = {0};

    if (sess_on) {
        /* The windows' stats land in total or alt, in turns; the step table
           goes to stdout, or to stderr beside --json's */
        worker_stats_t *alt = stats_new(num_templates);
        sess_stats_t *ss[3];
        for (int i = 0; i < 3; i++)
            if (!(ss[i] = calloc(1, sizeof(sess_stats_t)))) {
                fprintf(stderr, "Error: out of memory\n");
                return 1;
            }
        sess_run_t run = {
            .ctxs = ctxs, .num_threads = num_threads, .num_templates = num_templates,
            .plan = &sess_plan, .out = json_mode ? stderr : stdout,
            .piece = { stats_new(num_templates), ss[0] },
            .row   = { stats_new(num_templates), ss[1] },
            .win   = { &total, ss[2] },
            .a = &total, .b = alt, .res = &sess_res,
        };
        const worker_stats_t *shown = run_sessions(&run);
        if (shown && shown != &total)
            stats_copy(&total, shown);
        stats_free(alt);
        stats_free(run.piece.s);
        stats_free(run.row.s);
        for (int i = 0; i < 3; i++)
            free(ss[i]);

        g_running = 0;
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
            worker_destroy(&ctxs[i].worker);
        }
        if (!shown) {
            fprintf(stderr, "Interrupted before the first window was measured; "
                            "nothing to report\n");
            free(sess_res.rows);
            free(sess_rate_list);
            free(sess_req);
            free(sess_th);
            free(sess_mix_w);
            free(sess_mix_cum);
            free(total.tpl_latency);
            for (int i = 0; i < num_templates; i++)
                free_template(&templates[i]);
            free(templates);
            free(ctxs);
            free(threads);
            free(addrs);
            return 130;
        }
        /* The results are the last window that passed, or else the last one */
        elapsed = sess_res.steps[sess_res.best >= 0 ? sess_res.best
                                                    : sess_res.num_steps - 1].elapsed_sec;
        goto report;
    }

    if (ramp.p99_us) {
        /* Each window's merged stats land in total or alt, in turns */
        worker_stats_t *alt = calloc(1, sizeof(*alt));
        if (alt && total.tpl_latency) {
            alt->tpl_latency = calloc(num_templates, sizeof(latency_hist_t));
            alt->num_tpl_latency = num_templates;
        }
        if (!alt || (total.tpl_latency && !alt->tpl_latency)) {
            fprintf(stderr, "Error: out of memory\n");
            return 1;
        }
        /* The step table goes to stdout, or to stderr beside --json's */
        const worker_stats_t *shown = run_ramp(ctxs, num_threads, &ramp,
                                               json_mode ? stderr : stdout,
                                               &total, alt, &ramp_res);
        if (shown && shown != &total)
            stats_copy(&total, shown);
        free(alt->tpl_latency);
        free(alt);

        g_running = 0;
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
            worker_destroy(&ctxs[i].worker);
        }
        if (!shown) {
            fprintf(stderr, "Interrupted before the first step was measured; "
                            "nothing to report\n");
            free(total.tpl_latency);
            for (int i = 0; i < num_templates; i++)
                free_template(&templates[i]);
            free(templates);
            free(ctxs);
            free(threads);
            return 130;
        }
        /* The results are the last step that passed, or else the last one */
        const ramp_step_t *st = &ramp_res.steps[ramp_res.best >= 0 ? ramp_res.best
                                                                     : ramp_res.num_steps - 1];
        elapsed = st->elapsed_sec;
        report_conns = st->connections;
        /* With --rate every connection keeps its pace, so a step of n
           connections was offered n/c of the rate */
        report_rate = rate * st->connections / num_connections;
        goto report;
    }

    /* Warmup: until every connection is set up (wait_settled) */
    {
        const int settled = wait_settled(ctxs, num_threads, floor_conns, warmup_max_sec);
        if (settled < floor_conns && g_running)
            fprintf(stderr, "Warning: %d of %d connections still not set up after "
                            "%ds of warmup; measuring anyway\n",
                    floor_conns - settled, floor_conns, warmup_max_sec);
    }

    /* --settle: keep the load running this much longer once every connection
     * is up, and only then open the window. A fleet of millions takes a
     * server a while to absorb - accepts still queued, a first garbage
     * collection after allocating for all of them - and without a settle the
     * window opens on that backlog and describes the tail of the connect
     * phase rather than the steady state. Ctrl-C ends it like the warmup. */
    if (settle_sec > 0 && g_running) {
        if (rate > 0)
            fprintf(stderr, "gcannon: all connections up, settling for %ds\n", settle_sec);
        sleep_running(settle_sec * 1000L);
    }

    /* --skew: the even window, then the readings and the quiet connections;
       the window below is the skewed one */
    if (skew_on && g_running &&
        run_skew(ctxs, num_threads, duration_sec, skew_cpus ? skew_mask : NULL, &skew) < 0 &&
        g_running) {
        g_running = 0;
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
            worker_destroy(&ctxs[i].worker);
        }
        free(total.tpl_latency);
        for (int i = 0; i < num_templates; i++)
            free_template(&templates[i]);
        free(templates);
        free(ctxs);
        free(threads);
        free(addrs);
        return 1;
    }

    /* Reset counters after warmup. Each worker zeroes its own stats from its
     * own thread; memset-ing them here would race with the workers still
     * incrementing those same counters (a data race / undefined behavior).
     * The clock starts once every worker has. */
    ctl_all(ctxs, num_threads, CTL_RESET | (timeline_on ? CTL_RAMP : 0));

    if (!g_running) {
        /* Ctrl-C before the clock started. Nothing was measured, so there is
         * no result to print (elapsed would be ~0 and the rate absurd) and
         * none to add to the run history. */
        for (int i = 0; i < num_threads; i++) {
            pthread_join(threads[i], NULL);
            worker_destroy(&ctxs[i].worker);
        }
        fprintf(stderr, "Interrupted during warmup; nothing was measured\n");
        free(total.tpl_latency);
        for (int i = 0; i < num_templates; i++)
            free_template(&templates[i]);
        free(templates);
        free(ctxs);
        free(threads);
        return 130;   /* 128 + SIGINT, as a shell reports an interrupted command */
    }

    /* --rate: a line a wrapper can wait on to sample anything else (a
       server's CPU, say) over exactly the measured window; --skew marks its
       second window the way it marks its first */
    if (rate > 0)
        fprintf(stderr, "gcannon: warmup done, measuring for %ds\n", duration_sec);
    if (skew_on)
        fprintf(stderr, "gcannon: skewed window open\n");

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    /* Wait for duration (with optional TUI progress bar) */
    uint64_t prev_responses = 0;
    int ticks = 0;
    if (tui_mode) {
        rps_history = calloc(duration_sec > 0 ? duration_sec : 1, sizeof(uint64_t));
        tui_progress_init(duration_sec);
    }

    timeline_run_t run = {0};
    if (timeline_on) {
        worker_stats_t **buf[] = { &run.cur, &run.ramp, &run.hold };
        for (int i = 0; i < 3; i++) {
            *buf[i] = calloc(1, sizeof(worker_stats_t));
            if (*buf[i] && total.tpl_latency) {
                (*buf[i])->tpl_latency = calloc(num_templates, sizeof(latency_hist_t));
                (*buf[i])->num_tpl_latency = num_templates;
            }
            if (!*buf[i] || (total.tpl_latency && !(*buf[i])->tpl_latency)) {
                fprintf(stderr, "Error: out of memory\n");
                return 1;
            }
        }
        run_timeline(ctxs, num_threads, duration_sec, json_mode ? stderr : stdout,
                     &tl, &run, &total, &start_time);
    }

    while (g_running && !timeline_on && ticks < duration_sec) {
        nanosleep(&(struct timespec){ .tv_sec = 1, .tv_nsec = 0 }, NULL);
        ticks++;

        if (tui_mode) {
            uint64_t snap_resp = 0, snap_bytes = 0;
            for (int i = 0; i < num_threads; i++) {
                snap_resp  += ctxs[i].worker.stats.responses;
                snap_bytes += ctxs[i].worker.stats.bytes_read;
            }
            rps_history[ticks - 1] = snap_resp - prev_responses;
            tui_progress_update(ticks, duration_sec,
                                snap_resp, snap_bytes, prev_responses,
                                rps_history, ticks);
            prev_responses = snap_resp;
        }
    }
    /* --rate: the window is over but every connection is still open; what a
       wrapper samples now excludes the teardown (a million closes) below */
    if (rate > 0)
        fprintf(stderr, "gcannon: measurement done\n");
    if (skew_on && g_running)
        fprintf(stderr, "gcannon: skewed window closed\n");
    g_running = 0;

    /* Join threads */
    for (int i = 0; i < num_threads; i++)
        pthread_join(threads[i], NULL);

    /* The window ends when the last worker stopped counting, not at the join:
       each worker closes its own connections before it returns, and that
       teardown is no part of the measurement */
    struct timespec end_time = ctxs[0].worker.stopped_at;
    for (int i = 1; i < num_threads; i++) {
        const struct timespec *t = &ctxs[i].worker.stopped_at;
        if (t->tv_sec > end_time.tv_sec ||
            (t->tv_sec == end_time.tv_sec && t->tv_nsec > end_time.tv_nsec))
            end_time = *t;
    }
    if (end_time.tv_sec < start_time.tv_sec ||
        (end_time.tv_sec == start_time.tv_sec && end_time.tv_nsec < start_time.tv_nsec))
        clock_gettime(CLOCK_MONOTONIC, &end_time);
    elapsed = (end_time.tv_sec - start_time.tv_sec)
            + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;

    /* What came after the timeline's last line: nothing after a normal end,
       and the rest of the interval Ctrl-C cut short */
    if (timeline_on) {
        timeline_row_t row = {0};
        stats_clear(run.cur);
        for (int i = 0; i < num_threads; i++) {
            const worker_t *w = &ctxs[i].worker;
            stats_merge(run.cur, &w->stats);
            row.open_active += w->stats.conns_active;
            if (w->idle) {
                row.open_idle += w->idle->c.open_now;
                row.opened    += w->idle->c.opened;
                row.answered  += w->idle->c.answered;
                row.closed    += w->idle->c.closed;
                row.failed    += w->idle->c.failed;
            }
        }
        const double prev = tl.num_rows ? tl.rows[tl.num_rows - 1].t : 0;
        if (elapsed - prev > 0.2) {
            timeline_fill_row(&row, run.cur, elapsed, elapsed - prev);
            timeline_add(&tl, &row);
            timeline_print_row(json_mode ? stderr : stdout, &row, num_idle > 0);
            run.cur->conns_active = 0;
            timeline_account(&run, &tl, run.cur, row.t, row.elapsed);
        }
        phase_fill(&tl.ramp, run.ramp, run.ramp_sec);
        phase_fill(&tl.hold, run.hold, run.hold_sec);
        tl.has_ramp = run.ramp_sec > 0;
        tl.has_hold = run.hold_sec > 0;
        tl.merged = calloc(1, sizeof(*tl.merged));
        if (!tl.merged) { fprintf(stderr, "Error: out of memory\n"); return 1; }
        for (int i = 0; i < num_threads; i++)
            if (ctxs[i].worker.idle)
                idle_stats_merge(tl.merged, ctxs[i].worker.idle);
        const uint64_t accounted = tl.merged->c.opened + tl.merged->c.connect_errors;
        tl.pending = (uint64_t)num_idle > accounted ? (uint64_t)num_idle - accounted : 0;
        for (int i = 0; i < 3; i++) {
            worker_stats_t *b = ((worker_stats_t *[]){ run.cur, run.ramp, run.hold })[i];
            free(b->tpl_latency);
            free(b);
        }
    }

    /* Aggregate stats */
    for (int i = 0; i < num_threads; i++) {
        stats_merge(&total, &ctxs[i].worker.stats);
        skew.quiet_closed += ctxs[i].worker.quiet_closed;
        skew.busy_closed  += ctxs[i].worker.busy_closed;
        worker_destroy(&ctxs[i].worker);
    }
    if (skew_on && skew.even_rps > 0 && elapsed > 0)
        skew.ratio = total.responses / elapsed / skew.even_rps;
    /* --skew-cost: nothing went quiet, so any connection the server closed was
       a busy one; and each request's share of what the window offered it */
    if (skew_on && skew.cost) {
        skew.busy_closed += skew.quiet_closed;
        skew.quiet_closed = 0;
        const double each = elapsed * 1e9 / (double)interval_ns;
        skew_tpl_fill(&skew.skewed_tpl[0], &total, 0, (skew.conns - skew.conns_switched) * each);
        skew_tpl_fill(&skew.skewed_tpl[1], &total, 1, skew.conns_switched * each);
    }

report:
    /* Save run history */
    history_file_t *history = calloc(1, sizeof(history_file_t));
    run_record_t current_record = {0};
    if (history) history_load(history);

    int num_prev = history ? history->count : 0;
    run_record_t *prev_runs = NULL;
    if (num_prev > 0) {
        prev_runs = malloc(num_prev * sizeof(run_record_t));
        memcpy(prev_runs, history->runs, num_prev * sizeof(run_record_t));
    }

    history_build_record(&current_record, &total, elapsed,
                         host, port, path,
                         report_conns, num_threads,
                         pipeline_depth, duration_sec);
    if (history) history_save(history, &current_record);

    if (json_mode) {
        char target[512];
        if (port == 80)
            snprintf(target, sizeof(target), "%s%s", host, path);
        else
            snprintf(target, sizeof(target), "%s:%d%s", host, port, path);
        stats_print_json(&total, elapsed, num_templates, ws_mode,
                         target, report_conns, num_threads,
                         pipeline_depth, duration_sec, report_rate, no_catch_up,
                         ramp.p99_us ? &ramp_res : NULL,
                         timeline_on ? &tl : NULL,
                         skew_on ? &skew : NULL,
                         sess_on ? &sess_res : NULL);
    } else if (tui_mode) {
        tui_print_results(&total, elapsed, num_templates, expected_status,
                          hist_buckets, prev_runs, num_prev, &current_record,
                          ws_mode);
        if (rate > 0) stats_print_rate(&total, elapsed, rate, num_connections, no_catch_up);
    } else {
        stats_print(&total, elapsed, num_templates, ws_mode);
        if (rate > 0) stats_print_rate(&total, elapsed, report_rate,
                                       ramp.p99_us ? report_conns : num_active, no_catch_up);
        if (ramp.p99_us) ramp_print_result(&ramp_res);
        if (timeline_on) timeline_print_result(&tl);
        if (skew_on) skew_print_result(&skew);
        if (sess_on) sess_print_result(&sess_res);
    }

    /* Check for unexpected status codes (exit code) */
    const uint64_t unexpected = unexpected_responses(&total, expected_status);
    int exit_code = 0;
    if (unexpected > 0 && total.responses > 0) {
        if (!tui_mode && !json_mode)
            printf("\n  WARNING: %lu/%lu responses (%.1f%%) had unexpected status (expected %dxx)\n",
                   unexpected, total.responses,
                   100.0 * unexpected / total.responses, expected_status / 100);
        exit_code = 1;
    }
    /* --ramp-p99: no step kept p99 within the threshold; --session-rate: no
       step passed */
    if ((ramp.p99_us && ramp_res.best < 0) || (sess_on && sess_res.best < 0))
        exit_code = 1;

    free(ramp_res.steps);
    free(sess_res.steps);
    free(sess_res.rows);
    free(sess_rate_list);
    free(sess_req);
    free(sess_th);
    free(sess_mix_w);
    free(sess_mix_cum);
    free(tl.rows);
    free(tl.merged);
    free(total.tpl_latency);
    free(history);
    free(prev_runs);
    for (int i = 0; i < num_templates; i++)
        free_template(&templates[i]);
    free(templates);
    free(ctxs);
    free(threads);
    free(rps_history);
    free(addrs);
    return exit_code;
}
