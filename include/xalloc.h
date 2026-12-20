#pragma once

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Allocations that end the run when memory runs out, as other errors do:
   "Error: out of memory", exit code 1 */
__attribute__((noreturn, cold))
static inline void out_of_memory(void)
{
    fprintf(stderr, "Error: out of memory\n");
    exit(1);
}

static inline void *xmalloc(const size_t size)
{
    void *p = malloc(size);
    if (!p && size) out_of_memory();
    return p;
}

static inline void *xcalloc(const size_t n, const size_t size)
{
    void *p = calloc(n, size);
    if (!p && n && size) out_of_memory();
    return p;
}

static inline void *xrealloc(void *p, const size_t size)
{
    void *q = realloc(p, size);
    if (!q && size) out_of_memory();
    return q;
}

static inline char *xstrdup(const char *s)
{
    char *d = strdup(s);
    if (!d) out_of_memory();
    return d;
}
