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
    worker_init(&ctx->worker, &ctx->cfg);
    if (ctx->cfg.plan)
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

    /* Each thread's share of the connections, -c split as evenly as it goes */
    int conn_offset = 0, active_offset = 0;
    for (int i = 0; i < num_threads; i++) {
        const int conns = thread_share(o->num_connections, num_threads, i);
        const int active = thread_share(o->num_active, num_threads, i);
        const int ramp_floor = o->ramp_up_set ? thread_share(o->floor_conns, num_threads, i)
                                              : active;
        thread_ctx_t *ctx = &r->ctxs[i];
        ctx->cfg = (worker_cfg_t){
            .id = i, .addrs = o->addrs, .num_addrs = o->addr_span,
            .templates = templates, .num_templates = num_templates,
            .pipeline_depth = o->pipeline_depth,
            .num_conns = conns, .conn_offset = conn_offset,
            .requests_per_conn = o->requests_per_conn, .expected_status = o->expected_status,
            .ws_mode = o->ws_mode, .ws_host = o->host, .ws_port = o->port, .ws_path = o->path,
            .ws_payload = (const uint8_t *)o->ws_message,
            .ws_payload_len = (int)strlen(o->ws_message),
            .recv_buf_size = o->recv_buf_size,
            .cqe_latency = o->cqe_latency, .per_tpl_latency = o->per_tpl_latency,
            .tls = o->tls, .tls_sni = o->tls_sni,
            .interval_ns = o->interval_ns, .epoch_ns = r->epoch_ns,
            .total_conns = o->num_connections, .connect_limit = o->connect_limit,
            .conn_target = o->ramp.p99_us ? thread_share(o->ramp.start, num_threads, i)
                                          : ramp_floor,
            .ramp_p99_us = o->ramp.p99_us,
            .num_active = active, .active_offset = active_offset,
            .total_active = o->num_active, .ramp_floor = ramp_floor,
            .ramp_up_ns = (uint64_t)o->ramp_up_sec * 1000000000ULL * o->ramp_up_set,
            .ramp_frac = (i + 0.5) / num_threads,
            .slot_ns = o->slot_ns,
            .slot_base_ns = r->epoch_ns + (uint64_t)(o->slot_ns * (i / (double)num_threads)),
            .spread_slots = o->ramp.p99_us && o->interval_ns > 0,
            .skew_looks = o->skew_on ? SKEW_LOOKS : 0,
            .cost_heavy = o->skew_cost ? o->skew_active : 0,
            .cost_total = o->skew_cost ? o->num_connections : 0,
            .seed = o->seed, .seed_set = o->seed_set, .no_catch_up = o->no_catch_up,
            .plan = o->sess_on ? &o->sess_plan : NULL, .running = &g_running,
        };
        conn_offset += conns;
        active_offset += active;
        pthread_create(&ctx->thread, NULL, worker_thread, ctx);
    }

    if (o->per_tpl_latency && num_templates > 1) {
        r->total.tpl_latency = xcalloc(num_templates, sizeof(latency_hist_t));
        r->total.num_tpl_latency = num_templates;
    }
}

void run_join(run_t *r)
{
    g_running = 0;
    for (int i = 0; i < r->o->num_threads; i++)
        pthread_join(r->ctxs[i].thread, NULL);
}

/* --ramp-p99 and --session-rate: windows step by step, and the results are
   one of them. -1 to report them, or else the exit code. */
int run_steps(run_t *r)
{
    /* Each window's merged stats land in total or alt, in turns */
    worker_stats_t *alt = stats_new(r->total.num_tpl_latency);
    const worker_stats_t *shown = r->o->sess_on ? run_sessions(r, alt) : run_ramp(r, alt);
    if (shown && shown != &r->total)
        stats_copy(&r->total, shown);
    stats_free(alt);
    run_join(r);
    if (!shown) {
        fprintf(stderr, "Interrupted before the first window was measured; "
                        "nothing to report\n");
        return 130;
    }
    return -1;
}

/* The plain run, --skew and the --idle and --ramp-up timeline: a warmup, then
   one window of -d. -1 to report it, or else the exit code. */
int run_window(run_t *r)
{
    const options_t *o = r->o;
    thread_ctx_t *ctxs = r->ctxs;
    const int num_threads = o->num_threads;

    /* Warmup: until every connection is set up (wait_settled) */
    const int settled = wait_settled(ctxs, num_threads, o->floor_conns, o->warmup_max_sec);
    if (settled < o->floor_conns && g_running)
        fprintf(stderr, "Warning: %d of %d connections still not set up after "
                        "%ds of warmup; measuring anyway\n",
                o->floor_conns - settled, o->floor_conns, o->warmup_max_sec);

    /* --settle: keep the load running this much longer once every connection
     * is up, and only then open the window. A fleet of millions takes a
     * server a while to absorb - accepts still queued, a first garbage
     * collection after allocating for all of them - and without a settle the
     * window opens on that backlog and describes the tail of the connect
     * phase rather than the steady state. Ctrl-C ends it like the warmup. */
    if (o->settle_sec > 0 && g_running) {
        if (o->rate > 0)
            fprintf(stderr, "gcannon: all connections up, settling for %ds\n", o->settle_sec);
        sleep_running(o->settle_sec * 1000L);
    }

    /* --skew: the even window, then the readings and the quiet connections;
       the window below is the skewed one */
    if (o->skew_on && g_running &&
        run_skew(r) < 0 &&
        g_running) {
        run_join(r);
        return 1;
    }

    /* Reset counters after warmup. Each worker zeroes its own stats from its
     * own thread; memset-ing them here would race with the workers still
     * incrementing those same counters (a data race / undefined behavior).
     * The clock starts once every worker has. */
    ctl_all(ctxs, num_threads, CTL_RESET | (o->timeline_on ? CTL_RAMP : 0));

    if (!g_running) {
        /* Ctrl-C before the clock started. Nothing was measured, so there is
         * no result to print (elapsed would be ~0 and the rate absurd) and
         * none to add to the run history. */
        run_join(r);
        fprintf(stderr, "Interrupted during warmup; nothing was measured\n");
        return 130;   /* 128 + SIGINT, as a shell reports an interrupted command */
    }

    /* --rate: a line a wrapper can wait on to sample anything else (a
       server's CPU, say) over exactly the measured window; --skew marks its
       second window the way it marks its first */
    if (o->rate > 0)
        fprintf(stderr, "gcannon: warmup done, measuring for %ds\n", o->duration_sec);
    if (o->skew_on)
        fprintf(stderr, "gcannon: skewed window open\n");

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    timeline_run_t timeline = {0};
    if (o->timeline_on) {
        run_timeline(r, &timeline, &start_time);
    } else {
        /* Wait for duration (with optional TUI progress bar) */
        uint64_t prev_responses = 0, *rps_history = NULL;
        if (o->tui_mode) {
            rps_history = calloc(o->duration_sec > 0 ? o->duration_sec : 1, sizeof(uint64_t));
            tui_progress_init(o->duration_sec);
        }
        int ticks = 0;
        while (g_running && ticks < o->duration_sec) {
            nanosleep(&(struct timespec){ .tv_sec = 1, .tv_nsec = 0 }, NULL);
            ticks++;

            if (o->tui_mode) {
                uint64_t snap_resp = 0, snap_bytes = 0;
                for (int i = 0; i < num_threads; i++) {
                    snap_resp  += ctxs[i].worker.stats.responses;
                    snap_bytes += ctxs[i].worker.stats.bytes_read;
                }
                rps_history[ticks - 1] = snap_resp - prev_responses;
                tui_progress_update(ticks, o->duration_sec,
                                    snap_resp, snap_bytes, prev_responses,
                                    rps_history, ticks);
                prev_responses = snap_resp;
            }
        }
        free(rps_history);
    }
    /* --rate: the window is over but every connection is still open; what a
       wrapper samples now excludes the teardown (a million closes) below */
    if (o->rate > 0)
        fprintf(stderr, "gcannon: measurement done\n");
    if (o->skew_on && g_running)
        fprintf(stderr, "gcannon: skewed window closed\n");
    run_join(r);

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
    r->elapsed = (end_time.tv_sec - start_time.tv_sec)
               + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;

    if (o->timeline_on)
        timeline_end(r, &timeline);

    for (int i = 0; i < num_threads; i++)
        stats_merge(&r->total, &ctxs[i].worker.stats);
    if (o->skew_on)
        skew_end(r);
    return -1;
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
        prev_runs = xcalloc(num_prev, sizeof(run_record_t));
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
