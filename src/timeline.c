#include "timeline.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "report.h"
#include "run.h"

static void format_seconds(char *buf, const size_t sz, const uint64_t us)
{
    snprintf(buf, sz, "%.1fs", us / 1e6);
}

void timeline_print_plan(const timeline_t *t)
{
    if (t->ramp_sec > 0)
        printf("  Ramp-up:   from %d to %d active connections over %ds\n",
               t->floor, t->num_active, t->ramp_sec);
    if (t->num_idle > 0)
        printf("  Idle:      %d of %d connections (%.1f%%), one request each%s\n",
               t->num_idle, t->total_conns, 100.0 * t->num_idle / t->total_conns,
               t->ramp_sec > 0 ? "" : ", opened when the window does");
}

/* With --idle the table has three more columns, after Active */
void timeline_print_header(FILE *out, const int has_idle)
{
    fprintf(out, "  %7s  %8s", "Time", "Active");
    if (has_idle)
        fprintf(out, "  %8s  %8s  %8s", "Idle", "Opened", "Closed");
    fprintf(out, "  %9s  %8s  %8s  %8s\n", "Req/s", "p50", "p99", "p99.9");
    fflush(out);
}

void timeline_print_row(FILE *out, const timeline_row_t *r, const int has_idle)
{
    char time[32], active[32], rps[32], p50[32], p99[32], p999[32];
    snprintf(time, sizeof(time), "%.1fs", r->t);
    format_count(active, sizeof(active), r->open_active);
    format_count(rps, sizeof(rps), (uint64_t)r->rps);
    format_latency(p50,  sizeof(p50),  r->p50_us);
    format_latency(p99,  sizeof(p99),  r->p99_us);
    format_latency(p999, sizeof(p999), r->p999_us);
    fprintf(out, "  %7s  %8s", time, active);
    if (has_idle) {
        char idle[32], opened[32], closed[32];
        format_count(idle,   sizeof(idle),   r->open_idle);
        format_count(opened, sizeof(opened), r->opened);
        format_count(closed, sizeof(closed), r->closed);
        fprintf(out, "  %8s  %8s  %8s", idle, opened, closed);
    }
    fprintf(out, "  %9s  %8s  %8s  %8s", rps, p50, p99, p999);
    if (has_idle && r->failed)
        fprintf(out, "   %lu failed", r->failed);
    fprintf(out, "\n");
    fflush(out);
}

static void phase_print(const char *label, const timeline_phase_t *p)
{
    char rps[32], p50[32], p99[32], p999[32];
    format_count(rps, sizeof(rps), (uint64_t)p->rps);
    format_latency(p50,  sizeof(p50),  p->p50_us);
    format_latency(p99,  sizeof(p99),  p->p99_us);
    format_latency(p999, sizeof(p999), p->p999_us);
    printf("%s %.0fs: %s req/s, p50 %s, p99 %s, p99.9 %s", label, p->sec, rps, p50, p99, p999);
}

void timeline_print_result(const timeline_t *t)
{
    if (t->has_ramp || t->has_hold) {
        printf("  Phases:     ");
        if (t->has_ramp) phase_print("ramp", &t->ramp);
        if (t->has_ramp && t->has_hold) printf("; ");
        if (t->has_hold) phase_print(t->has_ramp ? "after" : "all", &t->hold);
        printf("\n");
    }
    const idle_stats_t *m = t->merged;
    if (!m || t->num_idle <= 0) return;
    const idle_counts_t *c = &m->c;
    char p50[32], p99[32];
    printf("  Idle:       %d asked for, %lu opened, %lu answered, %lu failed",
           t->num_idle, c->opened, c->answered, c->failed);
    if (c->connect_errors || c->read_errors)
        printf(" (connect %lu, read %lu)", c->connect_errors, c->read_errors);
    if (t->pending)
        printf(", %lu not opened by the end", t->pending);
    const uint64_t lost = c->failed - (c->connect_errors < c->failed ? c->connect_errors : c->failed);
    const uint64_t waiting = c->opened > c->answered + lost ? c->opened - c->answered - lost : 0;
    if (waiting)
        printf(", %lu still waiting for their response", waiting);
    printf("\n");
    if (m->first.count) {
        format_latency(p50, sizeof(p50), hist_percentile(&m->first, 0.50));
        format_latency(p99, sizeof(p99), hist_percentile(&m->first, 0.99));
        printf("              first response p50 %s, p99 %s\n", p50, p99);
    }
    if (c->closed) {
        char first[32], med[32], last[32];
        format_seconds(first, sizeof(first), m->age_min_us);
        format_seconds(med,   sizeof(med),   idle_age_percentile(m, 0.50));
        format_seconds(last,  sizeof(last),  m->age_max_us);
        printf("              %lu closed by the server (first after %s idle, "
               "median %s, last %s), %lu still open at the end\n",
               c->closed, first, med, last, c->open_now);
    } else {
        printf("              none closed by the server, %lu still open at the end\n",
               c->open_now);
    }
    if (c->bad_status)
        printf("              %lu answered with an unexpected status\n", c->bad_status);
    if (c->unsolicited)
        printf("              %lu were sent data nobody asked for\n", c->unsolicited);
}

static void phase_print_json(const char *name, const timeline_phase_t *p)
{
    printf("\"%s\": {\"sec\": %.3f, \"rps\": %.2f, \"p50_us\": %lu, "
           "\"p99_us\": %lu, \"p999_us\": %lu}",
           name, p->sec, p->rps, p->p50_us, p->p99_us, p->p999_us);
}

void timeline_print_json(const timeline_t *t)
{
    if (t->ramp_sec > 0)
        printf(",\n  \"ramp_up\": {\"sec\": %d, \"from\": %d, \"to\": %d}",
               t->ramp_sec, t->floor, t->num_active);
    if (t->merged && t->num_idle > 0) {
        const idle_stats_t *m = t->merged;
        const idle_counts_t *c = &m->c;
        printf(",\n  \"idle\": {\"connections\": %d, \"opened\": %lu, "
               "\"answered\": %lu, \"failed\": %lu, \"connect_errors\": %lu, "
               "\"read_errors\": %lu, \"not_opened\": %lu, \"unexpected_status\": %lu, "
               "\"unsolicited\": %lu, \"closed_by_server\": %lu, \"open_at_end\": %lu",
               t->num_idle, c->opened, c->answered, c->failed, c->connect_errors,
               c->read_errors, t->pending, c->bad_status, c->unsolicited, c->closed,
               c->open_now);
        if (c->closed)
            printf(", \"closed_after_s\": {\"first\": %.3f, \"p50\": %.3f, "
                   "\"p90\": %.3f, \"p99\": %.3f, \"last\": %.3f}",
                   m->age_min_us / 1e6, idle_age_percentile(m, 0.50) / 1e6,
                   idle_age_percentile(m, 0.90) / 1e6,
                   idle_age_percentile(m, 0.99) / 1e6, m->age_max_us / 1e6);
        if (m->first.count)
            printf(", \"first_response_us\": {\"p50\": %lu, \"p99\": %lu, \"samples\": %lu}",
                   hist_percentile(&m->first, 0.50), hist_percentile(&m->first, 0.99),
                   m->first.count);
        printf("}");
    }
    if (t->has_ramp || t->has_hold) {
        printf(",\n  \"phases\": {");
        if (t->has_ramp) phase_print_json("ramp", &t->ramp);
        if (t->has_ramp && t->has_hold) printf(", ");
        if (t->has_hold) phase_print_json("hold", &t->hold);
        printf("}");
    }
    printf(",\n  \"timeline\": [");
    for (int i = 0; i < t->num_rows; i++) {
        const timeline_row_t *r = &t->rows[i];
        printf("%s\n    {\"t\": %.3f, \"active\": %lu, \"rps\": %.2f, "
               "\"p50_us\": %lu, \"p99_us\": %lu, \"p999_us\": %lu",
               i ? "," : "", r->t, r->open_active, r->rps, r->p50_us, r->p99_us, r->p999_us);
        if (t->num_idle > 0)
            printf(", \"idle_open\": %lu, \"idle_opened\": %lu, \"idle_answered\": %lu, "
                   "\"idle_closed\": %lu, \"idle_failed\": %lu",
                   r->open_idle, r->opened, r->answered, r->closed, r->failed);
        printf("}");
    }
    printf("\n  ]");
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
    if (t->num_rows % 64 == 0)
        t->rows = xrealloc(t->rows, (size_t)(t->num_rows + 64) * sizeof(*t->rows));
    t->rows[t->num_rows++] = *row;
}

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
 * comes. opened is when the window opened; r's total gathers everything, and
 * run the stretches' figures for timeline_end. */
void run_timeline(run_t *r, timeline_run_t *run, const struct timespec *opened)
{
    thread_ctx_t *ctxs = r->ctxs;
    const int num_threads = r->o->num_threads, duration_sec = r->o->duration_sec;
    FILE *out = r->o->json_mode ? stderr : stdout;
    timeline_t *t = &r->tl;
    worker_stats_t *total = &r->total;
    run->cur  = stats_new(total->num_tpl_latency);
    run->ramp = stats_new(total->num_tpl_latency);
    run->hold = stats_new(total->num_tpl_latency);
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
void timeline_end(run_t *r, timeline_run_t *run)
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
    tl->merged = xcalloc(1, sizeof(*tl->merged));
    for (int i = 0; i < o->num_threads; i++)
        if (r->ctxs[i].worker.idle)
            idle_stats_merge(tl->merged, r->ctxs[i].worker.idle);
    const uint64_t accounted = tl->merged->c.opened + tl->merged->c.connect_errors;
    tl->pending = (uint64_t)o->num_idle > accounted ? (uint64_t)o->num_idle - accounted : 0;
    stats_free(run->cur);
    stats_free(run->ramp);
    stats_free(run->hold);
}
