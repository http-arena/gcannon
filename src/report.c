#include "report.h"

#include <stdio.h>

#include "run.h"

void format_latency(char *buf, size_t sz, const uint64_t us)
{
    if (us < 1000)
        snprintf(buf, sz, "%luus", us);
    else if (us < 1000000)
        snprintf(buf, sz, "%.2fms", us / 1000.0);
    else
        snprintf(buf, sz, "%.2fs", us / 1000000.0);
}

void format_count(char *buf, size_t sz, uint64_t n)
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

void format_window(char col[5][32], const window_figs_t *w)
{
    format_count(col[0], 32, (uint64_t)per_sec(w->responses, w->sec));
    format_latency(col[1], 32, w->p50_us);
    format_latency(col[2], 32, w->p90_us);
    format_latency(col[3], 32, w->p99_us);
    format_latency(col[4], 32, w->p999_us);
}

/* "  <label>: a,b,c" */
static void print_counts(const char *label, const uint64_t *counts, const int n)
{
    printf("  %s: ", label);
    for (int i = 0; i < n; i++)
        printf("%s%lu", i ? "," : "", counts[i]);
    printf("\n");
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

    const uint64_t avg_us = s->lat.count ? s->lat.sum_us / s->lat.count : 0;
    format_latency(avg_buf, sizeof(avg_buf), avg_us);

    format_count(rps_buf, sizeof(rps_buf), (uint64_t)per_sec(s->responses, elapsed_sec));
    format_bytes(bw_buf, sizeof(bw_buf), per_sec(s->bytes_read, elapsed_sec));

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
           s->lat.count, s->responses,
           s->responses ? 100.0 * s->lat.count / s->responses : 0.0);
    if (s->lat.overflow)
        printf("  Latency overflow (>5s): %u\n", s->lat.overflow);
    if (s->reconnects)
        printf("  Reconnects: %lu\n", s->reconnects);
    if (s->connect_errors || s->read_errors || s->timeouts) {
        printf("  Errors: connect %lu, read %lu, timeout %lu\n",
               s->connect_errors, s->read_errors, s->timeouts);
    }

    /* Past MAX_TRACKED_TEMPLATES the run is one workload over many bodies,
       and nothing is counted per template */
    if (num_templates > 1 && num_templates <= MAX_TRACKED_TEMPLATES) {
        print_counts("Per-template", s->tpl_responses, num_templates);
        print_counts("Per-template-ok", s->tpl_responses_2xx, num_templates);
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
            format_latency(a,    sizeof(a),    h->sum_us / h->count);
            format_latency(p5,   sizeof(p5),   hist_percentile(h, 0.50));
            format_latency(p9,   sizeof(p9),   hist_percentile(h, 0.90));
            format_latency(p99b, sizeof(p99b), hist_percentile(h, 0.99));
            format_latency(p999b,sizeof(p999b),hist_percentile(h, 0.999));
            printf("    #%-3d %8s  %8s  %8s  %8s  %8s\n",
                   i, a, p5, p9, p99b, p999b);
        }
    }
}

void report_json(const run_t *r)
{
    const options_t *o = r->o;
    const worker_stats_t *s = &r->total;
    const double elapsed_sec = r->elapsed, target_rate = r->rate;
    char target[sizeof(o->host) + 16 + sizeof(o->path)];
    if (o->port == 80)
        snprintf(target, sizeof(target), "%s%s", o->host, o->path);
    else
        snprintf(target, sizeof(target), "%s:%d%s", o->host, o->port, o->path);
    target[511] = '\0';   /* the most it has ever been */
    const uint64_t avg_us = s->lat.count
                            ? s->lat.sum_us / s->lat.count : 0;
    const double rps = per_sec(s->responses, elapsed_sec);
    const double bw = per_sec(s->bytes_read, elapsed_sec);

    printf("{\n");
    printf("  \"version\": \"%s\",\n", GCANNON_VERSION);
    printf("  \"target\": \"%s\",\n", target);
    printf("  \"mode\": \"%s\",\n", o->ws_mode ? "websocket" : "http");
    printf("  \"connections\": %d,\n", r->conns);
    printf("  \"threads\": %d,\n", o->num_threads);
    printf("  \"pipeline_depth\": %d,\n", o->pipeline_depth);
    printf("  \"duration_sec\": %d,\n", o->duration_sec);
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
    printf("    \"samples\": %lu\n", s->lat.count);
    printf("  },\n");

    if (o->ws_mode) {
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

    if (r->num_templates > 1 && r->num_templates <= MAX_TRACKED_TEMPLATES) {
        printf(",\n  \"per_template\": [");
        for (int i = 0; i < r->num_templates; i++) {
            printf("%s\n    {\"responses\": %lu, \"2xx\": %lu", i ? "," : "",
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
        if (o->no_catch_up)
            printf("    \"skipped\": %lu,\n", s->paced_skipped);
        printf("    \"max_lag_us\": %lu\n", s->paced_lag_max_us);
        printf("  },\n");
        printf("  \"connections_active\": %lu", s->conns_active);
    }

    if (o->ramp.p99_us)
        ramp_print_json(r);
    if (o->skew_on)
        skew_print_json(r);
    if (o->sess_on)
        sess_print_json(r);

    printf("\n}\n");
}

void stats_print_rate(const worker_stats_t *s, double elapsed_sec,
                      double target_rate, int num_connections, int no_catch_up)
{
    const double rps = per_sec(s->responses, elapsed_sec);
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
