#include "stats.h"

#include <stdlib.h>
#include <string.h>

#include "xalloc.h"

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

/* The latency under which pct of the samples fell */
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

uint64_t stats_percentile(const worker_stats_t *s, double pct)
{
    return hist_percentile(&s->lat, pct);
}

void stats_record_latency(worker_stats_t *s, uint64_t latency_us)
{
    hist_record(&s->lat, latency_us);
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

    hist_merge(&dst->lat, &src->lat);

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

worker_stats_t *stats_new(const int num_templates)
{
    worker_stats_t *s = xcalloc(1, sizeof(*s));
    if (num_templates > 1) {
        s->tpl_latency = xcalloc(num_templates, sizeof(latency_hist_t));
        s->num_tpl_latency = num_templates;
    }
    return s;
}

void stats_free(worker_stats_t *s)
{
    if (s)
        free(s->tpl_latency);
    free(s);
}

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

window_figs_t stats_window(const worker_stats_t *s, const double sec)
{
    return (window_figs_t){
        .sec = sec, .responses = s->responses, .samples = s->lat.count,
        .p50_us = stats_percentile(s, 0.50), .p90_us = stats_percentile(s, 0.90),
        .p99_us = stats_percentile(s, 0.99), .p999_us = stats_percentile(s, 0.999),
    };
}
