#include "skew.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>

#include "report.h"
#include "run.h"

void skew_print_plan(const run_t *r)
{
    const options_t *o = r->o;
    const int active = o->skew_active, keep = o->skew_keep, settle_sec = o->skew_settle_sec;
    if (o->skew_cost) {
        printf("  Skew:      a window with %d connections on the second request, spread over "
               "the server's CPUs; then %d connections on ", active, active);
        if (keep > 0)
            printf("%d of its CPUs", keep);
        else
            printf("the %g%% of its CPUs left", 100.0 - o->skew_pct);
        printf(" take it and every other one the first, and %ds later the window again\n",
               settle_sec);
    } else if (keep > 0)
        printf("  Skew:      a window with every connection busy, then the connections of all "
               "but %d of the server's CPUs go quiet, and %ds later the window again\n",
               keep, settle_sec);
    else
        printf("  Skew:      a window with every connection busy, then the connections of "
               "%g%% of the server's CPUs go quiet, and %ds later the window again\n",
               o->skew_pct, settle_sec);
    if (active > 0 && !o->skew_cost)
        printf("             %d connections stay busy, spread over the CPUs that keep their load\n",
               active);
    if (o->skew_cpus)
        printf("             the server's CPUs: %s (readings that name others are left out)\n",
               o->skew_cpus);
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

void skew_print_result(const run_t *run)
{
    const skew_result_t *r = &run->skew;
    char even[32], p99[32];
    format_count(even, sizeof(even), (uint64_t)r->even_rps);
    format_latency(p99, sizeof(p99), r->even_p99_us);
    if (run->o->skew_cost) {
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

void skew_print_json(const run_t *run)
{
    const skew_result_t *r = &run->skew;
    const options_t *o = run->o;
    printf(",\n  \"skew\": {");
    if (o->skew_keep > 0)
        printf("\"keep\": %d, ", o->skew_keep);
    else
        printf("\"share_pct\": %g, ", o->skew_pct);
    if (o->skew_active > 0)
        printf("\"active\": %d, ", o->skew_active);
    printf("\"settle_sec\": %d, \"looks\": %d, ", o->skew_settle_sec, r->looks);
    if (o->skew_cpus)
        printf("\"server_cpus\": \"%s\", ", o->skew_cpus);
    printf("\"agreement\": %.4f, \"cpus\": %d, \"cpus_quiet\": %d, \"connections\": %d, "
           "\"connections_quiet\": %d, \"connections_unplaced\": %d, "
           "\"quiet_closed_by_server\": %lu, \"busy_closed_by_server\": %lu,\n"
           "    \"even\": {\"sec\": %.3f, \"rps\": %.2f, \"p50_us\": %lu, \"p99_us\": %lu}, "
           "\"ratio\": %.4f",
           r->agreement, r->cpus, r->cpus_quiet,
           r->conns, r->conns_quiet, r->conns_unplaced, r->quiet_closed, r->busy_closed,
           r->even_sec, r->even_rps, r->even_p50_us, r->even_p99_us, r->ratio);
    if (o->skew_cost) {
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

/* The core cpu is on, as the lowest CPU among its SMT siblings; cpu itself if
   sysfs doesn't say */
static int core_of(const int cpu)
{
    char path[96];
    snprintf(path, sizeof(path),
             "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    int first = cpu;
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &first) != 1 || first < 0 || first >= SKEW_CPUS)
            first = cpu;
        fclose(f);
    }
    return first;
}

/* The CPU a connection's readings name most often (the lowest on a tie), with
   how many name it (hits) and how many it has (valid); -1 if it has none, or
   was reopened between them. With --skew-cpus, a reading that names another
   CPU than the server's is left out. */
static int skew_mode(const int16_t *row, const uint8_t *server_cpus, int *hits, int *valid)
{
    int mode = -1;
    *hits = *valid = 0;
    for (int k = 0; k < SKEW_LOOKS; k++) {
        if (row[k] == -2) {
            *hits = *valid = 0;
            return -1;
        }
        if (row[k] < 0 || (server_cpus && (row[k] >= SKEW_CPUS || !server_cpus[row[k]])))
            continue;
        (*valid)++;
        int n = 0;
        for (int j = 0; j < SKEW_LOOKS; j++)
            n += row[j] == row[k];
        if (n > *hits || (n == *hits && row[k] < mode)) {
            *hits = n;
            mode = row[k];
        }
    }
    return mode;
}

static int cmp_int(const void *a, const void *b)
{
    const int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

/* A server CPU and the connections placed on it: most first, then CPU order */
typedef struct { int cpu, conns; } cpu_conns_t;

static int cmp_conns_desc(const void *a, const void *b)
{
    const cpu_conns_t *x = a, *y = b;
    if (x->conns != y->conns)
        return x->conns > y->conns ? -1 : 1;
    return (x->cpu > y->cpu) - (x->cpu < y->cpu);
}

/* --skew-cost: request t's figures from one window's stats, against what the
   window offered it */
static void skew_tpl_fill(skew_tpl_t *out, const worker_stats_t *s, const int t,
                          const double offered)
{
    out->responses = s->tpl_responses[t];
    out->ratio = offered > 0 ? (double)s->tpl_responses[t] / offered : 0;
    if (s->tpl_latency && t < s->num_tpl_latency && s->tpl_latency[t].count) {
        out->p50_us  = hist_percentile(&s->tpl_latency[t], 0.50);
        out->p99_us  = hist_percentile(&s->tpl_latency[t], 0.99);
        out->p999_us = hist_percentile(&s->tpl_latency[t], 0.999);
    }
}

/* --skew, once the warmup and --settle are over. First a window of -d with
 * every connection busy, the even one. Then SKEW_LOOKS readings of the CPU that
 * last answered each connection, a couple of its response times apart, and
 * each connection is placed on the CPU its readings name most often: the server
 * thread that writes its responses runs there. A connection's thread never
 * changes, so connections served by one thread are placed together however
 * that thread moves between CPUs, as long as it mostly stays put; a server that
 * hands requests to any thread scatters its connections at random.
 *
 * Then share_pct of those CPUs, whole ones, go quiet (with --skew-keep, all but
 * that many): their connections stop sending and stay open. The CPUs that keep their load are spread over as many
 * cores as there are, so that a server pinned to its CPUs loses what one the
 * scheduler places would. A CPU with under a quarter of the median CPU's
 * connections is no CPU of the server's, but a stray reading. Only connections
 * placed on a CPU that keeps its load stay busy: those on a stray CPU, with no
 * reading, or reopened in between go quiet too, so every server keeps the
 * same share of its connections busy, wherever its readings fall. With
 * --skew-active, exactly that many of them stay busy, as evenly as they can
 * over the CPUs that keep their load, picked in a shuffled order so that they
 * are spread over gcannon's threads and not its first connections. The run
 * fails when those CPUs hold fewer.
 *
 * --skew-cost quiets nothing: the --skew-active busy ones take the second
 * request and every other connection the first, so the work stays the same and
 * only where it lands changes. Its readings run in a closed loop, which keeps
 * a server's threads on their CPUs where the --rate pace would let them roam.
 *
 * Then settle_sec, for the server to do whatever it does about it, and the
 * caller measures the skewed window. Returns 0, or -1 when Ctrl-C came, or the
 * even window had no responses, or no reading placed a connection anywhere. */
int run_skew(run_t *r)
{
    thread_ctx_t *ctxs = r->ctxs;
    const int num_threads = r->o->num_threads, window_sec = r->o->duration_sec;
    const options_t *o = r->o;
    const uint8_t *server_cpus = o->skew_cpus ? o->skew_mask : NULL;
    skew_result_t *res = &r->skew;
    /* --skew-cost compares the two requests: keep their histograms too */
    worker_stats_t *even = stats_new(o->skew_cost ? ctxs[0].worker.stats.num_tpl_latency : 0);
    ctl_all(ctxs, num_threads, CTL_RESET);
    struct timespec opened;
    clock_gettime(CLOCK_MONOTONIC, &opened);
    fprintf(stderr, "gcannon: even window open\n");
    sleep_running(window_sec * 1000L);
    if (g_running)
        ctl_all(ctxs, num_threads, CTL_SNAPSHOT);
    if (!g_running) {
        stats_free(even);
        return -1;
    }
    fprintf(stderr, "gcannon: even window closed\n");

    for (int i = 0; i < num_threads; i++)
        stats_merge(even, ctxs[i].worker.snap);
    res->even_sec = snap_elapsed(ctxs, num_threads, &opened);
    res->even_rps = res->even_sec > 0 ? even->responses / res->even_sec : 0;
    res->even_p50_us = stats_percentile(even, 0.50);
    res->even_p99_us = stats_percentile(even, 0.99);
    const int conns = o->num_connections;
    if (o->skew_cost) {
        /* Until the skew, --skew-active connections send the second request */
        const double each = res->even_sec * 1e9 / (double)o->interval_ns;
        skew_tpl_fill(&res->even_tpl[0], even, 0, (conns - o->skew_active) * each);
        skew_tpl_fill(&res->even_tpl[1], even, 1, o->skew_active * each);
    }
    const uint64_t answered = even->responses;
    stats_free(even);
    if (!answered) {
        fprintf(stderr, "Error: --skew: no responses in the even window\n");
        return -1;
    }

    /* The readings. A connection is answered every conns/rps seconds; two of
       those apart, it has had a response since the last, kept within 20 ms
       to 250 ms. */
    long gap_ms = (long)(2000.0 * conns / res->even_rps);
    if (gap_ms < 20)  gap_ms = 20;
    if (gap_ms > 250) gap_ms = 250;
    /* --skew-cost: the readings in a closed loop. The paced load leaves the
       server room to spare, and threads it hasn't pinned then move from CPU to
       CPU, so a reading would name no thread; busy, each stays put. A second
       of it first, for them to settle. */
    if (o->skew_cost) {
        fprintf(stderr, "gcannon: closed loop for the readings\n");
        ctl_all(ctxs, num_threads, CTL_BURST);
        sleep_running(1000);
    }
    for (int k = 0; k < SKEW_LOOKS && g_running; k++) {
        if (k) sleep_running(gap_ms);
        for (int i = 0; i < num_threads; i++)
            ctxs[i].worker.look_next = k;
        ctl_all(ctxs, num_threads, CTL_LOOK);
    }
    if (!g_running) return -1;
    res->looks = SKEW_LOOKS;
    res->conns = conns;

    /* Each connection's CPU, and each CPU's connections */
    int *count = xcalloc(SKEW_CPUS, sizeof(int));
    int *sizes = xcalloc(SKEW_CPUS, sizeof(int));
    uint8_t *server = xcalloc(SKEW_CPUS, 1), *keep = xcalloc(SKEW_CPUS, 1),
            *core_kept = xcalloc(SKEW_CPUS, 1);
    int16_t *place = xcalloc(conns, sizeof(*place));
    uint64_t hits_sum = 0, valid_sum = 0;
    for (int t = 0, j = 0; t < num_threads; t++) {
        const worker_t *w = &ctxs[t].worker;
        for (int i = 0; i < w->num_conns; i++, j++) {
            int hits, valid;
            int cpu = skew_mode(&w->look_cpu[(size_t)i * SKEW_LOOKS], server_cpus, &hits, &valid);
            if (cpu >= SKEW_CPUS) cpu = -1;   /* past what is counted: not placed */
            place[j] = (int16_t)cpu;
            if (cpu < 0) continue;
            count[cpu]++;
            hits_sum += hits;
            valid_sum += valid;
        }
    }
    res->agreement = valid_sum ? (double)hits_sum / valid_sum : 0;

    /* The server's CPUs: those with a quarter of the median CPU's connections */
    int n = 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (count[c]) sizes[n++] = count[c];
    qsort(sizes, n, sizeof(int), cmp_int);
    const int median = n ? sizes[n / 2] : 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (count[c] && 4 * count[c] >= median) {
            server[c] = 1;
            res->cpus++;
        }
    if (!res->cpus) {
        fprintf(stderr, "Error: --skew: no reading placed a connection on a CPU\n");
        free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
        return -1;
    }

    /* Those that keep their load: the ones holding the most connections, one
       per core first, then the rest of the cores' siblings if more are needed.
       Not the lowest-numbered: where a runtime spreads its work over its
       threads, the readings place connections unevenly, and those CPUs can
       hold fewer than --skew-active. */
    if (o->skew_keep > 0)
        res->cpus_quiet = res->cpus > o->skew_keep ? res->cpus - o->skew_keep : 0;
    else
        res->cpus_quiet = (int)(res->cpus * o->skew_pct / 100.0);
    cpu_conns_t *order = xcalloc(res->cpus, sizeof(*order));
    int ranked = 0;
    for (int c = 0; c < SKEW_CPUS; c++)
        if (server[c])
            order[ranked++] = (cpu_conns_t){ c, count[c] };
    qsort(order, ranked, sizeof(*order), cmp_conns_desc);
    int kept = 0, kept_cpu[SKEW_CPUS];
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < ranked && kept < res->cpus - res->cpus_quiet; k++) {
            const int c = order[k].cpu;
            if (keep[c]) continue;
            const int core = core_of(c);
            if (pass == 0 && core_kept[core]) continue;
            core_kept[core] = 1;
            keep[c] = 1;
            kept_cpu[kept++] = c;
        }
    free(order);

    /* --skew-active: each CPU kept takes its even share of the busy ones, as
       far as it holds them, and those with more make up what others lack */
    int *quota = xcalloc(SKEW_CPUS, sizeof(int));
    if (o->skew_active > 0) {
        int left = o->skew_active;
        for (int k = 0; k < kept; k++) {
            const int c = kept_cpu[k];
            const int want = o->skew_active / kept + (k < o->skew_active % kept);
            quota[c] = want < count[c] ? want : count[c];
            left -= quota[c];
        }
        for (int k = 0; k < kept && left > 0; k++) {
            const int c = kept_cpu[k];
            const int more = count[c] - quota[c] < left ? count[c] - quota[c] : left;
            quota[c] += more;
            left -= more;
        }
        if (left > 0) {
            int held = 0;
            for (int k = 0; k < kept; k++)
                held += count[kept_cpu[k]];
            if (kept == 1)
                fprintf(stderr, "Error: --skew-active: the CPU that keeps its load holds %d "
                                "connections, fewer than %d\n", held, o->skew_active);
            else
                fprintf(stderr, "Error: --skew-active: the %d CPUs that keep their load hold %d "
                                "connections, fewer than %d\n", kept, held, o->skew_active);
            free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
            free(quota);
            return -1;
        }
    }

    /* Every connection, in a shuffled order (a fixed seed, so a run can be
       repeated), which --skew-active takes its busy ones from */
    int *ord_t = xcalloc(conns, sizeof(int)), *ord_i = xcalloc(conns, sizeof(int));
    for (int t = 0, j = 0; t < num_threads; t++)
        for (int i = 0; i < ctxs[t].worker.num_conns; i++, j++) {
            ord_t[j] = t;
            ord_i[j] = i;
        }
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    for (int j = conns - 1; j > 0; j--) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        const int r = (int)(rng % (uint64_t)(j + 1));
        const int st = ord_t[j], si = ord_i[j];
        ord_t[j] = ord_t[r]; ord_i[j] = ord_i[r];
        ord_t[r] = st;       ord_i[r] = si;
    }
    int *offset = xcalloc(num_threads, sizeof(int));
    for (int t = 1; t < num_threads; t++)
        offset[t] = offset[t - 1] + ctxs[t - 1].worker.num_conns;
    for (int j = 0; j < conns; j++) {
        worker_t *w = &ctxs[ord_t[j]].worker;
        const int i = ord_i[j];
        const int cpu = place[offset[ord_t[j]] + i];
        const int placed = cpu >= 0 && server[cpu];
        int busy = placed && keep[cpu];
        if (busy && o->skew_active > 0) {
            busy = quota[cpu] > 0;
            if (busy) quota[cpu]--;
        }
        w->quiet[i] = !busy;
        res->conns_unplaced += !placed;
    }
    free(ord_t); free(ord_i); free(offset); free(quota);
    ctl_all(ctxs, num_threads, o->skew_cost ? CTL_SWITCH | CTL_PACE : CTL_QUIET);
    /* A worker unmarks the ones it couldn't park (reopening just then) */
    for (int t = 0; t < num_threads; t++) {
        const worker_t *w = &ctxs[t].worker;
        for (int i = 0; i < w->num_conns; i++)
            res->conns_quiet += w->quiet[i];
    }
    free(count); free(sizes); free(server); free(keep); free(core_kept); free(place);
    if (!g_running) return -1;

    if (o->skew_cost) {
        /* Nothing went quiet: the ones left unmarked took the second request */
        res->conns_switched = conns - res->conns_quiet;
        res->cpus_switched  = res->cpus - res->cpus_quiet;
        res->conns_quiet = 0;
        res->cpus_quiet  = 0;
        fprintf(stderr, "gcannon: skew: %d connections on %d of %d server CPUs took the second "
                        "request, the other %d the first; settling for %ds\n",
                res->conns_switched, res->cpus_switched, res->cpus,
                conns - res->conns_switched, o->skew_settle_sec);
    } else {
        fprintf(stderr, "gcannon: skew: %d of %d server CPUs quiet, %d of %d connections; "
                        "settling for %ds\n",
                res->cpus_quiet, res->cpus, res->conns_quiet, conns, o->skew_settle_sec);
    }
    sleep_running(o->skew_settle_sec * 1000L);
    return g_running ? 0 : -1;
}

void skew_end(run_t *r)
{
    skew_result_t *skew = &r->skew;
    for (int i = 0; i < r->o->num_threads; i++) {
        skew->quiet_closed += r->ctxs[i].worker.quiet_closed;
        skew->busy_closed  += r->ctxs[i].worker.busy_closed;
    }
    if (skew->even_rps > 0 && r->elapsed > 0)
        skew->ratio = r->total.responses / r->elapsed / skew->even_rps;
    /* --skew-cost: nothing went quiet, so any connection the server closed was
       a busy one; and each request's share of what the window offered it */
    if (r->o->skew_cost) {
        skew->busy_closed += skew->quiet_closed;
        skew->quiet_closed = 0;
        const double each = r->elapsed * 1e9 / (double)r->o->interval_ns;
        skew_tpl_fill(&skew->skewed_tpl[0], &r->total, 0,
                      (skew->conns - skew->conns_switched) * each);
        skew_tpl_fill(&skew->skewed_tpl[1], &r->total, 1, skew->conns_switched * each);
    }
}
