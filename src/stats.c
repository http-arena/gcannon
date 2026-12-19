#include "stats.h"

#include <stdio.h>
#include <string.h>

void hist_record(latency_hist_t *h, uint64_t latency_us)
{
    h->count++;
    h->sum_us += latency_us;

    if (latency_us < TIER1_MAX_US)
        h->tier1[latency_us]++;
    else if (latency_us < TIER2_MAX_US)
        h->tier2[(latency_us - TIER1_MAX_US) / TIER2_STEP_US]++;
    else
        h->overflow++;
}

void hist_merge(latency_hist_t *dst, const latency_hist_t *src)
{
    dst->count  += src->count;
    dst->sum_us += src->sum_us;
    dst->overflow += src->overflow;
    for (int i = 0; i < TIER1_BUCKETS; i++)
        dst->tier1[i] += src->tier1[i];
    for (int i = 0; i < TIER2_BUCKETS; i++)
        dst->tier2[i] += src->tier2[i];
}

uint64_t hist_percentile(const latency_hist_t *h, double pct)
{
    if (h->count == 0) return 0;

    const uint64_t target = (uint64_t)(h->count * pct);
    uint64_t cumulative = 0;

    for (int i = 0; i < TIER1_BUCKETS; i++) {
        cumulative += h->tier1[i];
        if (cumulative > target)
            return (uint64_t)i;
    }
    for (int i = 0; i < TIER2_BUCKETS; i++) {
        cumulative += h->tier2[i];
        if (cumulative > target)
            return TIER1_MAX_US + (uint64_t)i * TIER2_STEP_US;
    }
    return TIER2_MAX_US;
}

void stats_record_latency(worker_stats_t *s, uint64_t latency_us)
{
    s->latency_count++;
    s->latency_sum_us += latency_us;

    if (latency_us < TIER1_MAX_US) {
        s->tier1[latency_us]++;
    } else if (latency_us < TIER2_MAX_US) {
        const uint32_t idx = (latency_us - TIER1_MAX_US) / TIER2_STEP_US;
        s->tier2[idx]++;
    } else {
        s->overflow++;
    }
}

void stats_merge(worker_stats_t *dst, const worker_stats_t *src)
{
    dst->requests       += src->requests;
    dst->responses      += src->responses;
    dst->bytes_read     += src->bytes_read;
    dst->connect_errors += src->connect_errors;
    dst->read_errors    += src->read_errors;
    dst->timeouts       += src->timeouts;
    dst->reconnects     += src->reconnects;
    dst->status_2xx     += src->status_2xx;
    dst->status_3xx     += src->status_3xx;
    dst->status_4xx     += src->status_4xx;
    dst->status_5xx     += src->status_5xx;
    dst->status_other   += src->status_other;
    dst->ws_upgrades    += src->ws_upgrades;
    dst->ws_upgrade_failures += src->ws_upgrade_failures;
    dst->latency_count  += src->latency_count;
    dst->latency_sum_us += src->latency_sum_us;
    dst->overflow       += src->overflow;
    dst->paced_sends    += src->paced_sends;
    dst->paced_late     += src->paced_late;
    dst->conns_active   += src->conns_active;
    dst->conns_dead     += src->conns_dead;
    dst->conns_silent   += src->conns_silent;
    dst->paced_skipped  += src->paced_skipped;
    if (src->paced_lag_max_us > dst->paced_lag_max_us)
        dst->paced_lag_max_us = src->paced_lag_max_us;

    for (int i = 0; i <= MAX_TRACKED_TEMPLATES; i++) {
        dst->tpl_responses[i] += src->tpl_responses[i];
        dst->tpl_responses_2xx[i] += src->tpl_responses_2xx[i];
    }

    for (int i = 0; i < TIER1_BUCKETS; i++)
        dst->tier1[i] += src->tier1[i];
    for (int i = 0; i < TIER2_BUCKETS; i++)
        dst->tier2[i] += src->tier2[i];

    if (src->tpl_latency && dst->tpl_latency) {
        int n = dst->num_tpl_latency < src->num_tpl_latency
                ? dst->num_tpl_latency : src->num_tpl_latency;
        for (int i = 0; i < n; i++)
            hist_merge(&dst->tpl_latency[i], &src->tpl_latency[i]);
    }
}

void stats_clear(worker_stats_t *s)
{
    latency_hist_t *tpl = s->tpl_latency;
    const int n = s->num_tpl_latency;
    memset(s, 0, sizeof(*s));
    if (tpl) {
        memset(tpl, 0, (size_t)n * sizeof(*tpl));
        s->tpl_latency = tpl;
        s->num_tpl_latency = n;
    }
}

void stats_copy(worker_stats_t *dst, const worker_stats_t *src)
{
    latency_hist_t *tpl = dst->tpl_latency;
    const int n = dst->num_tpl_latency;
    *dst = *src;
    dst->tpl_latency = tpl;
    dst->num_tpl_latency = n;
    if (tpl && src->tpl_latency) {
        const int m = n < src->num_tpl_latency ? n : src->num_tpl_latency;
        memcpy(tpl, src->tpl_latency, (size_t)m * sizeof(*tpl));
    }
}

uint64_t stats_percentile(const worker_stats_t *s, double pct)
{
    if (s->latency_count == 0) return 0;

    const uint64_t target = (uint64_t)(s->latency_count * pct);
    uint64_t cumulative = 0;

    for (int i = 0; i < TIER1_BUCKETS; i++) {
        cumulative += s->tier1[i];
        if (cumulative > target)
            return (uint64_t)i;
    }

    for (int i = 0; i < TIER2_BUCKETS; i++) {
        cumulative += s->tier2[i];
        if (cumulative > target)
            return TIER1_MAX_US + (uint64_t)i * TIER2_STEP_US;
    }

    return TIER2_MAX_US;
}

static void format_latency(char *buf, size_t sz, const uint64_t us)
{
    if (us < 1000)
        snprintf(buf, sz, "%luus", us);
    else if (us < 1000000)
        snprintf(buf, sz, "%.2fms", us / 1000.0);
    else
        snprintf(buf, sz, "%.2fs", us / 1000000.0);
}

static void format_count(char *buf, size_t sz, uint64_t n)
{
    if (n >= 1000000)
        snprintf(buf, sz, "%.2fM", n / 1000000.0);
    else if (n >= 1000)
        snprintf(buf, sz, "%.2fK", n / 1000.0);
    else
        snprintf(buf, sz, "%lu", n);
}

static void format_bytes(char *buf, size_t sz, double bytes_per_sec)
{
    if (bytes_per_sec >= 1073741824.0)
        snprintf(buf, sz, "%.2fGB/s", bytes_per_sec / 1073741824.0);
    else if (bytes_per_sec >= 1048576.0)
        snprintf(buf, sz, "%.2fMB/s", bytes_per_sec / 1048576.0);
    else if (bytes_per_sec >= 1024.0)
        snprintf(buf, sz, "%.2fKB/s", bytes_per_sec / 1024.0);
    else
        snprintf(buf, sz, "%.0fB/s", bytes_per_sec);
}

void stats_print(const worker_stats_t *s, double elapsed_sec, int num_templates,
                 int ws_mode)
{
    char p50[32], p90[32], p99[32], p999[32];
    char rps_buf[32], bw_buf[32], avg_buf[32];

    format_latency(p50,  sizeof(p50),  stats_percentile(s, 0.50));
    format_latency(p90,  sizeof(p90),  stats_percentile(s, 0.90));
    format_latency(p99,  sizeof(p99),  stats_percentile(s, 0.99));
    format_latency(p999, sizeof(p999), stats_percentile(s, 0.999));

    const uint64_t avg_us = s->latency_count ? s->latency_sum_us / s->latency_count : 0;
    format_latency(avg_buf, sizeof(avg_buf), avg_us);

    const double rps = s->responses / elapsed_sec;
    format_count(rps_buf, sizeof(rps_buf), (uint64_t)rps);
    format_bytes(bw_buf, sizeof(bw_buf), s->bytes_read / elapsed_sec);

    printf("\n");
    printf("  Thread Stats   Avg      p50      p90      p99    p99.9\n");
    printf("    Latency   %6s   %6s   %6s   %6s   %6s\n",
           avg_buf, p50, p90, p99, p999);
    printf("\n");
    if (ws_mode)
        printf("  %lu frames sent in %.2fs, %lu frames received\n",
               s->requests, elapsed_sec, s->responses);
    else
        printf("  %lu requests in %.2fs, %lu responses\n",
               s->requests, elapsed_sec, s->responses);
    printf("  Throughput: %s req/s\n", rps_buf);
    printf("  Bandwidth:  %s\n", bw_buf);

    if (ws_mode) {
        printf("  WS upgrades: %lu\n", s->ws_upgrades);
        if (s->ws_upgrade_failures)
            printf("  WS upgrades refused: %lu\n", s->ws_upgrade_failures);
        printf("  WS frames:   %lu\n", s->status_2xx);
    } else {
        printf("  Status codes: 2xx=%lu, 3xx=%lu, 4xx=%lu, 5xx=%lu",
               s->status_2xx, s->status_3xx, s->status_4xx, s->status_5xx);
        if (s->status_other)
            printf(", other=%lu", s->status_other);
        printf("\n");
    }

    printf("  Latency samples: %lu / %lu responses (%.1f%%)\n",
           s->latency_count, s->responses,
           s->responses ? 100.0 * s->latency_count / s->responses : 0.0);
    if (s->overflow)
        printf("  Latency overflow (>5s): %u\n", s->overflow);
    if (s->reconnects)
        printf("  Reconnects: %lu\n", s->reconnects);
    if (s->connect_errors || s->read_errors || s->timeouts) {
        printf("  Errors: connect %lu, read %lu, timeout %lu\n",
               s->connect_errors, s->read_errors, s->timeouts);
    }

    /* Past MAX_TRACKED_TEMPLATES the run is one workload over many bodies,
       and nothing is counted per template */
    if (num_templates > 1 && num_templates <= MAX_TRACKED_TEMPLATES) {
        printf("  Per-template: ");
        for (int i = 0; i < num_templates; i++) {
            if (i > 0) printf(",");
            printf("%lu", s->tpl_responses[i]);
        }
        printf("\n");
        printf("  Per-template-ok: ");
        for (int i = 0; i < num_templates; i++) {
            if (i > 0) printf(",");
            printf("%lu", s->tpl_responses_2xx[i]);
        }
        printf("\n");
    }

    if (s->tpl_latency && num_templates > 1) {
        printf("\n");
        printf("  Per-template latency:\n");
        printf("  %4s  %8s  %8s  %8s  %8s  %8s\n",
               "Tpl", "Avg", "p50", "p90", "p99", "p99.9");
        for (int i = 0; i < s->num_tpl_latency && i < num_templates; i++) {
            const latency_hist_t *h = &s->tpl_latency[i];
            if (h->count == 0) continue;
            char a[32], p5[32], p9[32], p99b[32], p999b[32];
            format_latency(a,    sizeof(a),    h->count ? h->sum_us / h->count : 0);
            format_latency(p5,   sizeof(p5),   hist_percentile(h, 0.50));
            format_latency(p9,   sizeof(p9),   hist_percentile(h, 0.90));
            format_latency(p99b, sizeof(p99b), hist_percentile(h, 0.99));
            format_latency(p999b,sizeof(p999b),hist_percentile(h, 0.999));
            printf("    #%-3d %8s  %8s  %8s  %8s  %8s\n",
                   i, a, p5, p9, p99b, p999b);
        }
    }
}

static void ramp_print_json(const ramp_result_t *r);
static void timeline_print_json(const timeline_t *t);
static void skew_print_json(const skew_result_t *r);
static void sess_print_json(const sess_result_t *r);

void stats_print_json(const worker_stats_t *s, double elapsed_sec,
                      int num_templates, int ws_mode,
                      const char *target, int num_connections, int num_threads,
                      int pipeline_depth, int duration_sec, double target_rate,
                      int no_catch_up,
                      const ramp_result_t *ramp, const timeline_t *timeline,
                      const skew_result_t *skew, const sess_result_t *sessions)
{
    const uint64_t avg_us = s->latency_count
                            ? s->latency_sum_us / s->latency_count : 0;
    const double rps = elapsed_sec > 0 ? s->responses / elapsed_sec : 0;
    const double bw = elapsed_sec > 0 ? (double)s->bytes_read / elapsed_sec : 0;

    printf("{\n");
    printf("  \"version\": \"%s\",\n", GCANNON_VERSION);
    printf("  \"target\": \"%s\",\n", target);
    printf("  \"mode\": \"%s\",\n", ws_mode ? "websocket" : "http");
    printf("  \"connections\": %d,\n", num_connections);
    printf("  \"threads\": %d,\n", num_threads);
    printf("  \"pipeline_depth\": %d,\n", pipeline_depth);
    printf("  \"duration_sec\": %d,\n", duration_sec);
    printf("  \"elapsed_sec\": %.3f,\n", elapsed_sec);

    printf("  \"requests\": %lu,\n", s->requests);
    printf("  \"responses\": %lu,\n", s->responses);
    printf("  \"rps\": %.2f,\n", rps);
    printf("  \"bandwidth_bps\": %.2f,\n", bw);
    printf("  \"bytes_read\": %lu,\n", s->bytes_read);

    printf("  \"latency_us\": {\n");
    printf("    \"avg\": %lu,\n", avg_us);
    printf("    \"p50\": %lu,\n", stats_percentile(s, 0.50));
    printf("    \"p90\": %lu,\n", stats_percentile(s, 0.90));
    printf("    \"p99\": %lu,\n", stats_percentile(s, 0.99));
    printf("    \"p999\": %lu,\n", stats_percentile(s, 0.999));
    printf("    \"samples\": %lu\n", s->latency_count);
    printf("  },\n");

    if (ws_mode) {
        printf("  \"ws_upgrades\": %lu,\n", s->ws_upgrades);
        printf("  \"ws_upgrade_failures\": %lu,\n", s->ws_upgrade_failures);
        printf("  \"ws_frames\": %lu,\n", s->status_2xx);
    }

    printf("  \"status\": {\n");
    printf("    \"2xx\": %lu,\n", s->status_2xx);
    printf("    \"3xx\": %lu,\n", s->status_3xx);
    printf("    \"4xx\": %lu,\n", s->status_4xx);
    printf("    \"5xx\": %lu,\n", s->status_5xx);
    printf("    \"other\": %lu\n", s->status_other);
    printf("  },\n");

    printf("  \"errors\": {\n");
    printf("    \"connect\": %lu,\n", s->connect_errors);
    printf("    \"read\": %lu,\n", s->read_errors);
    printf("    \"timeout\": %lu\n", s->timeouts);
    printf("  },\n");

    printf("  \"reconnects\": %lu", s->reconnects);

    if (num_templates > 1 && num_templates <= MAX_TRACKED_TEMPLATES) {
        printf(",\n  \"per_template\": [");
        for (int i = 0; i < num_templates; i++) {
            if (i > 0) printf(",");
            printf("\n    {\"responses\": %lu, \"2xx\": %lu",
                   s->tpl_responses[i], s->tpl_responses_2xx[i]);
            if (s->tpl_latency && i < s->num_tpl_latency && s->tpl_latency[i].count > 0) {
                const latency_hist_t *h = &s->tpl_latency[i];
                printf(", \"latency_us\": {\"avg\": %lu, \"p50\": %lu, \"p99\": %lu, "
                       "\"p999\": %lu}",
                       h->sum_us / h->count,
                       hist_percentile(h, 0.50),
                       hist_percentile(h, 0.99),
                       hist_percentile(h, 0.999));
            }
            printf("}");
        }
        printf("\n  ]");
    }

    /* --rate only, so every other run's JSON stays exactly as it was */
    if (target_rate > 0) {
        printf(",\n  \"rate\": {\n");
        printf("    \"target\": %.0f,\n", target_rate);
        printf("    \"achieved\": %.2f,\n", rps);
        printf("    \"ratio\": %.4f,\n", rps / target_rate);
        printf("    \"paced_sends\": %lu,\n", s->paced_sends);
        printf("    \"late\": %lu,\n", s->paced_late);
        if (no_catch_up)
            printf("    \"skipped\": %lu,\n", s->paced_skipped);
        printf("    \"max_lag_us\": %lu\n", s->paced_lag_max_us);
        printf("  },\n");
        printf("  \"connections_active\": %lu", s->conns_active);
    }

    /* --ramp-p99 only, like the rate block */
    if (ramp)
        ramp_print_json(ramp);
    if (timeline)
        timeline_print_json(timeline);
    if (skew)
        skew_print_json(skew);
    if (sessions)
        sess_print_json(sessions);

    printf("\n}\n");
}

void stats_print_rate(const worker_stats_t *s, double elapsed_sec,
                      double target_rate, int num_connections, int no_catch_up)
{
    const double rps = elapsed_sec > 0 ? s->responses / elapsed_sec : 0;
    char lag[32];
    format_latency(lag, sizeof(lag), s->paced_lag_max_us);
    printf("  Rate:       target %.0f req/s, achieved %.0f (%.2f%%)\n",
           target_rate, rps, target_rate > 0 ? 100.0 * rps / target_rate : 0.0);
    printf("  Schedule:   %lu paced sends, %lu more than 1ms late, max lag %s",
           s->paced_sends, s->paced_late, lag);
    if (no_catch_up)
        printf(", %lu skipped", s->paced_skipped);
    printf("\n");
    printf("  Active:     %lu of %d connections open at the end\n",
           s->conns_active, num_connections);
}

/* ── --ramp-p99 ────────────────────────────────────────────────────── */

/* The word --json reports for a verdict */
static const char *ramp_verdict_name(const ramp_verdict_t v)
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

static const char *plural(const uint64_t n)
{
    return n == 1 ? "" : "s";
}

/* Why a step failed, in words */
static void ramp_describe(char *buf, const size_t sz, const ramp_step_t *st,
                          const uint64_t p99_max_us)
{
    char thr[32];
    format_latency(thr, sizeof(thr), p99_max_us);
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
    case RAMP_RESPONSES:
        snprintf(buf, sz, "no responses");
        break;
    case RAMP_SILENT:
        snprintf(buf, sz, "%lu connection%s got no response", st->silent, plural(st->silent));
        break;
    case RAMP_STATUS:
        snprintf(buf, sz, "%lu response%s with an unexpected status",
                 st->unexpected, plural(st->unexpected));
        break;
    case RAMP_ERRORS:
        snprintf(buf, sz, "%lu error%s", st->errors, plural(st->errors));
        break;
    case RAMP_P99:
        snprintf(buf, sz, "p99 over %s", thr);
        break;
    default:
        buf[0] = '\0';
    }
}

void ramp_print_plan(const int start, const double factor, const int increment,
                     const uint64_t p99_max_us)
{
    char thr[32], step[32];
    format_latency(thr, sizeof(thr), p99_max_us);
    if (increment > 0)
        snprintf(step, sizeof(step), "+%d", increment);
    else
        snprintf(step, sizeof(step), "x%g", factor);
    printf("  Ramp:      from %d connection%s, %s per step, while p99 stays within %s\n",
           start, plural((uint64_t)start), step, thr);
}

void ramp_print_header(FILE *out)
{
    fprintf(out, "  %8s  %9s  %8s  %8s  %8s  %8s\n",
            "Conns", "Req/s", "p50", "p90", "p99", "p99.9");
    fflush(out);
}

void ramp_print_step(FILE *out, const ramp_step_t *st, const uint64_t p99_max_us,
                     const int again)
{
    char rps[32], p50[32], p90[32], p99[32], p999[32];
    format_count(rps, sizeof(rps),
                 st->elapsed_sec > 0 ? (uint64_t)(st->responses / st->elapsed_sec) : 0);
    format_latency(p50,  sizeof(p50),  st->p50_us);
    format_latency(p90,  sizeof(p90),  st->p90_us);
    format_latency(p99,  sizeof(p99),  st->p99_us);
    format_latency(p999, sizeof(p999), st->p999_us);
    fprintf(out, "  %8d  %9s  %8s  %8s  %8s  %8s",
            st->connections, rps, p50, p90, p99, p999);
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

void ramp_print_result(const ramp_result_t *r)
{
    char thr[32];
    format_latency(thr, sizeof(thr), r->p99_max_us);

    printf("  Ramp:       held p99 within %s ", thr);
    if (r->best >= 0) {
        const ramp_step_t *b = &r->steps[r->best];
        char p99[32];
        format_latency(p99, sizeof(p99), b->p99_us);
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
        ramp_describe(why, sizeof(why), last, r->p99_max_us);
        printf("; at %d, %s\n", last->connections, why);
    }
}

static void ramp_print_json(const ramp_result_t *r)
{
    printf(",\n  \"ramp\": {\n");
    printf("    \"p99_max_us\": %lu,\n", r->p99_max_us);
    printf("    \"max_connections\": %d,\n",
           r->best >= 0 ? r->steps[r->best].connections : 0);
    printf("    \"stopped\": \"%s\",\n", ramp_verdict_name(r->stop));
    printf("    \"best\": %d,\n", r->best);
    printf("    \"steps\": [");
    for (int i = 0; i < r->num_steps; i++) {
        const ramp_step_t *st = &r->steps[i];
        const double rps = st->elapsed_sec > 0 ? st->responses / st->elapsed_sec : 0;
        printf("%s\n      {\"connections\": %d, \"set_up\": %d, \"active\": %lu, "
               "\"elapsed_sec\": %.3f, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, "
               "\"p999\": %lu, \"samples\": %lu}, "
               "\"errors\": %lu, \"unexpected\": %lu, \"silent\": %lu, \"dead\": %lu, "
               "\"dropped\": %lu, "
               "\"retry\": %s, \"pass\": %s",
               i ? "," : "", st->connections, st->set_up, st->active,
               st->elapsed_sec, st->responses, rps,
               st->p50_us, st->p90_us, st->p99_us, st->p999_us, st->samples,
               st->errors, st->unexpected, st->silent, st->dead, st->dropped,
               st->retry ? "true" : "false",
               st->verdict == RAMP_OK ? "true" : "false");
        if (st->verdict != RAMP_OK)
            printf(", \"fail\": \"%s\"", ramp_verdict_name(st->verdict));
        printf("}");
    }
    printf("\n    ]\n  }");
}

/* ── --ramp-up and --idle ──────────────────────────────────────────── */

void idle_age_record(idle_stats_t *s, const uint64_t age_us)
{
    if (!s->age_count || age_us < s->age_min_us) s->age_min_us = age_us;
    if (!s->age_count || age_us > s->age_max_us) s->age_max_us = age_us;
    s->age_count++;
    const uint64_t bucket = age_us / IDLE_AGE_STEP_US;
    if (bucket < IDLE_AGE_BUCKETS) s->age_hist[bucket]++;
    else                           s->age_overflow++;
}

/* The age under which pct of the closes fell, within 100 ms. */
uint64_t idle_age_percentile(const idle_stats_t *s, const double pct)
{
    if (!s->age_count) return 0;
    const uint64_t target = (uint64_t)(s->age_count * pct);
    uint64_t cumulative = 0;
    for (int i = 0; i < IDLE_AGE_BUCKETS; i++) {
        cumulative += s->age_hist[i];
        if (cumulative > target) {
            uint64_t us = (uint64_t)i * IDLE_AGE_STEP_US + IDLE_AGE_STEP_US / 2;
            if (us < s->age_min_us) us = s->age_min_us;
            if (us > s->age_max_us) us = s->age_max_us;
            return us;
        }
    }
    return s->age_max_us;
}

void idle_stats_merge(idle_stats_t *dst, const idle_stats_t *src)
{
    dst->c.opened         += src->c.opened;
    dst->c.answered       += src->c.answered;
    dst->c.open_now       += src->c.open_now;
    dst->c.closed         += src->c.closed;
    dst->c.failed         += src->c.failed;
    dst->c.connect_errors += src->c.connect_errors;
    dst->c.read_errors    += src->c.read_errors;
    dst->c.bad_status     += src->c.bad_status;
    dst->c.unsolicited    += src->c.unsolicited;
    if (src->age_count) {
        if (!dst->age_count || src->age_min_us < dst->age_min_us)
            dst->age_min_us = src->age_min_us;
        if (!dst->age_count || src->age_max_us > dst->age_max_us)
            dst->age_max_us = src->age_max_us;
        dst->age_count += src->age_count;
    }
    for (int i = 0; i < IDLE_AGE_BUCKETS; i++)
        dst->age_hist[i] += src->age_hist[i];
    dst->age_overflow += src->age_overflow;
    hist_merge(&dst->first, &src->first);
}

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

void timeline_print_header(FILE *out, const int has_idle)
{
    if (has_idle)
        fprintf(out, "  %7s  %8s  %8s  %8s  %8s  %9s  %8s  %8s  %8s\n",
                "Time", "Active", "Idle", "Opened", "Closed", "Req/s", "p50", "p99", "p99.9");
    else
        fprintf(out, "  %7s  %8s  %9s  %8s  %8s  %8s\n",
                "Time", "Active", "Req/s", "p50", "p99", "p99.9");
    fflush(out);
}

void timeline_print_row(FILE *out, const timeline_row_t *r, const int has_idle)
{
    char time[32], active[32], idle[32], opened[32], closed[32];
    char rps[32], p50[32], p99[32], p999[32];
    snprintf(time, sizeof(time), "%.1fs", r->t);
    format_count(active, sizeof(active), r->open_active);
    format_count(rps, sizeof(rps), (uint64_t)r->rps);
    format_latency(p50,  sizeof(p50),  r->p50_us);
    format_latency(p99,  sizeof(p99),  r->p99_us);
    format_latency(p999, sizeof(p999), r->p999_us);
    if (has_idle) {
        format_count(idle,   sizeof(idle),   r->open_idle);
        format_count(opened, sizeof(opened), r->opened);
        format_count(closed, sizeof(closed), r->closed);
        fprintf(out, "  %7s  %8s  %8s  %8s  %8s  %9s  %8s  %8s  %8s",
                time, active, idle, opened, closed, rps, p50, p99, p999);
        if (r->failed)
            fprintf(out, "   %lu failed", r->failed);
    } else {
        fprintf(out, "  %7s  %8s  %9s  %8s  %8s  %8s",
                time, active, rps, p50, p99, p999);
    }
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

static void timeline_print_json(const timeline_t *t)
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

/* ── --skew ────────────────────────────────────────────────────────── */

void skew_print_plan(const double share_pct, const int keep, const int active,
                     const int cost, const int settle_sec, const char *server_cpus)
{
    if (cost) {
        printf("  Skew:      a window with %d connections on the second request, spread over "
               "the server's CPUs; then %d connections on ", active, active);
        if (keep > 0)
            printf("%d of its CPUs", keep);
        else
            printf("the %g%% of its CPUs left", 100.0 - share_pct);
        printf(" take it and every other one the first, and %ds later the window again\n",
               settle_sec);
    } else if (keep > 0)
        printf("  Skew:      a window with every connection busy, then the connections of all "
               "but %d of the server's CPUs go quiet, and %ds later the window again\n",
               keep, settle_sec);
    else
        printf("  Skew:      a window with every connection busy, then the connections of "
               "%g%% of the server's CPUs go quiet, and %ds later the window again\n",
               share_pct, settle_sec);
    if (active > 0 && !cost)
        printf("             %d connections stay busy, spread over the CPUs that keep their load\n",
               active);
    if (server_cpus)
        printf("             the server's CPUs: %s (readings that name others are left out)\n",
               server_cpus);
}

/* --skew-cost: one request's line, both windows */
static void skew_print_tpl(const char *name, const skew_tpl_t *even, const skew_tpl_t *skewed)
{
    char a[32], b[32];
    format_latency(a, sizeof(a), even->p99_us);
    format_latency(b, sizeof(b), skewed->p99_us);
    printf("              %s even %.2f of its rate (p99 %s), skewed %.2f (p99 %s)\n",
           name, even->ratio, a, skewed->ratio, b);
}

void skew_print_result(const skew_result_t *r)
{
    char even[32], p99[32];
    format_count(even, sizeof(even), (uint64_t)r->even_rps);
    format_latency(p99, sizeof(p99), r->even_p99_us);
    if (r->cost) {
        printf("  Skew:       %d of %d connections, on %d of %d server CPUs, took the second "
               "request", r->conns_switched, r->conns, r->cpus_switched, r->cpus);
        if (r->conns_unplaced)
            printf(" (%d not placed, kept on the first)", r->conns_unplaced);
        printf("\n              CPU readings agree %.0f%%; %lu connection%s closed by the server\n",
               100.0 * r->agreement, r->busy_closed, plural(r->busy_closed));
        printf("              even %s req/s (p99 %s), skewed %.2f of it\n", even, p99, r->ratio);
        skew_print_tpl("first request: ", &r->even_tpl[0], &r->skewed_tpl[0]);
        skew_print_tpl("second request:", &r->even_tpl[1], &r->skewed_tpl[1]);
        return;
    }
    printf("  Skew:       %d of %d server CPUs quiet: %d of %d connections",
           r->cpus_quiet, r->cpus, r->conns_quiet, r->conns);
    if (r->conns_unplaced)
        printf(" (%d of them not placed)", r->conns_unplaced);
    printf("\n              CPU readings agree %.0f%%; %lu quiet connection%s closed by "
           "the server", 100.0 * r->agreement, r->quiet_closed, plural(r->quiet_closed));
    if (r->busy_closed)
        printf(", and %lu busy one%s, not reopened", r->busy_closed, plural(r->busy_closed));
    printf("\n");
    printf("              even %s req/s (p99 %s), skewed %.2f of it\n", even, p99, r->ratio);
}

static void skew_print_json(const skew_result_t *r)
{
    printf(",\n  \"skew\": {");
    if (r->keep > 0)
        printf("\"keep\": %d, ", r->keep);
    else
        printf("\"share_pct\": %g, ", r->share_pct);
    if (r->active > 0)
        printf("\"active\": %d, ", r->active);
    printf("\"settle_sec\": %d, \"looks\": %d, ", r->settle_sec, r->looks);
    if (r->server_cpus)
        printf("\"server_cpus\": \"%s\", ", r->server_cpus);
    printf("\"agreement\": %.4f, \"cpus\": %d, \"cpus_quiet\": %d, \"connections\": %d, "
           "\"connections_quiet\": %d, \"connections_unplaced\": %d, "
           "\"quiet_closed_by_server\": %lu, \"busy_closed_by_server\": %lu,\n"
           "    \"even\": {\"sec\": %.3f, \"rps\": %.2f, \"p50_us\": %lu, \"p99_us\": %lu}, "
           "\"ratio\": %.4f",
           r->agreement, r->cpus, r->cpus_quiet,
           r->conns, r->conns_quiet, r->conns_unplaced, r->quiet_closed, r->busy_closed,
           r->even_sec, r->even_rps, r->even_p50_us, r->even_p99_us, r->ratio);
    if (r->cost) {
        /* --skew-cost: what took the second request, and each request in
           either window */
        printf(",\n    \"cost\": {\"cpus_switched\": %d, \"connections_switched\": %d",
               r->cpus_switched, r->conns_switched);
        for (int w = 0; w < 2; w++) {
            const skew_tpl_t *t = w ? r->skewed_tpl : r->even_tpl;
            printf(",\n      \"%s\": [", w ? "skewed" : "even");
            for (int k = 0; k < 2; k++)
                printf("%s{\"responses\": %lu, \"ratio\": %.4f, \"p50_us\": %lu, "
                       "\"p99_us\": %lu, \"p999_us\": %lu}",
                       k ? ", " : "", t[k].responses, t[k].ratio, t[k].p50_us, t[k].p99_us,
                       t[k].p999_us);
            printf("]");
        }
        printf("}");
    }
    printf("}");
}

/* ── --session-rate ────────────────────────────────────────────────── */

void sess_stats_merge(sess_stats_t *dst, const sess_stats_t *src, const int later)
{
    dst->arrivals  += src->arrivals;
    dst->dropped   += src->dropped;
    dst->completed += src->completed;
    dst->failed    += src->failed;
    dst->retried   += src->retried;
    if (later) {
        dst->open   = src->open;
        dst->silent = src->silent;
        if (src->open_max > dst->open_max)
            dst->open_max = src->open_max;
    } else {
        /* each thread's own peak: together, at most what was open at once */
        dst->open     += src->open;
        dst->open_max += src->open_max;
        dst->silent   += src->silent;
    }
    hist_merge(&dst->connect, &src->connect);
}

/* Why a window failed, in words */
static void sess_describe(char *buf, const size_t sz, const sess_step_t *st,
                          const uint64_t p99_max_us)
{
    char thr[32];
    format_latency(thr, sizeof(thr), p99_max_us);
    switch (st->verdict) {
    case RAMP_DROPPED:
        snprintf(buf, sz, "%lu session%s found no free slot (-c)", st->dropped, plural(st->dropped));
        break;
    case RAMP_RESPONSES:
        snprintf(buf, sz, "no responses");
        break;
    case RAMP_SILENT:
        snprintf(buf, sz, "%lu session%s got no response all window", st->silent, plural(st->silent));
        break;
    case RAMP_STATUS:
        snprintf(buf, sz, "%lu response%s with an unexpected status",
                 st->unexpected, plural(st->unexpected));
        break;
    case RAMP_ERRORS: {
        const uint64_t n = st->connect_errors + st->read_errors;
        snprintf(buf, sz, "%lu error%s", n, plural(n));
        break;
    }
    case RAMP_P99:
        snprintf(buf, sz, "p99 over %s", thr);
        break;
    default:
        buf[0] = '\0';
    }
}

void sess_print_plan(const sess_plan_t *p, const char *requests, const char *think,
                     const char *mix)
{
    printf("  Sessions:  ");
    for (int i = 0; i < p->num_rates; i++)
        printf("%s%d", i ? ", " : "", p->rates[i]);
    if (p->settle_sec > 0)
        printf(" new a second, each step %ds to settle, then a %ds window\n",
               p->settle_sec, p->window_sec);
    else
        printf(" new a second, each step a %ds window\n", p->window_sec);
    printf("             requests %s; think %s; mix %s\n", requests, think ? think : "0",
           mix ? mix : "even");
    if (p->p99_us) {
        char thr[32];
        format_latency(thr, sizeof(thr), p->p99_us);
        printf("             a window fails on p99 over %s, as on drops, errors and silent sessions\n",
               thr);
    }
}

void sess_print_header(FILE *out, const int num_templates)
{
    fprintf(out, "  %4s  %8s  %8s  %9s  %8s  %8s  %8s  %8s%s\n",
            "Step", "Rate", "Open", "Req/s", "p50", "p90", "p99", "p99.9",
            num_templates > 1 ? "  p99 by template" : "");
    fflush(out);
}

void sess_print_step(FILE *out, const sess_step_t *st, const uint64_t p99_max_us, const int again)
{
    char open[32], rps[32], p50[32], p90[32], p99[32], p999[32];
    format_count(open, sizeof(open), st->open);
    format_count(rps, sizeof(rps),
                 st->elapsed_sec > 0 ? (uint64_t)(st->responses / st->elapsed_sec) : 0);
    format_latency(p50,  sizeof(p50),  st->p50_us);
    format_latency(p90,  sizeof(p90),  st->p90_us);
    format_latency(p99,  sizeof(p99),  st->p99_us);
    format_latency(p999, sizeof(p999), st->p999_us);
    fprintf(out, "  %4d  %8d  %8s  %9s  %8s  %8s  %8s  %8s",
            st->step, st->rate, open, rps, p50, p90, p99, p999);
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

void sess_print_row(FILE *out, const sess_row_t *r)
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

void sess_print_result(const sess_result_t *r)
{
    printf("  Sessions:   ");
    if (r->best >= 0) {
        const sess_step_t *b = &r->steps[r->best];
        char p99[32];
        format_latency(p99, sizeof(p99), b->p99_us);
        printf("%s %d new a second (step %d, p99 %s)",
               r->stop == RAMP_END ? "every step passed, up to" : "passed up to",
               b->rate, b->step, p99);
    } else {
        printf("passed at no step");
    }
    const sess_step_t *last = r->num_steps > 0 ? &r->steps[r->num_steps - 1] : NULL;
    if (r->stop == RAMP_END) {
        printf("\n");
    } else if (r->stop == RAMP_INTERRUPTED || !last) {
        printf("; interrupted\n");
    } else {
        char why[128];
        sess_describe(why, sizeof(why), last, r->plan->p99_us);
        printf("; at %d, %s\n", last->rate, why);
    }
}

static void sess_print_json(const sess_result_t *r)
{
    const sess_plan_t *p = r->plan;
    printf(",\n  \"sessions\": {\n    \"rates\": [");
    for (int i = 0; i < p->num_rates; i++)
        printf("%s%d", i ? ", " : "", p->rates[i]);
    printf("], \"settle_sec\": %d, \"window_sec\": %d,\n    \"requests\": [",
           p->settle_sec, p->window_sec);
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
    printf("], \"max_open\": %d, \"p99_max_us\": ", p->max_open);
    if (p->p99_us)
        printf("%lu", p->p99_us);
    else
        printf("null");
    printf(",\n    \"stopped\": \"%s\", \"max_rate\": %d, \"best\": %d,\n    \"steps\": [",
           ramp_verdict_name(r->stop), r->best >= 0 ? r->steps[r->best].rate : 0, r->best);
    for (int i = 0; i < r->num_steps; i++) {
        const sess_step_t *st = &r->steps[i];
        printf("%s\n      {\"step\": %d, \"rate\": %d, \"retry\": %s, \"elapsed_sec\": %.3f, "
               "\"arrivals\": %lu, \"dropped\": %lu, \"completed\": %lu, \"failed\": %lu, "
               "\"open\": %lu, \"open_max\": %lu, \"silent\": %lu, "
               "\"requests\": %lu, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, \"p999\": %lu, "
               "\"samples\": %lu}, "
               "\"connect_us\": {\"p50\": %lu, \"p99\": %lu, \"samples\": %lu}, "
               "\"per_template\": [",
               i ? "," : "", st->step, st->rate, st->retry ? "true" : "false", st->elapsed_sec,
               st->arrivals, st->dropped, st->completed, st->failed,
               st->open, st->open_max, st->silent,
               st->requests, st->responses,
               st->elapsed_sec > 0 ? st->responses / st->elapsed_sec : 0.0,
               st->p50_us, st->p90_us, st->p99_us, st->p999_us, st->samples,
               st->connect_p50_us, st->connect_p99_us, st->connect_samples);
        for (int t = 0; t < st->num_tpl; t++)
            printf("%s{\"responses\": %lu, \"latency_us\": {\"p50\": %lu, \"p99\": %lu, "
                   "\"p999\": %lu}}", t ? ", " : "", st->tpl[t].responses,
                   st->tpl[t].p50_us, st->tpl[t].p99_us, st->tpl[t].p999_us);
        printf("], \"reconnects\": %lu, \"retried\": %lu, "
               "\"errors\": {\"connect\": %lu, \"read\": %lu, \"timeout\": %lu}, "
               "\"status\": {\"2xx\": %lu, \"3xx\": %lu, \"4xx\": %lu, \"5xx\": %lu, "
               "\"other\": %lu}, \"pass\": %s, \"fail\": ",
               st->reconnects, st->retried, st->connect_errors, st->read_errors, st->timeouts,
               st->status_2xx, st->status_3xx, st->status_4xx, st->status_5xx, st->status_other,
               st->verdict == RAMP_OK ? "true" : "false");
        if (st->verdict == RAMP_OK)
            printf("null}");
        else
            printf("\"%s\"}", ramp_verdict_name(st->verdict));
    }
    printf("\n    ],\n    \"timeline\": [");
    for (int i = 0; i < r->num_rows; i++) {
        const sess_row_t *row = &r->rows[i];
        printf("%s\n      {\"t\": %.3f, \"step\": %d, \"open\": %lu, \"arrivals\": %lu, "
               "\"completed\": %lu, \"rps\": %.2f, \"p50_us\": %lu, \"p99_us\": %lu}",
               i ? "," : "", row->t, row->step, row->open, row->arrivals, row->completed,
               row->rps, row->p50_us, row->p99_us);
    }
    printf("\n    ]\n  }");
}
