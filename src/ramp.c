#include "ramp.h"

#include <stdio.h>

#include "report.h"

/* The word --json reports for a verdict */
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
    format_count(rps, sizeof(rps), (uint64_t)per_sec(st->responses, st->elapsed_sec));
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

void ramp_print_json(const ramp_result_t *r)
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
        printf("%s\n      {\"connections\": %d, \"set_up\": %d, \"active\": %lu, "
               "\"elapsed_sec\": %.3f, \"responses\": %lu, \"rps\": %.2f, "
               "\"latency_us\": {\"p50\": %lu, \"p90\": %lu, \"p99\": %lu, "
               "\"p999\": %lu, \"samples\": %lu}, "
               "\"errors\": %lu, \"unexpected\": %lu, \"silent\": %lu, \"dead\": %lu, "
               "\"dropped\": %lu, "
               "\"retry\": %s, \"pass\": %s",
               i ? "," : "", st->connections, st->set_up, st->active,
               st->elapsed_sec, st->responses, per_sec(st->responses, st->elapsed_sec),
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
