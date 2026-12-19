#include "sessions.h"

#include <stdio.h>

#include "report.h"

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
    } else {
        dst->open   += src->open;
        dst->silent += src->silent;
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

void sess_print_json(const sess_result_t *r)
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
               "\"open\": %lu, \"silent\": %lu, "
               "\"requests\": %lu, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, \"p999\": %lu, "
               "\"samples\": %lu}, "
               "\"connect_us\": {\"p50\": %lu, \"p99\": %lu, \"samples\": %lu}, "
               "\"per_template\": [",
               i ? "," : "", st->step, st->rate, st->retry ? "true" : "false", st->elapsed_sec,
               st->arrivals, st->dropped, st->completed, st->failed,
               st->open, st->silent,
               st->requests, st->responses,
               st->elapsed_sec > 0 ? st->responses / st->elapsed_sec : 0.0,
               st->p50_us, st->p90_us, st->p99_us, st->p999_us, st->samples,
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
        const sess_row_t *row = &r->rows[i];
        printf("%s\n      {\"t\": %.3f, \"step\": %d, \"open\": %lu, \"arrivals\": %lu, "
               "\"completed\": %lu, \"rps\": %.2f, \"p50_us\": %lu, \"p99_us\": %lu}",
               i ? "," : "", row->t, row->step, row->open, row->arrivals, row->completed,
               row->rps, row->p50_us, row->p99_us);
    }
    printf("\n    ]\n  }");
}
