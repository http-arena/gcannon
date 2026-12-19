#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "options.h"
#include "run.h"
#include "stats.h"
#include "templates.h"
#include "tui.h"
#include "worker.h"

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

/* ── --ramp-p99 ────────────────────────────────────────────────────── */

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
                ctxs[i].worker.conn_target_next = thread_share(n, num_threads, i);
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

/* The rest of the timeline's last interval, which Ctrl-C cut short, once the
   workers have stopped; and its two phases */
static void timeline_end(run_t *r, timeline_run_t *run)
{
    const options_t *o = r->o;
    timeline_t *tl = &r->tl;
    timeline_row_t row = {0};
    stats_clear(run->cur);
    for (int i = 0; i < o->num_threads; i++) {
        const worker_t *w = &r->ctxs[i].worker;
        stats_merge(run->cur, &w->stats);
        row.open_active += w->stats.conns_active;
        if (w->idle) {
            row.open_idle += w->idle->c.open_now;
            row.opened    += w->idle->c.opened;
            row.answered  += w->idle->c.answered;
            row.closed    += w->idle->c.closed;
            row.failed    += w->idle->c.failed;
        }
    }
    const double prev = tl->num_rows ? tl->rows[tl->num_rows - 1].t : 0;
    if (r->elapsed - prev > 0.2) {
        timeline_fill_row(&row, run->cur, r->elapsed, r->elapsed - prev);
        timeline_add(tl, &row);
        timeline_print_row(o->json_mode ? stderr : stdout, &row, o->num_idle > 0);
        run->cur->conns_active = 0;
        timeline_account(run, tl, run->cur, row.t, row.elapsed);
    }
    phase_fill(&tl->ramp, run->ramp, run->ramp_sec);
    phase_fill(&tl->hold, run->hold, run->hold_sec);
    tl->has_ramp = run->ramp_sec > 0;
    tl->has_hold = run->hold_sec > 0;
    tl->merged = calloc(1, sizeof(*tl->merged));
    if (!tl->merged) {
        fprintf(stderr, "Error: out of memory\n");
        exit(1);
    }
    for (int i = 0; i < o->num_threads; i++)
        if (r->ctxs[i].worker.idle)
            idle_stats_merge(tl->merged, r->ctxs[i].worker.idle);
    const uint64_t accounted = tl->merged->c.opened + tl->merged->c.connect_errors;
    tl->pending = (uint64_t)o->num_idle > accounted ? (uint64_t)o->num_idle - accounted : 0;
    stats_free(run->cur);
    stats_free(run->ramp);
    stats_free(run->hold);
}

/* ── --skew ────────────────────────────────────────────────────────── */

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
    worker_stats_t    *a, *b;        /* win.s takes turns between these, so the
                                        window the results describe is kept */
    int                in_window;
    long               row_ms;       /* when the timeline's last row was cut */
    int                step;         /* the step running, 1-based */
    sess_result_t     *res;
} sess_run_t;

/* Every worker copies its figures out and starts them again (CTL_SNAPSHOT |
   CTL_RESET), as --ramp-up's timeline does. The copies, summed, go to the
   timeline's row, and to the window while one is open. -1 when Ctrl-C cut it
   short: a worker that stopped first copied nothing, and its last copy would
   count twice. */
static int sess_cut(sess_run_t *r)
{
    ctl_all(r->ctxs, r->num_threads, CTL_SNAPSHOT | CTL_RESET);
    if (!g_running)
        return -1;
    stats_clear(r->piece.s);
    memset(r->piece.ss, 0, sizeof(*r->piece.ss));
    for (int i = 0; i < r->num_threads; i++) {
        const worker_t *w = &r->ctxs[i].worker;
        stats_merge(r->piece.s, w->snap);
        sess_stats_merge(r->piece.ss, w->sess_snap, 0);
    }
    stats_merge(r->row.s, r->piece.s);
    sess_stats_merge(r->row.ss, r->piece.ss, 1);
    if (r->in_window) {
        stats_merge(r->win.s, r->piece.s);
        sess_stats_merge(r->win.ss, r->piece.ss, 1);
    }
    return 0;
}

/* A line of the timeline, on stderr: what the interval since the last
   brought */
static void sess_row(sess_run_t *r)
{
    if (sess_cut(r) < 0)
        return;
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
}

/* Run until until_ms from the first step's start, cutting a row of the
   timeline at every SESS_ROW_MS on the way. 0, or -1 on Ctrl-C. */
static int sess_wait(sess_run_t *r, const long until_ms)
{
    while (g_running) {
        const long row_at = (long)(r->res->num_rows + 1) * SESS_ROW_MS;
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
    worker_stats_t *cur = r->a, *best = NULL, *last = NULL;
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
            if (sess_cut(r) < 0)   /* the window opens */
                goto out;
            r->win.s = cur;
            stats_clear(cur);
            memset(r->win.ss, 0, sizeof(*r->win.ss));
            r->in_window = 1;
            struct timespec opened;
            clock_gettime(CLOCK_MONOTONIC, &opened);
            fprintf(stderr, "gcannon: step %d window open, %d sessions/s\n", r->step, rate);
            if (sess_wait(r, ms_since(&r->t0) + p->window_sec * 1000L) < 0)
                goto out;   /* a window cut short says nothing */
            if (sess_cut(r) < 0)   /* ...and closes when the last worker has copied out */
                goto out;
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
                res->best = res->num_steps - 1;
                best = cur;
            } else {
                failed = st.verdict;
            }
            /* The next window fills the buffer the results don't need: they
               are the window that passed, or until one has, the last */
            last = cur;
            cur = (best ? best : last) == r->a ? r->b : r->a;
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
    return best ? best : last;
}

/* ── the modes ─────────────────────────────────────────────────────── */

/* --ramp-p99 and --session-rate: windows step by step, and the results are
   one of them. -1 to report them, or else the exit code. */
static int run_steps(run_t *r)
{
    const options_t *o = r->o;
    /* Each window's merged stats land in total or alt, in turns; the step
       table goes to stdout, or to stderr beside --json's */
    worker_stats_t *alt = stats_new(r->total.num_tpl_latency);
    FILE *out = o->json_mode ? stderr : stdout;
    const worker_stats_t *shown;
    if (o->sess_on) {
        sess_stats_t *ss = calloc(3, sizeof(*ss));
        if (!ss) {
            fprintf(stderr, "Error: out of memory\n");
            exit(1);
        }
        sess_run_t run = {
            .ctxs = r->ctxs, .num_threads = o->num_threads, .num_templates = r->num_templates,
            .plan = &o->sess_plan, .out = out,
            .piece = { stats_new(r->total.num_tpl_latency), &ss[0] },
            .row   = { stats_new(r->total.num_tpl_latency), &ss[1] },
            .win   = { &r->total, &ss[2] },
            .a = &r->total, .b = alt, .res = &r->sess,
        };
        shown = run_sessions(&run);
        stats_free(run.piece.s);
        stats_free(run.row.s);
        free(ss);
    } else {
        shown = run_ramp(r->ctxs, o->num_threads, &o->ramp, out, &r->total, alt, &r->ramp);
    }
    if (shown && shown != &r->total)
        stats_copy(&r->total, shown);
    stats_free(alt);
    run_join(r);
    if (!shown) {
        fprintf(stderr, "Interrupted before the first window was measured; "
                        "nothing to report\n");
        return 130;
    }
    if (o->sess_on) {
        /* The results are the window that passed last, or else the last one */
        r->elapsed = r->sess.steps[r->sess.best >= 0 ? r->sess.best
                                                     : r->sess.num_steps - 1].elapsed_sec;
    } else {
        /* The results are the last step that passed, or else the last one */
        const ramp_step_t *st = &r->ramp.steps[r->ramp.best >= 0 ? r->ramp.best
                                                                 : r->ramp.num_steps - 1];
        r->elapsed = st->elapsed_sec;
        r->conns = st->connections;
        /* With --rate every connection keeps its pace, so a step of n
           connections was offered n/c of the rate */
        r->rate = o->rate * st->connections / o->num_connections;
    }
    return -1;
}

/* The plain run, --skew and the --idle and --ramp-up timeline: a warmup, then
   one window of -d. -1 to report it, or else the exit code. */
static int run_window(run_t *r)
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
        run_skew(ctxs, num_threads, o->duration_sec, o->skew_cpus ? o->skew_mask : NULL,
                 &r->skew) < 0 &&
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

    timeline_run_t run = {0};
    if (o->timeline_on) {
        run.cur  = stats_new(r->total.num_tpl_latency);
        run.ramp = stats_new(r->total.num_tpl_latency);
        run.hold = stats_new(r->total.num_tpl_latency);
        run_timeline(ctxs, num_threads, o->duration_sec, o->json_mode ? stderr : stdout,
                     &r->tl, &run, &r->total, &start_time);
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
        timeline_end(r, &run);

    /* Aggregate stats */
    skew_result_t *skew = &r->skew;
    for (int i = 0; i < num_threads; i++) {
        stats_merge(&r->total, &ctxs[i].worker.stats);
        skew->quiet_closed += ctxs[i].worker.quiet_closed;
        skew->busy_closed  += ctxs[i].worker.busy_closed;
    }
    if (o->skew_on && skew->even_rps > 0 && r->elapsed > 0)
        skew->ratio = r->total.responses / r->elapsed / skew->even_rps;
    /* --skew-cost: nothing went quiet, so any connection the server closed was
       a busy one; and each request's share of what the window offered it */
    if (o->skew_on && skew->cost) {
        skew->busy_closed += skew->quiet_closed;
        skew->quiet_closed = 0;
        const double each = r->elapsed * 1e9 / (double)o->interval_ns;
        skew_tpl_fill(&skew->skewed_tpl[0], &r->total, 0,
                      (skew->conns - skew->conns_switched) * each);
        skew_tpl_fill(&skew->skewed_tpl[1], &r->total, 1, skew->conns_switched * each);
    }
    return -1;
}

int main(int argc, char **argv)
{
    static options_t o;   /* large, and alive for the whole run */
    static run_t r;
    request_tpl_t *templates;
    int num_templates;

    int rc = options_parse(&o, argc, argv);
    if (rc >= 0)
        return rc;
    if (options_target(&o) < 0 || templates_build(&o, &templates, &num_templates) < 0 ||
        options_check_run(&o, num_templates) < 0 ||
        run_start(&r, &o, templates, num_templates) < 0)
        return 1;

    rc = o.ramp.p99_us || o.sess_on ? run_steps(&r) : run_window(&r);
    if (rc < 0)
        rc = run_report(&r);
    run_free(&r);
    options_free(&o);
    return rc;
}
