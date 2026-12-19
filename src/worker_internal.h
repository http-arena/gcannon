#pragma once

/* What the worker's files share: worker.c, the engine and worker_loop;
   worker_session.c, --session-rate's side; worker_skew.c, --skew's. The
   helpers the event loops call are static inline, so each file inlines its own
   copy: a call into another file would cost a loop what the compiler does
   with them in place. */

#include "worker.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/tcp.h>

#include <openssl/ssl.h>

static inline struct io_uring_sqe *sqe_get(struct io_uring *ring)
{
    struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
    if (__builtin_expect(!sqe, 0)) {
        io_uring_submit(ring);
        sqe = io_uring_get_sqe(ring);
    }
    return sqe;
}

static inline void return_buffer(worker_t *w, uint16_t bid)
{
    uint8_t *addr = w->buf_slab + (size_t)bid * w->recv_buf_size;
    io_uring_buf_ring_add(w->buf_ring, addr, w->recv_buf_size,
                          bid, w->buf_mask, 0);
    io_uring_buf_ring_advance(w->buf_ring, 1);
}

static inline void arm_recv_multishot(worker_t *w, const int conn_idx)
{
    const gc_conn_t *c = &w->conns[conn_idx];
    struct io_uring_sqe *sqe = sqe_get(&w->ring);
    if (w->ktls)
        /* recvmsg, not recv: kTLS reports each record's type in a cmsg and
           fails a recv with no room for one (EIO) as soon as a session
           ticket arrives */
        io_uring_prep_recvmsg_multishot(sqe, c->fd, &w->recv_msg, 0);
    else
        io_uring_prep_recv_multishot(sqe, c->fd, NULL, 0, 0);
    sqe->flags    |= IOSQE_BUFFER_SELECT;
    sqe->buf_group = BUFFER_RING_BGID;
    io_uring_sqe_set_data64(sqe, PACK_UD(UD_RECV, c->gen, conn_idx));
}

/* splitmix64's finalizer: spreads a seed and a connection index over all 64
   bits, so neighbouring connections' xorshift64 streams don't start alike */
static inline uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

/* Fast xorshift64 PRNG — one per connection, no shared state */
static inline uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

/* val in decimal, zero-padded to width: write_padded(buf, 6, 42357) writes
   "042357" */
static inline void write_padded(char *buf, int width, uint64_t val)
{
    for (int i = width - 1; i >= 0; i--) {
        buf[i] = '0' + (char)(val % 10);
        val /= 10;
    }
}

static inline uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec;
}

/* Send up to `count` requests. at_ns, when non-zero, is the time the requests
 * were scheduled for (--rate): latency is then measured from the schedule, not
 * from the send, so a server that holds a connection up delays everything
 * queued behind it in the figures too (coordinated-omission correction).
 * Returns 1 if anything was sent. */
static inline int fire_requests_at(worker_t *w, gc_conn_t *c, int conn_idx, int count,
                                   const uint64_t at_ns)
{
    if (count <= 0 || c->send_inflight || c->state != CONN_ACTIVE)
        return 0;

    if (count > w->pipeline_depth)
        count = w->pipeline_depth;

    if (w->requests_per_conn > 0) {
        const int remaining = w->requests_per_conn - c->requests_sent;
        if (remaining <= 0) return 0;
        if (count > remaining) count = remaining;
    }

    const char *buf;
    int send_len;

    if (w->ws_mode) {
        send_len = count * w->ws_frame_len;
        buf = (const char *)w->ws_frame_buf;
    } else {
        const request_tpl_t *tpl = &w->templates[c->tpl_idx];

        if (tpl->num_ph) {
            /* Placeholders: the copies go out from the connection's scratch
               buffer, each pipelined copy with values of its own */
            send_len = count * tpl->request_len;

            if (c->scratch_len < send_len) {
                char *nb = malloc(send_len);
                if (!nb) return 0; /* skip this batch; the next event tries again */
                free(c->scratch_buf);
                c->scratch_buf = nb;
                c->scratch_len = send_len;
            }

            for (int k = 0; k < count; k++) {
                char *dst = c->scratch_buf + k * tpl->request_len;
                memcpy(dst, tpl->pipeline_buf, tpl->request_len);

                for (int j = 0; j < tpl->num_ph; j++) {
                    placeholder_t *ph = &tpl->ph[j];
                    uint64_t val;
                    if (ph->type == SUB_RAND) {
                        const uint64_t range = ph->max - ph->min + 1;
                        val = ph->min + (xorshift64(&c->rng_state) % range);
                    } else { /* SUB_SEQ */
                        val = atomic_fetch_add(&ph->seq, 1);
                    }
                    write_padded(dst + ph->offset, ph->width, val);
                }
            }
            buf = c->scratch_buf;
        } else {
            buf = tpl->pipeline_buf;
            send_len = count * tpl->request_len;
        }
    }

    struct io_uring_sqe *sqe = sqe_get(&w->ring);
    io_uring_prep_send(sqe, c->fd, buf, send_len, MSG_NOSIGNAL);
    io_uring_sqe_set_data64(sqe, PACK_UD(UD_SEND, c->gen, conn_idx));

    /* The batch goes out in one send, so its requests share one start: each
       one's latency runs from it to that response */
    struct timespec now;
    if (at_ns) {
        now.tv_sec  = (time_t)(at_ns / 1000000000ULL);
        now.tv_nsec = (long)(at_ns % 1000000000ULL);
    } else {
        clock_gettime(CLOCK_MONOTONIC, &now);
    }
    for (int k = 0; k < count; k++) {
        c->send_times[c->send_time_tail % PIPELINE_DEPTH_MAX] = now;
        c->send_time_tail++;
    }

    c->send_inflight = 1;
    c->send_total = send_len;
    c->send_done  = 0;
    c->send_buf   = buf;
    c->pipeline_inflight += count;
    c->requests_sent += count;
    w->stats.requests += count;
    return 1;
}

static inline void fire_requests(worker_t *w, gc_conn_t *c, int conn_idx, int count)
{
    fire_requests_at(w, c, conn_idx, count, 0);
}

static inline uint64_t timespec_diff_us(const struct timespec *start, const struct timespec *end)
{
    int64_t sec  = end->tv_sec  - start->tv_sec;
    int64_t nsec = end->tv_nsec - start->tv_nsec;
    if (nsec < 0) { sec--; nsec += 1000000000L; }
    return (uint64_t)(sec * 1000000L + nsec / 1000L);
}

/* --rate, and --session-rate's think times: a connection's next send waits in
 * a per-worker min-heap until it is due. Each connection has at most one live
 * entry; entries left behind by a close or a reschedule are detected when they
 * reach the top and skipped.
 *
 * A copy in each file, out of line: inlined, it changes worker_loop's code,
 * and shared between files, it starts with a CET landing pad on every call. */
__attribute__((noinline, unused))
static void pace_push(worker_t *w, const uint64_t due_ns, const int conn_idx, const uint16_t gen)
{
    if (w->pace_len == w->pace_cap) {
        const int cap = w->pace_cap ? w->pace_cap * 2 : 1024;
        pace_entry_t *h = realloc(w->pace_heap, (size_t)cap * sizeof(*h));
        if (!h) {
            fprintf(stderr, "[w%d] pace heap: out of memory\n", w->id);
            exit(1);
        }
        w->pace_heap = h;
        w->pace_cap = cap;
    }
    int i = w->pace_len++;
    while (i > 0) {
        const int parent = (i - 1) / 2;
        if (w->pace_heap[parent].due_ns <= due_ns) break;
        w->pace_heap[i] = w->pace_heap[parent];
        i = parent;
    }
    w->pace_heap[i] = (pace_entry_t){ .due_ns = due_ns, .conn_idx = conn_idx, .gen = gen };
}

/* The pace heap's earliest entry, taken off it */
static inline pace_entry_t pace_pop(worker_t *w)
{
    const pace_entry_t top  = w->pace_heap[0];
    const pace_entry_t last = w->pace_heap[--w->pace_len];
    int i = 0;
    for (;;) {
        int child = 2 * i + 1;
        if (child >= w->pace_len) break;
        if (child + 1 < w->pace_len &&
            w->pace_heap[child + 1].due_ns < w->pace_heap[child].due_ns)
            child++;
        if (last.due_ns <= w->pace_heap[child].due_ns) break;
        w->pace_heap[i] = w->pace_heap[child];
        i = child;
    }
    if (w->pace_len > 0) w->pace_heap[i] = last;
    return top;
}

/* A failed read on a kTLS socket that the record layer caused, not the peer
   going away (plain sockets don't count that either): EBADMSG for a record
   that doesn't decrypt, EKEYEXPIRED for a KeyUpdate, which isn't supported,
   and the like. ENOBUFS and ECANCELED come from gcannon's own ring. */
static inline int ktls_read_error(const int res)
{
    switch (-res) {
    case ECONNRESET: case ECONNABORTED: case EPIPE: case ETIMEDOUT:
    case ENOBUFS: case ECANCELED:
        return 0;
    default:
        return res < 0;
    }
}

static inline int create_connect_socket(int linger_rst)
{
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    if (linger_rst) {
        const struct linger lg = { .l_onoff = 1, .l_linger = 0 };
        setsockopt(fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
    }
    return fd;
}

/* A connection's fresh start, its socket open: nothing in flight or parsed,
   and the connect to dst submitted */
static inline void conn_dial(worker_t *w, gc_conn_t *c, const int conn_idx,
                             const struct sockaddr_in *dst)
{
    c->pipeline_inflight = 0;
    c->send_inflight = 0;
    c->send_total = 0;
    c->send_done = 0;
    c->send_time_head = 0;
    c->send_time_tail = 0;
    c->requests_sent = 0;
    c->responses_recv = 0;
    http_parser_reset(&c->parser);
    ws_parser_reset(&c->ws_parser);
    struct io_uring_sqe *sqe = sqe_get(&w->ring);
    io_uring_prep_connect(sqe, c->fd, (const struct sockaddr *)dst, sizeof(*dst));
    io_uring_sqe_set_data64(sqe, PACK_UD(UD_CONNECT, c->gen, conn_idx));
}

/* --idle: an idle connection's errors are its own, not the active ones' */
static inline void count_connect_error(worker_t *w, const int conn_idx)
{
    if (conn_idx < w->num_active) w->stats.connect_errors++;
    else w->idle->c.connect_errors++;
}

/* worker.c */
void close_conn(worker_t *w, gc_conn_t *c, int conn_idx);
void reconnect(worker_t *w, int conn_idx);
void tls_report(const char *what, const char *why);
void tls_step(worker_t *w, gc_conn_t *c, int conn_idx);
int  ktls_data(worker_t *w, int conn_idx, const struct io_uring_cqe *cqe,
               const uint8_t **buf, int *len);
__attribute__((cold)) void worker_ctl(worker_t *w, int req);

/* The TCP connect is up: start the TLS handshake, which tls_step drives */
static inline void tls_start(worker_t *w, gc_conn_t *c, const int conn_idx)
{
    c->state = CONN_TLS_HANDSHAKE;
    memset(&c->tls_secrets, 0, sizeof(c->tls_secrets));
    /* OpenSSL reads one whole record at a time (no read-ahead), so when the
       handshake ends nothing past the server's Finished has left the socket:
       kernel TLS starts at the first application record, sequence 0. */
    c->ssl = SSL_new(w->ssl_ctx);
    if (!c->ssl || !SSL_set_fd(c->ssl, c->fd)) {
        tls_report("setup", "out of memory");
        count_connect_error(w, conn_idx);
        reconnect(w, conn_idx);
        return;
    }
    SSL_set_app_data(c->ssl, c);
    if (w->tls_sni)
        SSL_set_tlsext_host_name(c->ssl, w->tls_sni);
    SSL_set_connect_state(c->ssl);
    tls_step(w, c, conn_idx);
}

/* worker_session.c */
void sess_init(worker_t *w, const sess_plan_t *plan);
__attribute__((cold)) void sess_ready(worker_t *w, gc_conn_t *c, int idx);
__attribute__((cold)) void sess_lost(worker_t *w, int idx, int read_error);
void sess_snapshot(worker_t *w);
void sess_reset(worker_t *w);
void sess_step(worker_t *w);

/* worker_skew.c */
__attribute__((cold)) void skew_lost(worker_t *w, int conn_idx);
void skew_look(worker_t *w);
void skew_apply(worker_t *w, int cost);
void skew_burst(worker_t *w);
void skew_pace(worker_t *w);
