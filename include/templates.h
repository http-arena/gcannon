#pragma once

#include <stdatomic.h>
#include <stdint.h>

struct options;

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

/* The request templates, each with its pipeline of -p copies: --raw's files
   or --raw-dir's, their {RAND} and {SEQ} placeholders listed, or else a GET
   of the URL. With no URL the first file's Host header is the target, which
   goes into o. -1 on an error, which it has printed. */
int templates_build(struct options *o, request_tpl_t **out, int *num);

void templates_free(request_tpl_t *templates, int num);
