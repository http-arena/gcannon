#include "skew.h"

#include <stdio.h>

#include "report.h"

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

void skew_print_json(const skew_result_t *r)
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
