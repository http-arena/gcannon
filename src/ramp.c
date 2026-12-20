#include "ramp.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "report.h"
#include "run.h"

typedef struct ramp_step {
    int            connections;   /* the step's connection count */
    int            set_up;        /* ...of which settled before the window opened */
    int            retry;         /* the second window of a step whose first failed */
    ramp_verdict_t verdict;
    window_figs_t  win;
    uint64_t       active;        /* connections open when the window closed */
    uint64_t       dead;          /* see conns_dead */
    uint64_t       silent;        /* see conns_silent */
    uint64_t       errors;        /* connect + read errors + refused upgrades */
    uint64_t       unexpected;    /* responses outside the expected status class */
    uint64_t       dropped;       /* connections the server closed, so reopened */
} ramp_step_t;

const char *ramp_verdict_name(const ramp_verdict_t v)
{
    switch (v) {
    case RAMP_OK:          return "ok";
    case RAMP_SOCKETS:     return "sockets";
    case RAMP_SETUP:       return "setup";
    case RAMP_DROPPED:     return "dropped";
    case RAMP_RESPONSES:   return "responses";
    case RAMP_SILENT:      return "silent";
    case RAMP_STATUS:      return "status";
    case RAMP_ERRORS:      return "errors";
    case RAMP_P99:         return "p99";
    case RAMP_CEILING:     return "ceiling";
    case RAMP_INTERRUPTED: return "interrupted";
    case RAMP_END:         return "end";
    }
    return "unknown";
}

void ramp_verdict_describe(char *buf, const size_t sz, const ramp_verdict_t v,
                           const uint64_t unexpected, const uint64_t errors,
                           const uint64_t p99_max_us)
{
    char thr[32];
    switch (v) {
    case RAMP_RESPONSES:
        snprintf(buf, sz, "no responses");
        break;
    case RAMP_STATUS:
        snprintf(buf, sz, "%lu response%s with an unexpected status",
                 unexpected, plural(unexpected));
        break;
    case RAMP_ERRORS:
        snprintf(buf, sz, "%lu error%s", errors, plural(errors));
        break;
    case RAMP_P99:
        format_latency(thr, sizeof(thr), p99_max_us);
        snprintf(buf, sz, "p99 over %s", thr);
        break;
    default:
        buf[0] = '\0';
    }
}

/* Why a step failed, in words */
static void ramp_describe(char *buf, const size_t sz, const ramp_step_t *st,
                          const uint64_t p99_max_us)
{
    switch (st->verdict) {
    case RAMP_SOCKETS:
        snprintf(buf, sz, "%lu connection%s could not get a socket (ulimit -n?)",
                 st->dead, plural(st->dead));
        break;
    case RAMP_SETUP:
        snprintf(buf, sz, "only %d of %d connections set up", st->set_up, st->connections);
        break;
    case RAMP_DROPPED:
        snprintf(buf, sz, "the server closed connections %lu time%s",
                 st->dropped, plural(st->dropped));
        break;
    case RAMP_SILENT:
        snprintf(buf, sz, "%lu connection%s got no response", st->silent, plural(st->silent));
        break;
    default:
        ramp_verdict_describe(buf, sz, st->verdict, st->unexpected, st->errors, p99_max_us);
    }
}

void ramp_print_plan(const run_t *r)
{
    const ramp_plan_t *p = &r->o->ramp;
    char thr[32], step[32];
    format_latency(thr, sizeof(thr), p->p99_us);
    if (p->increment > 0)
        snprintf(step, sizeof(step), "+%d", p->increment);
    else
        snprintf(step, sizeof(step), "x%g", p->factor);
    printf("  Ramp:      from %d connection%s, %s per step, while p99 stays within %s\n",
           p->start, plural((uint64_t)p->start), step, thr);
}

static void ramp_print_header(FILE *out)
{
    fprintf(out, "  %8s  %9s  %8s  %8s  %8s  %8s\n",
            "Conns", "Req/s", "p50", "p90", "p99", "p99.9");
    fflush(out);
}

static void ramp_print_step(FILE *out, const ramp_step_t *st, const uint64_t p99_max_us,
                            const int again)
{
    char col[5][32];
    format_window(col, &st->win);
    fprintf(out, "  %8d  %9s  %8s  %8s  %8s  %8s",
            st->connections, col[0], col[1], col[2], col[3], col[4]);
    if (st->verdict != RAMP_OK) {
        char why[128];
        ramp_describe(why, sizeof(why), st, p99_max_us);
        fprintf(out, "   %s%s", why, again ? ", measuring again" : "");
    } else if (again) {
        fprintf(out, "   the last step, measuring again");
    }
    fprintf(out, "\n");
    fflush(out);
}

void ramp_print_result(const run_t *run)
{
    const ramp_result_t *r = &run->ramp;
    char thr[32];
    format_latency(thr, sizeof(thr), run->o->ramp.p99_us);

    printf("  Ramp:       held p99 within %s ", thr);
    if (r->best >= 0) {
        const ramp_step_t *b = &r->steps[r->best];
        char p99[32];
        format_latency(p99, sizeof(p99), b->win.p99_us);
        printf("up to %d connection%s (p99 %s)", b->connections,
               plural((uint64_t)b->connections), p99);
    } else {
        printf("at no step");
    }

    const ramp_step_t *last = r->num_steps > 0 ? &r->steps[r->num_steps - 1] : NULL;
    if (r->stop == RAMP_CEILING) {
        printf(", the -c ceiling\n");
    } else if (r->stop == RAMP_INTERRUPTED || !last) {
        printf("; interrupted\n");
    } else {
        char why[128];
        ramp_describe(why, sizeof(why), last, run->o->ramp.p99_us);
        printf("; at %d, %s\n", last->connections, why);
    }
}

void ramp_print_json(const run_t *run)
{
    const ramp_result_t *r = &run->ramp;
    printf(",\n  \"ramp\": {\n");
    printf("    \"p99_max_us\": %lu,\n", run->o->ramp.p99_us);
    printf("    \"max_connections\": %d,\n",
           r->best >= 0 ? r->steps[r->best].connections : 0);
    printf("    \"stopped\": \"%s\",\n", ramp_verdict_name(r->stop));
    printf("    \"best\": %d,\n", r->best);
    printf("    \"steps\": [");
    for (int i = 0; i < r->num_steps; i++) {
        const ramp_step_t *st = &r->steps[i];
        printf("%s\n      {\"connections\": %d, \"set_up\": %d, \"active\": %lu, "
               "\"elapsed_sec\": %.3f, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, "
               "\"p999\": %lu, \"samples\": %lu}, "
               "\"errors\": %lu, \"unexpected\": %lu, \"silent\": %lu, \"dead\": %lu, "
               "\"dropped\": %lu, "
               "\"retry\": %s, \"pass\": %s",
               i ? "," : "", st->connections, st->set_up, st->active,
               st->win.sec, st->win.responses, per_sec(st->win.responses, st->win.sec),
               st->win.p50_us, st->win.p90_us, st->win.p99_us, st->win.p999_us, st->win.samples,
               st->errors, st->unexpected, st->silent, st->dead, st->dropped,
               st->retry ? "true" : "false",
               st->verdict == RAMP_OK ? "true" : "false");
        if (st->verdict != RAMP_OK)
            printf(", \"fail\": \"%s\"", ramp_verdict_name(st->verdict));
        printf("}");
    }
    printf("\n    ]\n  }");
}

/* The step after n connections: always more, never past the ceiling */
static int ramp_next(const ramp_plan_t *p, const int n, const int ceiling)
{
    double next;
    if (p->increment > 0) {
        next = (double)n + p->increment;
    } else {
        next = (double)(long long)((double)n * p->factor);
        if (next < (double)n * p->factor) next += 1;   /* round up */
    }
    if (next < (double)n + 1) next = (double)n + 1;
    if (next > ceiling)       next = ceiling;
    return (int)next;
}

/* One window of a step, from the workers' merged copies: its figures and
   whether it passed. settled is how many of the step's connections had set
   up when the window opened. */
static ramp_step_t ramp_evaluate(const worker_stats_t *s, const options_t *o,
                                 const int n, const int settled, const int retry,
                                 const double elapsed)
{
    ramp_step_t st = {
        .connections = n,
        .set_up      = settled,
        .retry       = retry,
        .win         = stats_window(s, elapsed),
        .active      = s->conns_active,
        .dead        = s->conns_dead,
        .silent      = s->conns_silent,
        .errors      = s->connect_errors + s->read_errors + s->ws_upgrade_failures,
        .unexpected  = unexpected_responses(s, o->expected_status),
        .dropped     = o->requests_per_conn > 0 ? 0 : s->reconnects,   /* -r's are its own */
    };
    if (st.dead)                             st.verdict = RAMP_SOCKETS;
    else if (settled < n)                    st.verdict = RAMP_SETUP;
    else if (st.dropped)                     st.verdict = RAMP_DROPPED;
    else if (!st.win.responses)              st.verdict = RAMP_RESPONSES;
    else if (st.silent)                      st.verdict = RAMP_SILENT;
    else if (st.unexpected)                  st.verdict = RAMP_STATUS;
    else if (st.errors)                      st.verdict = RAMP_ERRORS;
    else if (st.win.p99_us > o->ramp.p99_us) st.verdict = RAMP_P99;
    else                                     st.verdict = RAMP_OK;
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
 * total and alt take turns holding a window's merged stats. Returns the one
 * holding the last step that passed, or else the last window measured, and
 * sets r's elapsed, conns and rate from that window; NULL if Ctrl-C came
 * before any. */
const worker_stats_t *ramp_run(run_t *r, worker_stats_t *alt)
{
    thread_ctx_t *ctxs = r->ctxs;
    const int num_threads = r->o->num_threads;
    const ramp_plan_t *p = &r->o->ramp;
    FILE *out = r->o->json_mode ? stderr : stdout;   /* the step table, beside --json's */
    ramp_result_t *res = &r->ramp;
    worker_stats_t *a = &r->total, *b = alt, *cur = a, *best = NULL;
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
        const int last = n >= r->o->num_connections;
        int passed = 0;
        ramp_verdict_t failed = RAMP_OK;
        for (int w = 0; w < p->tries; w++) {
            const int settled = wait_settled(ctxs, num_threads, n, r->o->warmup_max_sec);
            if (!w && r->o->settle_sec > 0)
                sleep_running(r->o->settle_sec * 1000L);
            if (!g_running) goto out;

            ctl_all(ctxs, num_threads, CTL_RESET);
            struct timespec opened;
            clock_gettime(CLOCK_MONOTONIC, &opened);
            /* The window's edges, for whoever reads the server's own counters
               (CPU, memory) over exactly the steps measured */
            fprintf(stderr, "gcannon: step %d window open, %d connections\n", res->num_steps + 1, n);
            sleep_running(r->o->duration_sec * 1000L);
            if (!g_running) goto out;   /* a window cut short says nothing */
            ctl_all(ctxs, num_threads, CTL_SNAPSHOT);
            fprintf(stderr, "gcannon: step %d window closed\n", res->num_steps + 1);
            if (!g_running) goto out;

            stats_clear(cur);
            for (int i = 0; i < num_threads; i++)
                stats_merge(cur, ctxs[i].worker.snap);
            /* The window closed when the last worker copied its stats out */
            const double elapsed = snap_elapsed(ctxs, num_threads, &opened);

            if (res->num_steps % 16 == 0)
                res->steps = xrealloc(res->steps, (size_t)(res->num_steps + 16) * sizeof(*res->steps));
            const ramp_step_t st = ramp_evaluate(cur, r->o, n, settled, w > 0, elapsed);
            res->steps[res->num_steps++] = st;

            const int ok = st.verdict == RAMP_OK;
            /* Another window: one that failed has tries left (lost sockets never
               come back), and the last step takes every one */
            const int again = w + 1 < p->tries && (ok ? last : st.verdict != RAMP_SOCKETS);
            ramp_print_step(out, &st, p->p99_us, again);
            if (ok) {
                /* The step's best window so far: its first to pass, or a lower p99.
                   best keeps it; cur moves to the other buffer */
                if (!passed || st.win.p99_us < res->steps[res->best].win.p99_us) {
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
        n = ramp_next(p, n, r->o->num_connections);
    }
out:
    if (!best && !res->num_steps)
        return NULL;
    /* The results are the last step that passed, or else the last one */
    const ramp_step_t *st = &res->steps[res->best >= 0 ? res->best : res->num_steps - 1];
    r->elapsed = st->win.sec;
    r->conns = st->connections;
    /* With --rate every connection keeps its pace, so a step of n
       connections was offered n/c of the rate */
    r->rate = r->o->rate * st->connections / r->o->num_connections;
    return best ? best : cur;
}
