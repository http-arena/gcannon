#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "run.h"
#include "constants.h"
#include "history.h"
#include "report.h"
#include "templates.h"
#include "tui.h"

volatile int g_running = 1;

static void sigint_handler(int sig)
{
    (void)sig;
    g_running = 0;
}

static void *worker_thread(void *arg)
{
    thread_ctx_t *ctx = arg;
    const run_t *r = ctx->run;
    const options_t *o = r->o;
    const int i = ctx->worker.id, num_threads = o->num_threads;
    worker_init(&ctx->worker, i, o->addrs, o->addr_span,
                r->templates, r->num_templates, o->pipeline_depth,
                ctx->num_conns, ctx->worker.conn_offset,
                o->requests_per_conn, o->expected_status,
                o->ws_mode, o->host, o->port, o->path,
                (const uint8_t *)o->ws_message, (int)strlen(o->ws_message),
                o->recv_buf_size,
                o->cqe_latency, o->per_tpl_latency,
                o->tls, o->tls_sni,
                o->interval_ns, r->epoch_ns, o->num_connections,
                o->connect_limit, ctx->conn_target, o->ramp.p99_us,
                ctx->num_active, ctx->active_offset, o->num_active,
                ctx->ramp_floor, (uint64_t)o->ramp_up_sec * 1000000000ULL * o->ramp_up_set,
                (i + 0.5) / num_threads,
                o->slot_ns, r->epoch_ns + (uint64_t)(o->slot_ns * (i / (double)num_threads)),
                o->ramp.p99_us && o->interval_ns > 0,
                o->skew_on ? SKEW_LOOKS : 0,
                o->skew_cost ? o->skew_active : 0, o->skew_cost ? o->num_connections : 0,
                o->seed, o->seed_set, o->no_catch_up,
                o->sess_on ? &o->sess_plan : NULL, &g_running);
    if (o->sess_on)
        session_loop(&ctx->worker);
    else
        worker_loop(&ctx->worker);
    worker_close_all(&ctx->worker);
    return NULL;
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

static void print_banner(const run_t *r)
{
    const options_t *o = r->o;
    printf("gcannon v%s", GCANNON_VERSION);
    if (o->ws_mode || o->tui_mode || o->cqe_latency || o->per_tpl_latency) {
        printf(" [");
        int first = 1;
        if (o->ws_mode)        { printf("WS");             first = 0; }
        if (o->tui_mode)       { printf("%sTUI",   first ? "" : ", "); first = 0; }
        if (o->cqe_latency)    { printf("%sCQE",   first ? "" : ", "); first = 0; }
        if (o->per_tpl_latency){ printf("%sTPL",   first ? "" : ", "); first = 0; }
        printf("]");
    }
    printf("\n");
    printf("  Target:    %s:%d%s\n", o->host, o->port, o->path);
    if (o->tls)
        printf("  TLS:       1.3 via kernel TLS (certificate not verified)\n");
    printf("  Threads:   %d\n", o->num_threads);
    printf("  Conns:     %s%d (%.0f/thread)\n", o->ramp.p99_us || o->sess_on ? "up to " : "",
           o->num_connections, (double)o->num_connections / o->num_threads);
    printf("  Pipeline:  %d\n", o->pipeline_depth);
    if (o->requests_per_conn > 0)
        printf("  Req/conn:  %d\n", o->requests_per_conn);
    else if (!o->sess_on)
        printf("  Req/conn:  unlimited (keep-alive)\n");
    if (r->num_templates > 1)
        printf("  Templates: %d\n", r->num_templates);
    printf("  Expected:  %d\n", o->expected_status);
    if (!o->sess_on)   /* the Sessions line has the windows */
        printf("  Duration:  %ds%s\n", o->duration_sec, o->ramp.p99_us ? " per step"
                                                  : o->skew_on ? " each, even then skewed" : "");
    if (o->addr_span > 1) {
        char first[INET_ADDRSTRLEN], last[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &o->addrs[0].sin_addr, first, sizeof(first));
        inet_ntop(AF_INET, &o->addrs[o->addr_span - 1].sin_addr, last, sizeof(last));
        printf("  Addresses: %s - %s (%d)\n", first, last, o->addr_span);
    }
    if (o->slot_ns)
        printf("  Rate:      %.0f req/s, over whichever active connections are open\n",
               o->rate);
    else if (o->rate > 0)
        printf("  Rate:      %.0f req/s, one request per connection every %.3fs%s\n",
               o->rate, o->interval_ns / 1e9,
               o->no_catch_up ? ", missed ones skipped" : "");
    if (o->timeline_on)
        timeline_print_plan(&r->tl);
    if (o->ramp.p99_us)
        ramp_print_plan(o->ramp.start, o->ramp.factor, o->ramp.increment, o->ramp.p99_us);
    if (o->skew_on)
        skew_print_plan(o->skew_pct, o->skew_keep, o->skew_active, o->skew_cost,
                        o->skew_settle_sec, o->skew_cpus);
    if (o->sess_on)
        sess_print_plan(&o->sess_plan, o->sess_requests, o->sess_think, o->sess_mix);
    printf("\n");
}

void run_start(run_t *r, const options_t *o, request_tpl_t *templates, const int num_templates)
{
    memset(r, 0, sizeof(*r));
    r->o             = o;
    r->templates     = templates;
    r->num_templates = num_templates;
    r->conns         = o->num_connections;
    r->rate          = o->rate;
    r->tl = (timeline_t){
        .total_conns = o->num_connections, .num_active = o->num_active,
        .num_idle = o->num_idle, .floor = o->floor_conns,
        .ramp_sec = o->ramp_up_set ? o->ramp_up_sec : 0,
    };
    r->skew = (skew_result_t){
        .share_pct = o->skew_pct, .keep = o->skew_keep, .active = o->skew_active,
        .settle_sec = o->skew_settle_sec, .server_cpus = o->skew_cpus, .cost = o->skew_cost,
    };
    if (!o->json_mode)
        print_banner(r);

    signal(SIGINT, sigint_handler);
    signal(SIGPIPE, SIG_IGN);

    /* --ramp-up, --idle and --session-rate open connections inside the
       measured window, and the kernel grows the file table as they do: with
       several threads sharing it, that waits out an RCU grace period, 5-15 ms
       at each power of two, inside a worker. Grow it once now, while there is
       one thread. */
    if (o->timeline_on || o->sess_on)
        reserve_files(o->num_connections + o->num_threads * 4 + 64);

    const int num_threads = o->num_threads;
    r->ctxs = xcalloc(num_threads, sizeof(thread_ctx_t));

    struct timespec epoch_ts;
    clock_gettime(CLOCK_MONOTONIC, &epoch_ts);
    r->epoch_ns = (uint64_t)epoch_ts.tv_sec * 1000000000ULL + (uint64_t)epoch_ts.tv_nsec;

    int conn_offset = 0, active_offset = 0;
    for (int i = 0; i < num_threads; i++) {
        thread_ctx_t *ctx = &r->ctxs[i];
        ctx->run                = r;
        ctx->worker.id          = i;
        ctx->worker.conn_offset = conn_offset;
        ctx->num_conns          = thread_share(o->num_connections, num_threads, i);
        ctx->num_active         = thread_share(o->num_active, num_threads, i);
        ctx->active_offset      = active_offset;
        ctx->ramp_floor         = o->ramp_up_set ? thread_share(o->floor_conns, num_threads, i)
                                                 : ctx->num_active;
        ctx->conn_target        = o->ramp.p99_us ? thread_share(o->ramp.start, num_threads, i)
                                                 : ctx->ramp_floor;
        active_offset += ctx->num_active;
        conn_offset += ctx->num_conns;
        pthread_create(&ctx->thread, NULL, worker_thread, ctx);
    }

    if (o->per_tpl_latency && num_templates > 1) {
        r->total.tpl_latency = calloc(num_templates, sizeof(latency_hist_t));
        r->total.num_tpl_latency = num_templates;
    }
}

void run_join(run_t *r)
{
    g_running = 0;
    for (int i = 0; i < r->o->num_threads; i++)
        pthread_join(r->ctxs[i].thread, NULL);
}

int run_report(run_t *r)
{
    const options_t *o = r->o;
    history_file_t *history = calloc(1, sizeof(history_file_t));
    run_record_t current_record = {0};
    if (history) history_load(history);

    int num_prev = history ? history->count : 0;
    run_record_t *prev_runs = NULL;
    if (num_prev > 0) {
        prev_runs = malloc(num_prev * sizeof(run_record_t));
        memcpy(prev_runs, history->runs, num_prev * sizeof(run_record_t));
    }

    history_build_record(&current_record, &r->total, r->elapsed,
                         o->host, o->port, o->path,
                         r->conns, o->num_threads,
                         o->pipeline_depth, o->duration_sec);
    if (history) history_save(history, &current_record);

    if (o->json_mode) {
        char target[sizeof(o->host) + 16 + sizeof(o->path)];
        if (o->port == 80)
            snprintf(target, sizeof(target), "%s%s", o->host, o->path);
        else
            snprintf(target, sizeof(target), "%s:%d%s", o->host, o->port, o->path);
        target[511] = '\0';   /* the most it has ever been */
        stats_print_json(&r->total, r->elapsed, r->num_templates, o->ws_mode,
                         target, r->conns, o->num_threads,
                         o->pipeline_depth, o->duration_sec, r->rate, o->no_catch_up,
                         o->ramp.p99_us ? &r->ramp : NULL,
                         o->timeline_on ? &r->tl : NULL,
                         o->skew_on ? &r->skew : NULL,
                         o->sess_on ? &r->sess : NULL);
    } else if (o->tui_mode) {
        tui_print_results(&r->total, r->elapsed, r->num_templates, o->expected_status,
                          o->hist_buckets, prev_runs, num_prev, &current_record,
                          o->ws_mode);
        if (o->rate > 0) stats_print_rate(&r->total, r->elapsed, o->rate, o->num_connections,
                                          o->no_catch_up);
    } else {
        stats_print(&r->total, r->elapsed, r->num_templates, o->ws_mode);
        if (o->rate > 0) stats_print_rate(&r->total, r->elapsed, r->rate,
                                          o->ramp.p99_us ? r->conns : o->num_active,
                                          o->no_catch_up);
        if (o->ramp.p99_us) ramp_print_result(&r->ramp);
        if (o->timeline_on) timeline_print_result(&r->tl);
        if (o->skew_on) skew_print_result(&r->skew);
        if (o->sess_on) sess_print_result(&r->sess);
    }
    free(history);
    free(prev_runs);

    /* Check for unexpected status codes (exit code) */
    const uint64_t unexpected = unexpected_responses(&r->total, o->expected_status);
    int exit_code = 0;
    if (unexpected > 0 && r->total.responses > 0) {
        if (!o->tui_mode && !o->json_mode)
            printf("\n  WARNING: %lu/%lu responses (%.1f%%) had unexpected status (expected %dxx)\n",
                   unexpected, r->total.responses,
                   100.0 * unexpected / r->total.responses, o->expected_status / 100);
        exit_code = 1;
    }
    /* --ramp-p99: no step kept p99 within the threshold; --session-rate: no
       step passed */
    if ((o->ramp.p99_us && r->ramp.best < 0) || (o->sess_on && r->sess.best < 0))
        exit_code = 1;
    return exit_code;
}

void run_free(run_t *r)
{
    for (int i = 0; i < r->o->num_threads; i++)
        worker_destroy(&r->ctxs[i].worker);
    free(r->ctxs);
    templates_free(r->templates, r->num_templates);
    free(r->total.tpl_latency);
    free(r->ramp.steps);
    free(r->tl.rows);
    free(r->tl.merged);
    free(r->sess.steps);
    free(r->sess.rows);
}

/* A worker that saw Ctrl-C has left its loop without doing what it was
   asked, so stop waiting once g_running drops; otherwise this waits forever. */
void ctl_all(thread_ctx_t *ctxs, const int num_threads, const int bits)
{
    for (int i = 0; i < num_threads; i++)
        atomic_fetch_or_explicit(&ctxs[i].worker.ctl, bits, memory_order_release);
    for (int i = 0; i < num_threads; i++)
        while ((atomic_load_explicit(&ctxs[i].worker.ctl, memory_order_acquire) & bits) &&
               g_running)
            nanosleep(&(struct timespec){ .tv_sec = 0, .tv_nsec = 100000 }, NULL); /* 100us */
}

long ms_since(const struct timespec *t0)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - t0->tv_sec) * 1000L + (now.tv_nsec - t0->tv_nsec) / 1000000L;
}

double snap_elapsed(const thread_ctx_t *ctxs, const int num_threads,
                    const struct timespec *opened)
{
    struct timespec closed = *opened;
    for (int i = 0; i < num_threads; i++) {
        const struct timespec *at = &ctxs[i].worker.snap_at;
        if (at->tv_sec > closed.tv_sec ||
            (at->tv_sec == closed.tv_sec && at->tv_nsec > closed.tv_nsec))
            closed = *at;
    }
    return (closed.tv_sec - opened->tv_sec) + (closed.tv_nsec - opened->tv_nsec) / 1e9;
}

/* Wait for the first `target` connections to settle (become ready, or fail
 * once and retry): at least WARMUP_MIN_MS, then until they all have, for at
 * most warmup_max_sec in all. Returns how many had. Slow setup, a WebSocket
 * upgrade the server answers late, then stays out of the measured window,
 * where those connections would sit idle and drag the rate down; and the cap
 * keeps a server that never answers from stalling the run. */
int wait_settled(thread_ctx_t *ctxs, const int num_threads, const int target,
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

void sleep_running(const long ms)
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

int thread_share(const int n, const int num_threads, const int i)
{
    return n / num_threads + (i < n % num_threads ? 1 : 0);
}

void *xcalloc(const size_t n, const size_t size)
{
    void *p = calloc(n, size);
    if (!p && n && size) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    return p;
}

void *xrealloc(void *p, const size_t size)
{
    void *q = realloc(p, size);
    if (!q && size) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    return q;
}

/* In WebSocket mode every frame counts as a 2xx. */
uint64_t unexpected_responses(const worker_stats_t *s, const int expected_status)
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
