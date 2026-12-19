#include "stats.h"

#include <stdio.h>
#include <stdlib.h>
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

/* The latency under which pct of count samples fell. A worker_stats_t holds
   the two tiers itself rather than in a latency_hist_t, so both kinds pass
   theirs in. */
static uint64_t tiers_percentile(const uint32_t *tier1, const uint32_t *tier2,
                                 const uint64_t count, const double pct)
{
    if (count == 0) return 0;

    const uint64_t target = (uint64_t)(count * pct);
    uint64_t cumulative = 0;

    for (int i = 0; i < TIER1_BUCKETS; i++) {
        cumulative += tier1[i];
        if (cumulative > target)
            return (uint64_t)i;
    }
    for (int i = 0; i < TIER2_BUCKETS; i++) {
        cumulative += tier2[i];
        if (cumulative > target)
            return TIER1_MAX_US + (uint64_t)i * TIER2_STEP_US;
    }
    return TIER2_MAX_US;
}

uint64_t hist_percentile(const latency_hist_t *h, double pct)
{
    return tiers_percentile(h->tier1, h->tier2, h->count, pct);
}

uint64_t stats_percentile(const worker_stats_t *s, double pct)
{
    return tiers_percentile(s->tier1, s->tier2, s->latency_count, pct);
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

worker_stats_t *stats_new(const int num_templates)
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
