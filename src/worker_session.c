#include "worker_internal.h"

#include <math.h>
#include <stdio.h>
#include <sys/prctl.h>

/* A session is one client on one connection. It connects when it arrives and
 * sends its first request at once; after each response it waits its think
 * time, then sends the next, one request in flight at a time. After its last
 * response it closes the connection (a FIN) and is gone, while others keep
 * arriving on their own. A server that closes the connection first, on a
 * keep-alive limit or an idle timeout, costs it a new connection made when its
 * next request is due, as a browser would make it. */

/* A uniform draw from [0, 1) */
static inline double draw_unit(uint64_t *s)
{
    return (double)(xorshift64(s) >> 11) * 0x1.0p-53;
}

/* An exponential gap with this mean, as between the arrivals of a Poisson
   process */
static uint64_t draw_exp(uint64_t *s, const double mean_ns)
{
    return mean_ns > 0 ? (uint64_t)(-log(1.0 - draw_unit(s)) * mean_ns) : 0;
}

/* How many requests a session sends: an entry of --session-requests by
   weight, then any count in its range alike */
static int draw_requests(const sess_plan_t *p, uint64_t *s)
{
    const double u = draw_unit(s);
    int i = 0;
    while (i < p->num_req - 1 && u >= p->req[i].cum)
        i++;
    return p->req[i].lo + (int)(xorshift64(s) % (uint64_t)(p->req[i].hi - p->req[i].lo + 1));
}

/* The template a session sends, by --session-mix's weights */
static int draw_template(const sess_plan_t *p, uint64_t *s)
{
    const double u = draw_unit(s);
    int i = 0;
    while (i < p->num_mix - 1 && u >= p->mix_cum[i])
        i++;
    return i;
}

/* A think time: an entry of --session-think by weight, then an exponential
   gap with its mean */
static uint64_t draw_think(const sess_plan_t *p, uint64_t *s)
{
    const double u = draw_unit(s);
    int i = 0;
    while (i < p->num_think - 1 && u >= p->think[i].cum)
        i++;
    return draw_exp(s, (double)p->think[i].mean_ns);
}

/* Every slot free, and nothing arriving until main's first CTL_STEP */
void sess_init(worker_t *w, const sess_plan_t *plan)
{
    w->sess_plan  = plan;
    w->window_ns  = (uint64_t)plan->window_sec * 1000000000ULL;
    w->sess       = calloc(w->num_conns, sizeof(*w->sess));
    w->sess_free  = malloc((size_t)w->num_conns * sizeof(*w->sess_free));
    w->sess_stats = calloc(1, sizeof(*w->sess_stats));
    w->sess_snap  = calloc(1, sizeof(*w->sess_snap));
    w->pace_cap   = w->num_conns + 64;   /* a session waits on one request at most */
    w->pace_heap  = malloc((size_t)w->pace_cap * sizeof(*w->pace_heap));
    if (!w->sess || !w->sess_free || !w->sess_stats || !w->sess_snap || !w->pace_heap) {
        fprintf(stderr, "[w%d] session slots: out of memory\n", w->id);
        exit(1);
    }
    for (int i = 0; i < w->num_conns; i++)
        w->sess_free[i] = w->num_conns - 1 - i;   /* slot 0 on top */
    w->sess_nfree = w->num_conns;
    /* --seed: the same arrivals, and the same sessions in them, on every run
       with the same -t */
    w->sess_rng = splitmix64((w->seed_set ? w->seed : now_ns()) ^
                             splitmix64((uint64_t)w->id + 1));
    if (!w->sess_rng) w->sess_rng = 1;
    /* Arrivals and think times are timed by the loop's wait, as --rate's
       sends are */
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
}

/* The session is over: its last response came, or it was given up. Its
   connection closes with a FIN (no SO_LINGER), and the slot is free. */
static void sess_end(worker_t *w, const int idx)
{
    gc_conn_t *c = &w->conns[idx];
    if (c->fd >= 0) {
        close_conn(w, c, idx);
        c->gen++;   /* what is still in flight for it is stale */
    }
    w->sess[idx].left = 0;
    w->sess_stats->open--;
    w->sess_free[w->sess_nfree++] = idx;
}

/* Open a connection for the slot's session: the next address in turn
   (--addr-span), a fresh parser. A session that can't get a socket is given
   up. */
static void sess_connect(worker_t *w, const int idx)
{
    gc_conn_t *c = &w->conns[idx];
    const int fd = create_connect_socket(0);
    if (fd < 0) {
        w->stats.connect_errors++;
        w->sess_stats->failed++;
        sess_end(w, idx);
        return;
    }
    c->fd = fd;
    c->gen++;
    c->state = CONN_CONNECTING;
    c->pace_pending = 0;
    w->sess[idx].close = 0;
    conn_dial(w, c, idx, &w->server_addrs[w->addr_next++ % w->num_addrs]);
}

/* Send the session's request, its latency counted from when it was due. One
   that comes due while the previous send is still going out follows it
   (pace_pending). */
static void sess_send(worker_t *w, gc_conn_t *c, const int idx)
{
    if (c->send_inflight) {
        c->pace_pending = 1;
        return;
    }
    fire_requests_at(w, c, idx, 1, c->due_ns);
}

/* A session arrives, due at `at`: it takes a free slot and connects, or is
   dropped when every slot of the thread is taken. What it is going to be is
   drawn either way, so that a seed gives the same sessions whatever is
   dropped. */
static void sess_arrive(worker_t *w, const uint64_t at)
{
    const int n = draw_requests(w->sess_plan, &w->sess_rng);
    const int tpl = draw_template(w->sess_plan, &w->sess_rng);
    /* scrambled: the thread's own state would replay its next draws */
    const uint64_t rng = splitmix64(xorshift64(&w->sess_rng));
    w->sess_stats->arrivals++;
    if (!w->sess_nfree) {
        w->sess_stats->dropped++;
        return;
    }
    const int idx = w->sess_free[--w->sess_nfree];
    gc_conn_t *c = &w->conns[idx];
    sess_slot_t *s = &w->sess[idx];
    s->left = n;
    s->retried = 0;
    s->first = 1;
    c->tpl_idx = tpl;
    c->stat_idx = tpl;   /* at most MAX_TRACKED_TEMPLATES (options.c refuses more) */
    c->rng_state = rng ? rng : 1;   /* its think times and placeholder values */
    c->due_ns = at;
    w->sess_stats->open++;
    sess_connect(w, idx);
}

/* The session's next request has come due. If the server has closed the
   connection meanwhile, a new one is made for it first. */
static void sess_due(worker_t *w, const int idx)
{
    gc_conn_t *c = &w->conns[idx];
    if (c->state == CONN_ACTIVE) {
        sess_send(w, c, idx);
        return;
    }
    w->stats.reconnects++;
    sess_connect(w, idx);
}

/* Send the session's request again, once, on a new connection, its latency
   still counted from when it was due */
static void sess_retry(worker_t *w, const int idx)
{
    w->sess[idx].retried = 1;
    w->sess_stats->retried++;
    w->stats.reconnects++;
    sess_connect(w, idx);
}

/* The connection is up (and over https keyed): receive, and send the request
   that is due. The session's first connection gives the connect time, from
   its arrival. */
__attribute__((noinline, cold))
void sess_ready(worker_t *w, gc_conn_t *c, const int idx)
{
    arm_recv_multishot(w, idx);
    c->state = CONN_ACTIVE;
    sess_slot_t *s = &w->sess[idx];
    if (s->first) {
        const uint64_t now = now_ns();
        s->first = 0;
        hist_record(&w->sess_stats->connect, now > c->due_ns ? (now - c->due_ns) / 1000 : 0);
    }
    sess_send(w, c, idx);
}

/* The session's connection failed, or the server closed it.
 *
 * Not up yet: the session could not connect (the caller counted the error)
 * and is given up. Between requests: the next one makes a new connection
 * when it is due, at once if it is due already, waiting behind a send that
 * will now never complete. With a request in flight of which nothing has come
 * back, an idempotent one is sent again at once on a new connection, as RFC
 * 9112 9.3.1 allows: once, and not once part of the response has come.
 * Otherwise the request is lost, a read error (read_error: the caller has
 * counted it already), and the session is given up. */
__attribute__((noinline, cold))
void sess_lost(worker_t *w, const int idx, const int read_error)
{
    gc_conn_t *c = &w->conns[idx];
    sess_slot_t *s = &w->sess[idx];
    const int up = c->state == CONN_ACTIVE;
    const int asked = c->pipeline_inflight > 0;
    const int begun = c->parser.state != 0 || c->parser.header_buf_len > 0;
    close_conn(w, c, idx);
    c->gen++;
    if (up && !asked) {
        if (c->pace_pending)
            sess_due(w, idx);
        return;
    }
    if (up && !begun && !s->retried && w->templates[c->tpl_idx].idempotent) {
        sess_retry(w, idx);
        return;
    }
    if (up && !read_error)
        w->stats.read_errors++;
    w->sess_stats->failed++;
    sess_end(w, idx);
}

/* A response answered the session's request. After its last the session is
   over; otherwise the next request is due a think time from now, on this
   connection unless the server said it would close it. */
static void sess_answered(worker_t *w, gc_conn_t *c, const int idx)
{
    sess_slot_t *s = &w->sess[idx];
    s->retried = 0;
    if (--s->left <= 0) {
        w->sess_stats->completed++;
        sess_end(w, idx);
        return;
    }
    if (s->close) {
        close_conn(w, c, idx);
        c->gen++;
    }
    const uint64_t now = now_ns();
    c->due_ns = now + draw_think(w->sess_plan, &c->rng_state);
    if (c->due_ns <= now)
        sess_due(w, idx);
    else
        pace_push(w, c->due_ns, idx, c->gen);
}

/* What a receive on a session's connection brought */
static void sess_recv(worker_t *w, gc_conn_t *c, const int idx,
                      const struct io_uring_cqe *cqe)
{
    const int res        = cqe->res;
    const int has_buffer = (cqe->flags & IORING_CQE_F_BUFFER) != 0;
    const int has_more   = (cqe->flags & IORING_CQE_F_MORE)   != 0;
    const uint16_t bid   = has_buffer ? (uint16_t)(cqe->flags >> IORING_CQE_BUFFER_SHIFT) : 0;

    if (res <= 0) {
        if (has_buffer) return_buffer(w, bid);
        const int error = w->ktls && ktls_read_error(res);
        if (error) {
            w->stats.read_errors++;
            tls_report("read", strerror(-res));
        }
        sess_lost(w, idx, error);
        return;
    }
    if (!has_buffer) return;

    const uint8_t *buf = w->buf_slab + (size_t)bid * w->recv_buf_size;
    int len = res;
    if (w->ktls) {
        const int got = ktls_data(w, idx, cqe, &buf, &len);
        if (got < 0)
            sess_lost(w, idx, got == -2);
        if (got <= 0)
            return;
    }
    w->stats.bytes_read += len;

    if (!c->pipeline_inflight) {
        /* Nothing was asked: a server closing an idle connection may say so
           first, with a 408. As if it had closed it without a word */
        return_buffer(w, bid);
        sess_lost(w, idx, 0);
        return;
    }

    struct timespec now;
    if (w->cqe_latency)
        clock_gettime(CLOCK_MONOTONIC, &now);
    const int completed = http_parse_responses_close(&c->parser, buf, len, &w->sess[idx].close);
    return_buffer(w, bid);
    if (completed < 0) {
        w->stats.read_errors++;
        w->sess_stats->failed++;
        sess_end(w, idx);
        return;
    }
    if (completed > 0 && c->parser.completed_statuses[0] == 408 && !w->sess[idx].retried) {
        /* A 408 that crossed the request: the server timed the connection out
           before it read the request, so never had it (RFC 9110 15.5.9). As a
           close before any response, but whatever the method: not counted, and
           sent again once on a new connection. One on the retry counts. */
        close_conn(w, c, idx);
        c->gen++;
        sess_retry(w, idx);
        return;
    }
    if (!w->cqe_latency && completed > 0)
        clock_gettime(CLOCK_MONOTONIC, &now);

    for (int j = 0; j < completed; j++) {
        w->stats.responses++;
        w->stats.tpl_responses[c->stat_idx]++;
        if (c->pipeline_inflight > 0)
            c->pipeline_inflight--;
        else
            w->stats.read_errors++;   /* more than was asked */
        c->responses_recv++;
        if (c->send_time_head < c->send_time_tail) {
            const uint64_t lat = timespec_diff_us(
                &c->send_times[c->send_time_head % PIPELINE_DEPTH_MAX], &now);
            stats_record_latency(&w->stats, lat);
            if (w->stats.tpl_latency)
                hist_record(&w->stats.tpl_latency[c->tpl_idx], lat);
            c->send_time_head++;
        }
    }
    w->stats.status_2xx   += c->parser.cls_2xx;
    w->stats.status_3xx   += c->parser.cls_3xx;
    w->stats.status_4xx   += c->parser.cls_4xx;
    w->stats.status_5xx   += c->parser.cls_5xx;
    w->stats.status_other += c->parser.cls_other;
    w->stats.tpl_responses_2xx[c->stat_idx] += c->parser.cls_2xx;

    /* The recv goes on while this connection does: a session that ended or
       closed it moved gen on */
    const uint16_t gen = c->gen;
    if (completed > 0)
        sess_answered(w, c, idx);
    if (!has_more && c->gen == gen)
        arm_recv_multishot(w, idx);
}

/* CTL_SNAPSHOT: the stats and the session counters as they stand, for main,
   with the open sessions that are silent: their request was due -d or more
   ago and is still unanswered (or still connecting), so it had nothing all
   window */
void sess_snapshot(worker_t *w)
{
    stats_copy(w->snap, &w->stats);
    const uint64_t now = now_ns();
    uint64_t silent = 0;
    for (int i = 0; i < w->num_conns; i++)
        if (w->sess[i].left && w->conns[i].due_ns + w->window_ns < now)
            silent++;
    w->sess_stats->silent = silent;
    *w->sess_snap = *w->sess_stats;
    clock_gettime(CLOCK_MONOTONIC, &w->snap_at);
}

/* CTL_RESET: the session counters start again with the stats; what is open
   stays open */
void sess_reset(worker_t *w)
{
    const uint64_t open = w->sess_stats->open;
    memset(w->sess_stats, 0, sizeof(*w->sess_stats));
    w->sess_stats->open = open;
}

/* CTL_STEP: sessions arrive at main's next rate from now. Arrivals are
   memoryless, so the next one is drawn afresh from now, and they go on
   without a gap. */
void sess_step(worker_t *w)
{
    w->arr_rate = w->arr_rate_next;
    w->arr_next_ns = now_ns() + draw_exp(&w->sess_rng, 1e9 / w->arr_rate);
}

/* Start every session that has arrived and send every request that has come
   due. An arrival keeps its own time when the loop catches up on it, so a
   session gcannon started late counts the delay in its first latency. */
static void sess_tick(worker_t *w)
{
    const uint64_t now = now_ns();
    while (w->arr_rate > 0 && w->arr_next_ns <= now) {
        const uint64_t at = w->arr_next_ns;
        w->arr_next_ns += draw_exp(&w->sess_rng, 1e9 / w->arr_rate);
        sess_arrive(w, at);
    }
    while (w->pace_len && w->pace_heap[0].due_ns <= now) {
        const pace_entry_t e = pace_pop(w);
        if (w->sess[e.conn_idx].left && w->conns[e.conn_idx].due_ns == e.due_ns)
            sess_due(w, e.conn_idx);
    }
}

/* How long the loop may sleep: until the next arrival or the next request
   due, at most 1 ms */
static long sess_wait_ns(const worker_t *w)
{
    uint64_t next = w->arr_rate > 0 ? w->arr_next_ns : UINT64_MAX;
    if (w->pace_len && w->pace_heap[0].due_ns < next)
        next = w->pace_heap[0].due_ns;
    const uint64_t now = now_ns();
    if (next <= now) return 0;
    return next - now < 1000000ULL ? (long)(next - now) : 1000000L;
}

/* --session-rate's event loop: worker_loop's, with the session's own answers
   to what completes. Apart, so that worker_loop's machine code carries none
   of the sessions' branches. */
/* On a cache line of its own, as worker_loop is */
__attribute__((aligned(64)))
void session_loop(worker_t *w)
{
    struct io_uring_cqe *cqes[BATCH_CQES];

    atomic_store_explicit(&w->sess_up, 1, memory_order_release);
    for (;;) {
        if (!*w->running) {
            clock_gettime(CLOCK_MONOTONIC, &w->stopped_at);
            break;
        }
        const int ctl = atomic_load_explicit(&w->ctl, memory_order_acquire);
        if (ctl)
            worker_ctl(w, ctl);
        sess_tick(w);
        io_uring_submit(&w->ring);

        unsigned got = io_uring_peek_batch_cqe(&w->ring, cqes, BATCH_CQES);
        if (got == 0) {
            const long wait = sess_wait_ns(w);
            if (wait == 0) continue;
            struct __kernel_timespec ts = { .tv_sec = 0, .tv_nsec = wait };
            struct io_uring_cqe *wait_cqe;
            io_uring_submit_and_wait_timeout(&w->ring, &wait_cqe, 1, &ts, NULL);
            got = io_uring_peek_batch_cqe(&w->ring, cqes, BATCH_CQES);
            if (got == 0) continue;
        }

        for (unsigned i = 0; i < got; i++) {
            const struct io_uring_cqe *cqe = cqes[i];
            const uint64_t ud  = cqe->user_data;
            const int      idx = UD_IDX(ud);
            const int      res = cqe->res;
            if (idx < 0 || idx >= w->num_conns) continue;
            gc_conn_t *c = &w->conns[idx];

            /* From a connection since closed */
            if (UD_GEN(ud) != c->gen) {
                if (UD_KIND(ud) == UD_RECV && (cqe->flags & IORING_CQE_F_BUFFER))
                    return_buffer(w, cqe->flags >> IORING_CQE_BUFFER_SHIFT);
                continue;
            }

            switch (UD_KIND(ud)) {
            case UD_CONNECT:
                if (res < 0) {
                    w->stats.connect_errors++;
                    sess_lost(w, idx, 0);
                } else if (w->ktls) {
                    tls_start(w, c, idx);
                } else {
                    sess_ready(w, c, idx);
                }
                break;

            case UD_POLL:   /* the TLS handshake can move on, or failed */
                if (c->state != CONN_TLS_HANDSHAKE) break;
                if (res < 0) {
                    w->stats.connect_errors++;
                    sess_lost(w, idx, 0);
                } else {
                    tls_step(w, c, idx);
                }
                break;

            case UD_SEND:
                if (res < 0) {
                    /* The server closed the connection under it: as an EOF */
                    c->send_inflight = 0;
                    sess_lost(w, idx, 0);
                } else if ((c->send_done += res) < c->send_total) {
                    /* Partial: the rest, from the buffer that was sent */
                    struct io_uring_sqe *sqe = sqe_get(&w->ring);
                    io_uring_prep_send(sqe, c->fd, c->send_buf + c->send_done,
                                       c->send_total - c->send_done, MSG_NOSIGNAL);
                    io_uring_sqe_set_data64(sqe, PACK_UD(UD_SEND, c->gen, idx));
                } else {
                    c->send_inflight = 0;
                    if (c->pace_pending) {
                        c->pace_pending = 0;
                        sess_send(w, c, idx);
                    }
                }
                break;

            case UD_RECV:
                sess_recv(w, c, idx, cqe);
                break;

            default:
                break;
            }
        }

        io_uring_cq_advance(&w->ring, got);
        io_uring_submit(&w->ring);
    }
}
