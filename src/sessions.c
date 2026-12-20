#include "sessions.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "report.h"
#include "run.h"

/* --session-rate: one template's figures in a window */
typedef struct sess_tpl {
    uint64_t responses;
    uint64_t p50_us, p99_us, p999_us;
} sess_tpl_t;

/* --session-rate: one window of a step */
typedef struct sess_window {
    int            step;           /* 1-based; a window measured again keeps it */
    int            rate;
    int            retry;          /* a later window of a step whose first failed */
    ramp_verdict_t verdict;
    window_figs_t  win;
    uint64_t       arrivals, dropped, completed, failed;
    uint64_t       open, silent;
    uint64_t       requests;
    uint64_t       connect_p50_us, connect_p99_us, connect_samples;
    uint64_t       reconnects, retried;
    uint64_t       connect_errors, read_errors;
    uint64_t       status_2xx, status_3xx, status_4xx, status_5xx, status_other;
    uint64_t       unexpected;     /* responses outside the expected status class */
    int            num_tpl;
    sess_tpl_t     tpl[MAX_TRACKED_TEMPLATES];
} sess_window_t;

/* --session-rate: a line of the timeline */
typedef struct sess_line {
    double   t;                /* when it was cut, from the first step's start */
    int      step;
    uint64_t open;             /* sessions open then */
    uint64_t arrivals, completed;   /* in the interval */
    double   rps;
    uint64_t p50_us, p99_us;
} sess_line_t;

/* Add src's counts to dst's. Across workers the open counts add up too; over
   time (later = 1) dst takes src's, the later ones. */
static void sess_stats_merge(sess_stats_t *dst, const sess_stats_t *src, const int later)
{
    dst->arrivals  += src->arrivals;
    dst->dropped   += src->dropped;
    dst->completed += src->completed;
    dst->failed    += src->failed;
    dst->retried   += src->retried;
    if (later) {
        dst->open   = src->open;
        dst->silent = src->silent;
    } else {
        dst->open   += src->open;
        dst->silent += src->silent;
    }
    hist_merge(&dst->connect, &src->connect);
}

/* Why a window failed, in words */
static void sess_describe(char *buf, const size_t sz, const sess_window_t *st,
                          const uint64_t p99_max_us)
{
    if (st->verdict == RAMP_DROPPED)
        snprintf(buf, sz, "%lu session%s found no free slot (-c)", st->dropped, plural(st->dropped));
    else if (st->verdict == RAMP_SILENT)
        snprintf(buf, sz, "%lu session%s got no response all window", st->silent, plural(st->silent));
    else
        ramp_verdict_describe(buf, sz, st->verdict, st->unexpected,
                              st->connect_errors + st->read_errors, p99_max_us);
}

void sess_print_plan(const run_t *r)
{
    const options_t *o = r->o;
    const sess_plan_t *p = &o->sess_plan;
    printf("  Sessions:  ");
    for (int i = 0; i < p->num_rates; i++)
        printf("%s%d", i ? ", " : "", p->rates[i]);
    if (o->settle_sec > 0)
        printf(" new a second, each step %ds to settle, then a %ds window\n",
               o->settle_sec, o->duration_sec);
    else
        printf(" new a second, each step a %ds window\n", o->duration_sec);
    printf("             requests %s; think %s; mix %s\n", o->sess_requests,
           o->sess_think ? o->sess_think : "0", o->sess_mix ? o->sess_mix : "even");
    if (p->p99_us) {
        char thr[32];
        format_latency(thr, sizeof(thr), p->p99_us);
        printf("             a window fails on p99 over %s, as on drops, errors and silent sessions\n",
               thr);
    }
}

static void sess_print_header(FILE *out, const int num_templates)
{
    fprintf(out, "  %4s  %8s  %8s  %9s  %8s  %8s  %8s  %8s%s\n",
            "Step", "Rate", "Open", "Req/s", "p50", "p90", "p99", "p99.9",
            num_templates > 1 ? "  p99 by template" : "");
    fflush(out);
}

static void sess_print_step(FILE *out, const sess_window_t *st, const uint64_t p99_max_us,
                            const int again)
{
    char open[32], col[5][32];
    format_count(open, sizeof(open), st->open);
    format_window(col, &st->win);
    fprintf(out, "  %4d  %8d  %8s  %9s  %8s  %8s  %8s  %8s",
            st->step, st->rate, open, col[0], col[1], col[2], col[3], col[4]);
    if (st->num_tpl > 1) {
        fprintf(out, "  ");
        for (int t = 0; t < st->num_tpl; t++) {
            char l[32];
            format_latency(l, sizeof(l), st->tpl[t].p99_us);
            fprintf(out, "%s%s", t ? "/" : "", l);
        }
    }
    /* what went wrong, or might have (unless it is why the window failed),
       then why it failed */
    const uint64_t errors = st->connect_errors + st->read_errors;
    const char *sep = "   ";
    if (st->reconnects) {
        fprintf(out, "%s%lu reconnect%s", sep, st->reconnects, plural(st->reconnects));
        sep = ", ";
    }
    if (st->retried) {
        fprintf(out, "%s%lu retried", sep, st->retried);
        sep = ", ";
    }
    if (st->dropped && st->verdict != RAMP_DROPPED) {
        fprintf(out, "%s%lu dropped", sep, st->dropped);
        sep = ", ";
    }
    if (errors && st->verdict != RAMP_ERRORS) {
        fprintf(out, "%s%lu error%s", sep, errors, plural(errors));
        sep = ", ";
    }
    if (st->verdict != RAMP_OK) {
        char why[128];
        sess_describe(why, sizeof(why), st, p99_max_us);
        fprintf(out, "%s%s%s", sep[0] == ',' ? "; " : sep, why, again ? ", measuring again" : "");
    }
    fprintf(out, "\n");
    fflush(out);
}

static void sess_print_row(FILE *out, const sess_line_t *r)
{
    char open[32], arrived[32], done[32], rps[32], p50[32], p99[32];
    format_count(open,    sizeof(open),    r->open);
    format_count(arrived, sizeof(arrived), r->arrivals);
    format_count(done,    sizeof(done),    r->completed);
    format_count(rps,     sizeof(rps),     (uint64_t)r->rps);
    format_latency(p50, sizeof(p50), r->p50_us);
    format_latency(p99, sizeof(p99), r->p99_us);
    fprintf(out, "gcannon: %.1fs, step %d: %s open, %s arrived, %s done, %s req/s, "
                 "p50 %s, p99 %s\n", r->t, r->step, open, arrived, done, rps, p50, p99);
    fflush(out);
}

void sess_print_result(const run_t *run)
{
    const sess_result_t *r = &run->sess;
    printf("  Sessions:   ");
    if (r->best >= 0) {
        const sess_window_t *b = &r->steps[r->best];
        char p99[32];
        format_latency(p99, sizeof(p99), b->win.p99_us);
        printf("%s %d new a second (step %d, p99 %s)",
               r->stop == RAMP_END ? "every step passed, up to" : "passed up to",
               b->rate, b->step, p99);
    } else {
        printf("passed at no step");
    }
    const sess_window_t *last = r->num_steps > 0 ? &r->steps[r->num_steps - 1] : NULL;
    if (r->stop == RAMP_END) {
        printf("\n");
    } else if (r->stop == RAMP_INTERRUPTED || !last) {
        printf("; interrupted\n");
    } else {
        char why[128];
        sess_describe(why, sizeof(why), last, run->o->sess_plan.p99_us);
        printf("; at %d, %s\n", last->rate, why);
    }
}

void sess_print_json(const run_t *run)
{
    const sess_result_t *r = &run->sess;
    const sess_plan_t *p = &run->o->sess_plan;
    printf(",\n  \"sessions\": {\n    \"rates\": [");
    for (int i = 0; i < p->num_rates; i++)
        printf("%s%d", i ? ", " : "", p->rates[i]);
    printf("], \"settle_sec\": %d, \"window_sec\": %d,\n    \"requests\": [",
           run->o->settle_sec, run->o->duration_sec);
    for (int i = 0; i < p->num_req; i++)
        printf("%s{\"lo\": %d, \"hi\": %d, \"weight\": %g}", i ? ", " : "",
               p->req[i].lo, p->req[i].hi, p->req[i].weight);
    printf("],\n    \"think\": [");
    for (int i = 0; i < p->num_think; i++)
        printf("%s{\"mean_us\": %lu, \"weight\": %g}", i ? ", " : "",
               p->think[i].mean_ns / 1000, p->think[i].weight);
    printf("],\n    \"mix\": [");
    for (int i = 0; i < p->num_mix; i++)
        printf("%s%g", i ? ", " : "", p->mix[i]);
    printf("], \"max_open\": %d, \"p99_max_us\": ", run->o->num_connections);
    if (p->p99_us)
        printf("%lu", p->p99_us);
    else
        printf("null");
    printf(",\n    \"stopped\": \"%s\", \"max_rate\": %d, \"best\": %d,\n    \"steps\": [",
           ramp_verdict_name(r->stop), r->best >= 0 ? r->steps[r->best].rate : 0, r->best);
    for (int i = 0; i < r->num_steps; i++) {
        const sess_window_t *st = &r->steps[i];
        printf("%s\n      {\"step\": %d, \"rate\": %d, \"retry\": %s, \"elapsed_sec\": %.3f, "
               "\"arrivals\": %lu, \"dropped\": %lu, \"completed\": %lu, \"failed\": %lu, "
               "\"open\": %lu, \"silent\": %lu, "
               "\"requests\": %lu, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, \"p999\": %lu, "
               "\"samples\": %lu}, "
               "\"connect_us\": {\"p50\": %lu, \"p99\": %lu, \"samples\": %lu}, "
               "\"per_template\": [",
               i ? "," : "", st->step, st->rate, st->retry ? "true" : "false", st->win.sec,
               st->arrivals, st->dropped, st->completed, st->failed,
               st->open, st->silent,
               st->requests, st->win.responses, per_sec(st->win.responses, st->win.sec),
               st->win.p50_us, st->win.p90_us, st->win.p99_us, st->win.p999_us, st->win.samples,
               st->connect_p50_us, st->connect_p99_us, st->connect_samples);
        for (int t = 0; t < st->num_tpl; t++)
            printf("%s{\"responses\": %lu, \"latency_us\": {\"p50\": %lu, \"p99\": %lu, "
                   "\"p999\": %lu}}", t ? ", " : "", st->tpl[t].responses,
                   st->tpl[t].p50_us, st->tpl[t].p99_us, st->tpl[t].p999_us);
        printf("], \"reconnects\": %lu, \"retried\": %lu, "
               "\"errors\": {\"connect\": %lu, \"read\": %lu}, "
               "\"status\": {\"2xx\": %lu, \"3xx\": %lu, \"4xx\": %lu, \"5xx\": %lu, "
               "\"other\": %lu}, \"pass\": %s, \"fail\": ",
               st->reconnects, st->retried, st->connect_errors, st->read_errors,
               st->status_2xx, st->status_3xx, st->status_4xx, st->status_5xx, st->status_other,
               st->verdict == RAMP_OK ? "true" : "false");
        if (st->verdict == RAMP_OK)
            printf("null}");
        else
            printf("\"%s\"}", ramp_verdict_name(st->verdict));
    }
    printf("\n    ],\n    \"timeline\": [");
    for (int i = 0; i < r->num_rows; i++) {
        const sess_line_t *row = &r->rows[i];
        printf("%s\n      {\"t\": %.3f, \"step\": %d, \"open\": %lu, \"arrivals\": %lu, "
               "\"completed\": %lu, \"rps\": %.2f, \"p50_us\": %lu, \"p99_us\": %lu}",
               i ? "," : "", row->t, row->step, row->open, row->arrivals, row->completed,
               row->rps, row->p50_us, row->p99_us);
    }
    printf("\n    ]\n  }");
}

#define SESS_ROW_MS 5000   /* the timeline's spacing */

/* The figures of a stretch of the run: the stats, and the sessions' counters */
typedef struct sess_acc {
    worker_stats_t *s;
    sess_stats_t   *ss;
} sess_acc_t;

typedef struct sess_ctx {
    thread_ctx_t      *ctxs;
    int                num_threads;
    int                num_templates;
    const options_t   *o;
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
} sess_ctx_t;

/* Every worker copies its figures out and starts them again (CTL_SNAPSHOT |
   CTL_RESET). The copies, summed, go to the timeline's row, and to the window
   while one is open. -1 when Ctrl-C cut it short: a worker that stopped first
   copied nothing, and its last copy would count twice. */
static int sess_cut(sess_ctx_t *r)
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
static void sess_row(sess_ctx_t *r)
{
    if (sess_cut(r) < 0)
        return;
    const long now = ms_since(&r->t0);
    const sess_line_t row = {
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
    if (res->num_rows % 64 == 0)
        res->rows = xrealloc(res->rows, (size_t)(res->num_rows + 64) * sizeof(*res->rows));
    res->rows[res->num_rows++] = row;
    sess_print_row(stderr, &row);
    stats_clear(r->row.s);
    memset(r->row.ss, 0, sizeof(*r->row.ss));
    r->row_ms = now;
}

/* Run until until_ms from the first step's start, cutting a row of the
   timeline at every SESS_ROW_MS on the way. 0, or -1 on Ctrl-C. */
static int sess_wait(sess_ctx_t *r, const long until_ms)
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
static sess_window_t sess_evaluate(const sess_ctx_t *r, const worker_stats_t *s,
                                   const sess_stats_t *ss, const int retry, const double elapsed)
{
    const sess_plan_t *p = &r->o->sess_plan;
    sess_window_t st = {
        .step            = r->step,
        .rate            = p->rates[r->step - 1],
        .retry           = retry,
        .win             = stats_window(s, elapsed),
        .arrivals        = ss->arrivals,
        .dropped         = ss->dropped,
        .completed       = ss->completed,
        .failed          = ss->failed,
        .open            = ss->open,
        .silent          = ss->silent,
        .requests        = s->requests,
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
        .unexpected      = unexpected_responses(s, r->o->expected_status),
        .num_tpl         = r->num_templates,
    };
    for (int t = 0; t < r->num_templates; t++) {
        st.tpl[t].responses = s->tpl_responses[t];
        if (s->tpl_latency) {
            st.tpl[t].p50_us  = hist_percentile(&s->tpl_latency[t], 0.50);
            st.tpl[t].p99_us  = hist_percentile(&s->tpl_latency[t], 0.99);
            st.tpl[t].p999_us = hist_percentile(&s->tpl_latency[t], 0.999);
        } else {   /* one template: every request is its */
            st.tpl[t].p50_us  = st.win.p50_us;
            st.tpl[t].p99_us  = st.win.p99_us;
            st.tpl[t].p999_us = st.win.p999_us;
        }
    }
    if (st.dropped)                                  st.verdict = RAMP_DROPPED;
    else if (!st.win.responses)                      st.verdict = RAMP_RESPONSES;
    else if (st.silent)                              st.verdict = RAMP_SILENT;
    else if (st.unexpected)                          st.verdict = RAMP_STATUS;
    else if (st.connect_errors || st.read_errors)    st.verdict = RAMP_ERRORS;
    else if (p->p99_us && st.win.p99_us > p->p99_us) st.verdict = RAMP_P99;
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
static worker_stats_t *sess_steps(sess_ctx_t *r)
{
    const sess_plan_t *p = &r->o->sess_plan;
    sess_result_t *res = r->res;
    worker_stats_t *cur = r->a, *best = NULL, *last = NULL;
    res->best = -1;
    res->stop = RAMP_INTERRUPTED;

    /* No warmup: the step table and the timeline's clock start once every
       worker's loop runs, so the first step's settle isn't spent setting up */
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
        const long settle_ms = k > 0 && rate == p->rates[k - 1] ? 0 : r->o->settle_sec * 1000L;
        if (sess_wait(r, ms_since(&r->t0) + settle_ms) < 0)
            goto out;

        int passed = 0;
        ramp_verdict_t failed = RAMP_OK;
        for (int t = 0; t < r->o->ramp.tries && !passed; t++) {
            if (sess_cut(r) < 0)   /* the window opens */
                goto out;
            r->win.s = cur;
            stats_clear(cur);
            memset(r->win.ss, 0, sizeof(*r->win.ss));
            r->in_window = 1;
            struct timespec opened;
            clock_gettime(CLOCK_MONOTONIC, &opened);
            fprintf(stderr, "gcannon: step %d window open, %d sessions/s\n", r->step, rate);
            if (sess_wait(r, ms_since(&r->t0) + r->o->duration_sec * 1000L) < 0)
                goto out;   /* a window cut short says nothing */
            if (sess_cut(r) < 0)   /* ...and closes when the last worker has copied out */
                goto out;
            r->in_window = 0;
            fprintf(stderr, "gcannon: step %d window closed\n", r->step);
            const double elapsed = snap_elapsed(r->ctxs, r->num_threads, &opened);

            if (res->num_steps % 16 == 0)
                res->steps = xrealloc(res->steps, (size_t)(res->num_steps + 16) * sizeof(*res->steps));
            const sess_window_t st = sess_evaluate(r, cur, r->win.ss, t > 0, elapsed);
            res->steps[res->num_steps++] = st;
            passed = st.verdict == RAMP_OK;
            sess_print_step(r->out, &st, p->p99_us, !passed && t + 1 < r->o->ramp.tries);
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

const worker_stats_t *sess_run(run_t *r, worker_stats_t *alt)
{
    sess_stats_t *ss = xcalloc(3, sizeof(*ss));
    sess_ctx_t ctx = {
        .ctxs = r->ctxs, .num_threads = r->o->num_threads, .num_templates = r->num_templates,
        .o = r->o, .out = r->o->json_mode ? stderr : stdout,
        .piece = { stats_new(r->total.num_tpl_latency), &ss[0] },
        .row   = { stats_new(r->total.num_tpl_latency), &ss[1] },
        .win   = { &r->total, &ss[2] },
        .a = &r->total, .b = alt, .res = &r->sess,
    };
    const worker_stats_t *shown = sess_steps(&ctx);
    stats_free(ctx.piece.s);
    stats_free(ctx.row.s);
    free(ss);
    if (shown) {
        /* The results are the window that passed last, or else the last one */
        const sess_result_t *res = &r->sess;
        r->elapsed = res->steps[res->best >= 0 ? res->best : res->num_steps - 1].win.sec;
    }
    return shown;
}
