#pragma once

#include <liburing.h>
#include <netinet/in.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <time.h>

#include "constants.h"
#include "stats.h"
#include "http.h"
#include "ws.h"
#include "ktls.h"

typedef enum { CONN_CONNECTING, CONN_TLS_HANDSHAKE, CONN_WS_UPGRADING, CONN_ACTIVE,
               CONN_CLOSED,
               CONN_PARKED /* left alone: --idle's once its one request is answered,
                              --skew's once quieted. Nothing is sent on it again */
             } conn_state_t;

struct ssl_st;
struct ssl_ctx_st;

/* Placeholder substitution types for {RAND:min:max} and {SEQ:start} in raw templates */
typedef enum { SUB_NONE = 0, SUB_RAND, SUB_SEQ } sub_type_t;

typedef struct {
    sub_type_t type;
    int        offset;      /* byte offset in the single-request buffer */
    int        width;       /* zero-padded digit width (e.g. 6 for 000001-999999) */
    uint64_t   min;         /* RAND lower bound (inclusive) */
    uint64_t   max;         /* RAND upper bound (inclusive) */
    _Atomic uint64_t seq;   /* SEQ: shared atomic counter across all threads */
} placeholder_t;

/* Request template — one per raw request file (or the auto-generated GET) */
typedef struct {
    char *pipeline_buf;   /* pipeline_depth copies concatenated */
    int   request_len;    /* single request length */
    int   pipeline_len;   /* pipeline_depth * request_len */
    placeholder_t *ph;    /* its {RAND} and {SEQ} placeholders, in byte order... */
    int   num_ph;         /* ...and how many: 0 = sent as it is, never copied */
    int   idempotent;     /* its method is GET, HEAD, OPTIONS, TRACE, PUT or DELETE:
                             --session-rate may send it again (RFC 9112 9.3.1) */
} request_tpl_t;

typedef struct gc_conn {
    int              fd;
    uint16_t         gen;            /* generation counter for stale CQE detection */
    conn_state_t     state;
    int              tpl_idx;        /* which request template this conn uses */
    int              stat_idx;       /* where its responses count: tpl_idx, or the
                                        untracked slot past MAX_TRACKED_TEMPLATES */
    int              pipeline_inflight;
    http_parser_t    parser;
    ws_parser_t      ws_parser;
    struct timespec  send_times[PIPELINE_DEPTH_MAX];
    int              send_time_head;
    int              send_time_tail;
    int              send_inflight;
    int              send_total;     /* total bytes we intended to send */
    int              send_done;      /* bytes confirmed sent so far */
    const char      *send_buf;       /* buffer currently in flight (for partial-send resubmit) */
    int              requests_sent;  /* total requests sent on this connection */
    int              responses_recv; /* total responses received on this connection */
    char            *scratch_buf;    /* per-conn buffer for placeholder substitution */
    int              scratch_len;    /* allocated size of scratch_buf */
    uint64_t         rng_state;      /* xorshift64 state for RAND placeholders */
    int              settled;        /* first setup attempt finished (ready or failed) */
    int              holds_slot;     /* --connect-limit: its first attempt is in flight */
    struct ssl_st   *ssl;            /* only while the TLS handshake runs */
    ktls_secrets_t   tls_secrets;    /* traffic secrets captured during it */
    /* --rate: when this connection's next request is due (CLOCK_MONOTONIC ns).
       It only ever moves forward one interval per request, and survives
       reconnects, so time lost to a stall is owed rather than forgotten. */
    uint64_t         due_ns;
    int              pace_pending;   /* due while the previous send was still in flight */
} gc_conn_t;

/* What main asks of a worker, as bits of worker_t.ctl. The worker does it at
   the top of its loop, from its own thread, so its stats and connections are
   never touched by two threads at once, then clears the bits; main waits for
   that. */
enum {
    CTL_RESET    = 1 << 0,  /* zero the stats: the window opens */
    CTL_SNAPSHOT = 1 << 1,  /* --ramp-p99: copy them to snap, the step's window closed */
    CTL_GROW     = 1 << 2,  /* --ramp-p99: open connections up to conn_target_next */
    CTL_RAMP     = 1 << 3,  /* --ramp-up/--idle: start opening the rest */
    CTL_LOOK     = 1 << 4,  /* --skew: note the CPU that last answered each connection */
    CTL_QUIET    = 1 << 5,  /* --skew: park the connections main marked in quiet */
    CTL_SWITCH   = 1 << 6,  /* --skew-cost: the busy ones main picked send the second request,
                               the rest the first */
    CTL_BURST    = 1 << 7,  /* --skew-cost: send on every response, as without --rate,
                               while main reads the CPUs... */
    CTL_PACE     = 1 << 8,  /* ...then back to each connection's own schedule */
    CTL_STEP     = 1 << 9,  /* --session-rate: sessions arrive at arr_rate_next from now */
};

/* --session-rate: the session a slot of conns holds. The slot is free when
   left is 0. Its connection and the request it is on live in the slot's
   gc_conn_t: due_ns is when that request was due, so its latency counts from
   there, and rng_state draws its think times and placeholder values. */
typedef struct sess_slot {
    int     left;      /* responses the session still waits for */
    int     close;     /* the server said Connection: close on this connection */
    uint8_t retried;   /* the request in flight was sent again once already */
    uint8_t first;     /* its first connection isn't up yet: the connect time counts */
} sess_slot_t;

/* --ramp-up with --rate: a connection free for the next due request. Stale
   entries (the connection closed since) are recognised by gen. */
typedef struct free_entry {
    int      conn_idx;
    uint16_t gen;
} free_entry_t;

/* --rate: one queued send. Stale entries (the connection closed, or was
   rescheduled) are recognised by gen/due and dropped when they surface. */
typedef struct pace_entry {
    uint64_t due_ns;
    int      conn_idx;
    uint16_t gen;
} pace_entry_t;

typedef struct worker {
    struct io_uring           ring;
    struct io_uring_buf_ring *buf_ring;
    uint8_t                  *buf_slab;
    uint32_t                  buf_index;
    uint32_t                  buf_mask;
    gc_conn_t                *conns;
    int                       num_conns;

    const struct sockaddr_in *server_addrs;      /* --addr-span consecutive targets */
    int                       num_addrs;         /* connection i uses
                                                    server_addrs[i % num_addrs] */
    request_tpl_t            *templates;
    int                       num_templates;
    int                       pipeline_depth;

    int                       requests_per_conn; /* 0 = keep-alive forever */
    int                       expected_status;   /* expected HTTP status code (0 = any) */
    int                       conn_offset;       /* global connection index offset for template assignment */
    int                       ws_mode;           /* 1 = WebSocket echo mode */
    char                     *ws_upgrade_buf;    /* pre-built upgrade request */
    int                       ws_upgrade_len;
    uint8_t                  *ws_frame_buf;      /* pipeline_depth copies of the WS frame */
    int                       ws_frame_len;      /* single frame length */
    int                       ws_pipeline_len;   /* total buffer length */
    int                       recv_buf_size;     /* per-buffer size in bytes */
    int                       ktls;              /* 1 = https: TLS handshake, then
                                                    kernel TLS; receive with recvmsg
                                                    so record types are visible */
    struct msghdr             recv_msg;          /* recvmsg template (kTLS only) */
    struct ssl_ctx_st        *ssl_ctx;           /* handshake config (kTLS only) */
    const char               *tls_sni;           /* server name, NULL for an IP */
    int                       cqe_latency;       /* 1 = timestamp at CQE arrival, 0 = after parse */
    worker_stats_t            stats;
    volatile int             *running;
    _Atomic int               ctl;               /* CTL_* bits main asked for, cleared
                                                    by the worker once done */
    _Atomic int               conns_settled;     /* conns whose first setup attempt
                                                    finished; main waits on it */
    struct timespec           stopped_at;        /* when the loop stopped counting:
                                                    main ends the window at the
                                                    latest, so worker_close_all's
                                                    teardown is not in it */
    int                       id;

    /* --rate: every connection sends one request per interval_ns, its first
       offset by its share of the interval so the fleet does not fire in
       waves. 0 = closed loop (the default): send again on every response. */
    uint64_t                  interval_ns;
    uint64_t                  epoch_ns;          /* one clock for every worker: connection g
                                                    sends at epoch + its offset + k*interval */
    int                       total_conns;       /* -c, across all workers. Nothing reads
                                                    it, but without it the fields after
                                                    it, and worker_loop's code, move */
    pace_entry_t             *pace_heap;         /* min-heap on due_ns */
    int                       pace_len;
    int                       pace_cap;

    /* --connect-limit: initial connects in flight at once (0 = all at once) */
    int                       connect_limit;
    int                       connect_next;      /* next connection not yet started */
    int                       connect_inflight;

    /* --ramp-p99: only connections [0, conn_target) are opened, and main
       raises it a step at a time (CTL_GROW). num_conns otherwise. */
    int                       conn_target;
    int                       conn_target_next;  /* main's next target, for CTL_GROW */
    uint64_t                  ramp_p99_us;       /* the threshold, 0 = no ramp */
    worker_stats_t           *snap;              /* the stats as the last window closed */
    struct timespec           snap_at;           /* ...and when that was */
    struct timespec           window_start;      /* when the stats were last zeroed */
    uint64_t                  ws_fail_base;      /* ws_upgrade_failures then */

    /* Which connections are active: [0, num_active) send as in any run, and
       --idle's [num_active, num_conns) send one request and are then left
       alone: never sent on again, and never reopened when the server closes
       them. Without --idle every connection is active, and the three numbers
       that lay out the --rate schedule are the fleet's own. */
    int                       num_active;
    int                       active_offset;     /* active connections before this worker's */
    int                       total_active;      /* ...and in all */

    /* --ramp-up: the warmup opens only the first ramp_floor active
       connections; the rest of the active ones, and the idle ones, open evenly
       over ramp_up_ns once main says so (CTL_RAMP). Without it the idle ones
       open all at once, then (ramp_up_ns is 0) and the floor is num_active. */
    int                       ramp_floor;
    uint64_t                  ramp_up_ns;
    double                    ramp_frac;         /* this worker's place in the even spacing, 0..1 */
    uint64_t                  ramp_start_ns;     /* when it began; 0 = not yet, or all open */
    int                       idle_next;         /* next idle connection not yet started... */
    int                       idle_target;       /* ...and how many should be by now */
    int                       timeline;          /* --ramp-up or --idle: snapshots are taken */
    idle_stats_t             *idle;              /* NULL without --idle */
    idle_counts_t             idle_snap;         /* its counters at the last snapshot */

    /* --ramp-up with --rate: the active connections come and go, so the rate
       is the thread's, not each connection's. A request is due every slot_ns,
       and goes out on the connection that has been free the longest (free_q,
       a ring of {conn, gen}; entries whose connection has since closed are
       skipped). Slots due while none was free wait, oldest first, and their
       latency counts from the slot. 0 = not in use. */
    uint64_t                  slot_ns;
    uint64_t                  slot_base_ns;      /* slot 0 is due then */
    /* The step ramp with --rate: each connection's slot in the interval is its index
       with the bits mirrored behind the binary point (conn_start_requests), so the
       connections a step has open - always the first ones - lie evenly over it */
    int                       spread_slots;
    uint64_t                  slot_next;         /* the oldest slot not yet sent */
    free_entry_t             *free_q;
    int                       free_cap;
    int                       free_head;
    int                       free_len;

    /* --skew: skew_looks readings per active connection of the CPU that last
       answered it (look_cpu, row i), taken at CTL_LOOK into column look_next:
       -1 when it answered nothing since the last reading, -2 once it has been
       reopened since the first (it is no longer where it was). look_resp and
       look_gen are its response count and generation at the last reading.
       quiet is main's choice for each, applied at CTL_QUIET, after which
       skewed is set and no connection is opened again: quiet_closed and
       busy_closed count those the server closed since. NULL/0 without --skew. */
    int                       skew_looks;
    int                       look_next;
    int16_t                  *look_cpu;
    int                      *look_resp;
    uint16_t                 *look_gen;
    uint8_t                  *quiet;
    uint64_t                  quiet_closed;
    uint64_t                  busy_closed;
    int                       skewed;

    /* --skew-cost: until the skew, the connections whose place in a fixed
       permutation of [0, cost_total) is below cost_heavy send the second
       request, so they are spread over the server's CPUs, and the rest the
       first. At the skew (CTL_SWITCH) the busy ones main picked send the
       second and the rest the first. 0 = off: templates are dealt round-robin
       as always. */
    int                       cost_heavy;
    int                       cost_total;
    /* --skew-cost: interval_ns while main reads the CPUs (CTL_BURST until
       CTL_PACE), with interval_ns itself 0 meanwhile, so the connections send
       on every response as without --rate. A server that isn't fully loaded
       moves threads it hasn't pinned from CPU to CPU, and a reading then names
       no thread; with every thread busy, each stays put. 0 otherwise. */
    uint64_t                  burst_interval_ns;

    /* --seed: each connection's RNG starts from the seed and the
       connection's global index alone, so a run with the same seed sends the
       same placeholder values; seed_set 0 keeps the clock in the mix */
    uint64_t                  seed;
    int                       seed_set;

    /* --no-catch-up: a connection whose next slot has passed by more than an
       interval sends for its latest slot only, the ones before it skipped
       (stats.paced_skipped), instead of sending every one it owes back to
       back. 0 keeps the catch-up. */
    int                       no_catch_up;

    /* --session-rate (NULL/0 otherwise). Sessions arrive at arr_rate a second
       on this thread, each taking a free slot of conns for its life, or being
       dropped when there is none. A session's next request waits in pace_heap
       until it is due. */
    const sess_plan_t        *sess_plan;
    sess_slot_t              *sess;              /* each slot's session */
    int                      *sess_free;         /* the free slots, a stack */
    int                       sess_nfree;
    double                    arr_rate;          /* sessions a second; 0 = none yet */
    double                    arr_rate_next;     /* main's next, for CTL_STEP */
    uint64_t                  arr_next_ns;       /* when the next one arrives */
    uint64_t                  sess_rng;          /* arrivals, and what each session is */
    uint64_t                  window_ns;         /* -d: a request due longer ago is silent */
    unsigned                  addr_next;         /* --addr-span: the next connection's address */
    sess_stats_t             *sess_stats;        /* counters since the last snapshot... */
    sess_stats_t             *sess_snap;         /* ...and as they were at it */
    _Atomic int               sess_up;           /* session_loop is running: main's ctl
                                                    bits set before would have been lost
                                                    to worker_init's memset */
} worker_t;

/* Initialize worker (must be called from worker thread for SINGLE_ISSUER) */
void worker_init(worker_t *w, int id,
                 const struct sockaddr_in *addrs, int num_addrs,
                 request_tpl_t *templates, int num_templates, int pipeline_depth,
                 int num_conns, int conn_offset, int requests_per_conn,
                 int expected_status, int ws_mode,
                 const char *ws_host, int ws_port, const char *ws_path,
                 const uint8_t *ws_payload, int ws_payload_len,
                 int recv_buf_size,
                 int cqe_latency, int per_tpl_latency,
                 int tls, const char *tls_sni,
                 uint64_t interval_ns, uint64_t epoch_ns, int total_conns,
                 int connect_limit, int conn_target, uint64_t ramp_p99_us,
                 int num_active, int active_offset, int total_active,
                 int ramp_floor, uint64_t ramp_up_ns, double ramp_frac,
                 uint64_t slot_ns, uint64_t slot_base_ns, int spread_slots,
                 int skew_looks, int cost_heavy, int cost_total,
                 uint64_t seed, int seed_set, int no_catch_up,
                 const sess_plan_t *plan,
                 volatile int *running);

/* Main event loop — blocks until *running == 0 */
void worker_loop(worker_t *w);

/* --session-rate's event loop, in place of worker_loop */
void session_loop(worker_t *w);

/* Close every connection from the worker's own thread, after its loop */
void worker_close_all(worker_t *w);

/* Free what worker_init took, once the worker's thread has returned */
void worker_destroy(worker_t *w);
