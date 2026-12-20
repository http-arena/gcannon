#pragma once

#include <stdint.h>

#define GCANNON_VERSION "0.17.0"

#define BUF_RING_ENTRIES      4096   /* each worker's receive buffers */
#define RECV_BUF_SIZE_DEFAULT 4096
#define PIPELINE_DEPTH_MAX    64
/* Templates gcannon loads (--raw, --raw-dir). Their per-template counters and
   output are kept only up to MAX_TRACKED_TEMPLATES: past that a run with
   thousands of bodies is one workload, not thousands of rows to report. */
#define MAX_TEMPLATES         65536
#define MAX_TRACKED_TEMPLATES 64
/* {RAND} and {SEQ} placeholders in one template */
#define MAX_PLACEHOLDERS      1024
#define WARMUP_MIN_MS         100    /* warmup lasts at least this long... */
#define WARMUP_MAX_MS         10000  /* ...and waits this long at most for
                                        connections still being set up */
