#include "worker_internal.h"

/* --skew: once the connections have gone quiet, gcannon opens none. One the
   server closes, quiet or busy, stays closed and is counted: reopened, it would
   land on whichever thread the kernel picks and undo what the skew set up. A
   server that closes busy connections is left with fewer of them. */
__attribute__((noinline, cold))
void skew_lost(worker_t *w, const int conn_idx)
{
    if (w->conns[conn_idx].state == CONN_PARKED)
        w->quiet_closed++;
    else
        w->busy_closed++;
    close_conn(w, &w->conns[conn_idx], conn_idx);
}

/* --skew: note the CPU that last answered each active connection, in column
   look_next. Over loopback the kernel takes a packet in on the CPU that sent
   it, so SO_INCOMING_CPU names the CPU the server's thread was on when it
   wrote the connection's last response. -1 when it has answered nothing since
   the last reading (or isn't open), -2 once it has been reopened since the
   first: wherever it is now, it isn't where it was read. */
void skew_look(worker_t *w)
{
    const int k = w->look_next;
    for (int i = 0; i < w->num_active; i++) {
        const gc_conn_t *c = &w->conns[i];
        int16_t *row = &w->look_cpu[(size_t)i * w->skew_looks];
        if (k == 0) {
            w->look_gen[i]  = c->gen;
            w->look_resp[i] = -1;
        }
        if (c->gen != w->look_gen[i]) {
            row[k] = -2;
            continue;
        }
        int cpu = -1;
        if (c->state == CONN_ACTIVE && c->responses_recv != w->look_resp[i]) {
            socklen_t len = sizeof(cpu);
            if (getsockopt(c->fd, SOL_SOCKET, SO_INCOMING_CPU, &cpu, &len) < 0 ||
                cpu < 0 || cpu > INT16_MAX)
                cpu = -1;
        }
        row[k] = (int16_t)cpu;
        w->look_resp[i] = c->responses_recv;
    }
}

/* --skew: park the connections main marked in quiet. Each finishes what it has
   in flight and its socket stays open; the closed loop only sends on an active
   connection (fire_requests_at), so that is all it takes. From here on no
   connection is opened (skew_lost), so one that is being reopened right now is
   dropped, busy or quiet: it would land wherever the kernel puts it. Main
   counts the busy ones as those left unmarked. */
void skew_quiet(worker_t *w)
{
    for (int i = 0; i < w->num_active; i++) {
        gc_conn_t *c = &w->conns[i];
        if (c->state == CONN_ACTIVE) {
            if (w->quiet[i])
                c->state = CONN_PARKED;
            continue;
        }
        if (c->state != CONN_CLOSED) {
            close_conn(w, c, i);
            c->gen++;   /* what is still in flight for it is stale */
        }
        w->quiet[i] = 1;
    }
    w->skewed = 1;
}

/* --skew-cost: nothing goes quiet. The connections main left unmarked send the
   second request from their next one on, the rest the first. One being
   reopened right now is dropped, as with skew_quiet, so the count main made
   stays exact. */
void skew_switch(worker_t *w)
{
    for (int i = 0; i < w->num_active; i++) {
        gc_conn_t *c = &w->conns[i];
        if (c->state == CONN_ACTIVE) {
            c->tpl_idx = w->quiet[i] ? 0 : 1;
            c->stat_idx = c->tpl_idx;
            continue;
        }
        if (c->state != CONN_CLOSED) {
            close_conn(w, c, i);
            c->gen++;
        }
        w->quiet[i] = 1;
    }
    w->skewed = 1;
}

/* --skew-cost: from here on a response sends the next request at once, as
   without --rate, and the connections waiting for their time send now. The
   paced paths all read interval_ns, so with it 0 none of them runs. Every
   connection sends the first request meanwhile: the costly one in a closed
   loop takes a CPU for each connection that sends it, and a runtime that
   then answers the others too seldom leaves them unplaced (a reading needs an
   answer since the last). skew_switch hands the second request out again. */
void skew_burst(worker_t *w)
{
    w->burst_interval_ns = w->interval_ns;
    w->interval_ns = 0;
    for (int i = 0; i < w->num_active; i++) {
        gc_conn_t *c = &w->conns[i];
        c->pace_pending = 0;
        c->tpl_idx = 0;
        c->stat_idx = 0;
        if (c->state == CONN_ACTIVE && !c->send_inflight && c->pipeline_inflight == 0)
            fire_requests(w, c, i, w->pipeline_depth);
    }
}

/* ...and back to --rate: each connection's next request is due at its first
   slot from now, in its own phase. What the burst sent stands in for what came
   due meanwhile, so nothing is owed. One with a request in flight moves on an
   interval when its response arrives, so it is set one short. The queued
   times from before the burst are dropped. */
void skew_pace(worker_t *w)
{
    const uint64_t iv = w->burst_interval_ns, now = now_ns();
    w->interval_ns = iv;
    w->burst_interval_ns = 0;
    w->pace_len = 0;
    for (int i = 0; i < w->num_active; i++) {
        gc_conn_t *c = &w->conns[i];
        c->pace_pending = 0;
        if (c->state != CONN_ACTIVE)
            continue;
        uint64_t next = c->due_ns ? c->due_ns : now;
        if (next < now)
            next += (now - next + iv - 1) / iv * iv;
        if (c->send_inflight || c->pipeline_inflight > 0) {
            c->due_ns = next - iv;
        } else {
            c->due_ns = next;
            pace_push(w, next, i, c->gen);
        }
    }
}
