#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "templates.h"
#include "constants.h"
#include "http.h"

static int count_digits(uint64_t n)
{
    if (n == 0) return 1;
    int d = 0;
    while (n > 0) { d++; n /= 10; }
    return d;
}

/*
 * Scan raw template bytes for every {RAND:min:max} and {SEQ:start}
 * placeholder, up to MAX_PLACEHOLDERS. Each is replaced in place with
 * zero-padded digits of its width and recorded in *out, in byte order, at
 * its offset in the final buffer. The buffer is reallocated when a
 * placeholder's text and its width differ - the caller must use the
 * returned buf/len, which stay NUL-terminated. *out is NULL and *num 0 when
 * there are none. Returns 0 on success, -1 on a parse error or too many.
 */
static int scan_placeholders(char **buf, int *len, placeholder_t **out, int *num,
                             const char *path)
{
    placeholder_t *phs = NULL;
    int n = 0, cap = 0, from = 0;
    *out = NULL;
    *num = 0;

    for (;;) {
        /* find the next {RAND: or {SEQ: */
        int at = -1;
        for (int i = from; i < *len - 5; i++) {
            if ((*buf)[i] == '{' &&
                (memcmp(*buf + i, "{RAND:", 6) == 0 ||
                 memcmp(*buf + i, "{SEQ:",  5) == 0)) {
                at = i;
                break;
            }
        }
        if (at < 0) break;

        if (n == MAX_PLACEHOLDERS) {
            fprintf(stderr, "Error: '%s' has more than %d placeholders\n",
                    path, MAX_PLACEHOLDERS);
            free(phs);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 8;
            placeholder_t *grown = realloc(phs, (size_t)cap * sizeof(*phs));
            if (!grown) {
                fprintf(stderr, "Error: out of memory\n");
                free(phs);
                return -1;
            }
            phs = grown;
        }
        placeholder_t *ph = &phs[n];
        memset(ph, 0, sizeof(*ph));

        /* find closing } */
        const char *p = *buf + at;
        const char *end = memchr(p, '}', *len - at);
        if (!end) {
            fprintf(stderr, "Error: unclosed placeholder in '%s'\n", path);
            free(phs);
            return -1;
        }
        const int ph_len = (int)(end - p) + 1; /* includes { and } */

        /* parse type and params */
        char tmp[128];
        const int tlen = ph_len < (int)sizeof(tmp) ? ph_len : (int)sizeof(tmp) - 1;
        memcpy(tmp, p, tlen);
        tmp[tlen] = '\0';

        if (strncmp(tmp, "{RAND:", 6) == 0) {
            ph->type = SUB_RAND;
            uint64_t mn = 0, mx = 0;
            if (sscanf(tmp, "{RAND:%lu:%lu}", &mn, &mx) != 2 || mx < mn) {
                fprintf(stderr, "Error: bad {RAND:min:max} syntax in '%s': %s\n", path, tmp);
                free(phs);
                return -1;
            }
            ph->min = mn;
            ph->max = mx;
            ph->width = count_digits(mx);
        } else {
            ph->type = SUB_SEQ;
            uint64_t start = 0;
            if (sscanf(tmp, "{SEQ:%lu}", &start) != 1) {
                fprintf(stderr, "Error: bad {SEQ:start} syntax in '%s': %s\n", path, tmp);
                free(phs);
                return -1;
            }
            ph->min = start;
            ph->max = 0;
            atomic_store(&ph->seq, start);
            /* Width matches digits(start) so the first emitted value has no
             * leading zeros. JSON number fields reject leading zeros per
             * RFC 8259, so anything else silently corrupts POST bodies.
             * Users who need the counter to grow past 10^digits(start)
             * must pick a start with enough digit headroom — e.g.
             * {SEQ:10000001} covers ~89M increments with 8-digit width. */
            ph->width = count_digits(start);
        }
        ph->offset = at;

        /* replace the placeholder text with zero-padded digits; when its
           length and the width differ, the rest of the buffer moves */
        const int delta = ph->width - ph_len;
        if (delta != 0) {
            const int new_len = *len + delta;
            char *new_buf = malloc((size_t)new_len + 1);
            if (!new_buf) {
                fprintf(stderr, "Error: out of memory\n");
                free(phs);
                return -1;
            }
            memcpy(new_buf, *buf, at);
            memset(new_buf + at, '0', ph->width);
            memcpy(new_buf + at + ph->width, *buf + at + ph_len, *len - at - ph_len);
            new_buf[new_len] = '\0';
            free(*buf);
            *buf = new_buf;
            *len = new_len;
        } else {
            memset(*buf + at, '0', ph->width);
        }
        from = at + ph->width;
        n++;
    }

    *out = phs;
    *num = n;
    return 0;
}

static char *load_file(const char *path, int *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "Error: cannot open raw request file '%s'\n", path);
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    const long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    /* one byte more, NUL: the Host header fallback reads it with strstr */
    char *buf = malloc(sz + 1);
    if (!buf) {
        fprintf(stderr, "Error: out of memory reading '%s'\n", path);
        fclose(f);
        return NULL;
    }
    if ((long)fread(buf, 1, sz, f) != sz) {
        fprintf(stderr, "Error: failed to read '%s'\n", path);
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    buf[sz] = '\0';
    *out_len = (int)sz;
    return buf;
}

static void free_paths(char **paths, const int n)
{
    for (int i = 0; i < n; i++)
        free(paths[i]);
    free(paths);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* --raw: the comma-separated list, empty fields skipped */
static int split_raw_list(const char *list, char ***out, int *count)
{
    char **paths = NULL;
    int n = 0, cap = 0;
    char *dup = strdup(list);
    if (!dup) { fprintf(stderr, "Error: out of memory\n"); return -1; }
    char *saveptr;
    for (char *tok = strtok_r(dup, ",", &saveptr); tok; tok = strtok_r(NULL, ",", &saveptr)) {
        if (n == MAX_TEMPLATES) {
            fprintf(stderr, "Error: at most %d --raw templates supported (got more)\n",
                    MAX_TEMPLATES);
            free(dup); free_paths(paths, n);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = realloc(paths, (size_t)cap * sizeof(*paths));
            if (!grown) { fprintf(stderr, "Error: out of memory\n"); free(dup); free_paths(paths, n); return -1; }
            paths = grown;
        }
        if (!(paths[n] = strdup(tok))) {
            fprintf(stderr, "Error: out of memory\n");
            free(dup); free_paths(paths, n);
            return -1;
        }
        n++;
    }
    free(dup);
    *out = paths;
    *count = n;
    return 0;
}

/* --raw-dir: every regular file in the directory whose name does not start
   with '.', sorted by name in byte order - so a run takes the same templates
   in the same order on any machine and any filesystem */
static int list_raw_dir(const char *dir, char ***out, int *count)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "Error: --raw-dir: cannot open '%s' (%s)\n", dir, strerror(errno));
        return -1;
    }
    char **paths = NULL;
    int n = 0, cap = 0;
    const size_t dlen = strlen(dir);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.')
            continue;
        const size_t plen = dlen + 1 + strlen(e->d_name) + 1;
        char *path = malloc(plen);
        if (!path) { fprintf(stderr, "Error: out of memory\n"); closedir(d); free_paths(paths, n); return -1; }
        snprintf(path, plen, "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            free(path);
            continue;
        }
        if (n == MAX_TEMPLATES) {
            fprintf(stderr, "Error: --raw-dir %s holds more than %d templates\n", dir, MAX_TEMPLATES);
            free(path); closedir(d); free_paths(paths, n);
            return -1;
        }
        if (n == cap) {
            cap = cap ? cap * 2 : 256;
            char **grown = realloc(paths, (size_t)cap * sizeof(*paths));
            if (!grown) { fprintf(stderr, "Error: out of memory\n"); free(path); closedir(d); free_paths(paths, n); return -1; }
            paths = grown;
        }
        paths[n++] = path;
    }
    closedir(d);
    /* the same directory prefix on every path: their order is the names'.
       An empty directory leaves paths NULL, which qsort may not be given */
    if (n > 1)
        qsort(paths, n, sizeof(*paths), cmp_str);
    *out = paths;
    *count = n;
    return 0;
}

/* Whether a request's method is idempotent (RFC 9110 9.2.2), so a client may
   send it again when the connection closes before any response */
static int idempotent_method(const char *req, const int len)
{
    static const char *const methods[] = { "GET", "HEAD", "OPTIONS", "TRACE", "PUT", "DELETE" };
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
        const int n = (int)strlen(methods[i]);
        if (len > n && memcmp(req, methods[i], n) == 0 && req[n] == ' ')
            return 1;
    }
    return 0;
}

static int build_pipeline_from_raw(const char *raw, int raw_len,
                                   int pipeline_depth, request_tpl_t *tpl)
{
    tpl->request_len  = raw_len;
    tpl->pipeline_len = raw_len * pipeline_depth;
    tpl->pipeline_buf = malloc(tpl->pipeline_len);
    if (!tpl->pipeline_buf) {
        fprintf(stderr, "Error: out of memory building pipeline\n");
        return -1;
    }
    memcpy(tpl->pipeline_buf, raw, raw_len);
    for (int i = 1; i < pipeline_depth; i++)
        memcpy(tpl->pipeline_buf + i * raw_len, raw, raw_len);
    return 0;
}

/* No URL: the target is host:port from the Host header of the first file */
static int target_from_host_header(options_t *o, const char *raw)
{
    const char *host_hdr = strstr(raw, "Host: ");
    if (!host_hdr) host_hdr = strstr(raw, "host: ");
    if (!host_hdr)
        return 0;
    host_hdr += 6;
    const char *eol = strstr(host_hdr, "\r\n");
    int hlen = eol ? (int)(eol - host_hdr) : (int)strlen(host_hdr);
    if (hlen >= (int)sizeof(o->host)) hlen = sizeof(o->host) - 1;
    memcpy(o->host, host_hdr, hlen);
    o->host[hlen] = '\0';
    char *colon = strchr(o->host, ':');
    if (colon) {
        *colon = '\0';
        o->port = atoi(colon + 1);
    }
    o->addr.sin_port = htons(o->port);
    return options_resolve(o->host, &o->addr);
}

static int load_raw(options_t *o, request_tpl_t **out, int *num)
{
    /* --raw's list, or every template file in --raw-dir */
    char **paths = NULL;
    int count = 0;
    if ((o->raw_dir ? list_raw_dir(o->raw_dir, &paths, &count)
                    : split_raw_list(o->raw_files, &paths, &count)) != 0)
        return -1;
    /* strtok_r skips empty fields, so --raw "" and --raw ",,," both get
       here with nothing loaded. num_templates is a divisor in
       start_connect's template assignment, so zero is a SIGFPE. */
    if (count == 0) {
        if (o->raw_dir)
            fprintf(stderr, "Error: --raw-dir %s holds no template files\n", o->raw_dir);
        else
            fprintf(stderr, "Error: --raw listed no template files\n");
        free(paths);
        return -1;
    }

    request_tpl_t *templates = calloc(count, sizeof(request_tpl_t));
    if (!templates) { fprintf(stderr, "Error: out of memory\n"); free_paths(paths, count); return -1; }
    *out = templates;
    for (int f = 0; f < count; f++) {
        int raw_len;
        char *raw = load_file(paths[f], &raw_len);
        if (!raw || (!o->url && f == 0 && target_from_host_header(o, raw) < 0)) {
            free(raw); free_paths(paths, count); return -1;
        }
        /* Every {RAND:min:max} and {SEQ:start} placeholder: substituted in
         * place (may reallocate raw), and listed in the template */
        request_tpl_t *tpl = &templates[f];
        if (scan_placeholders(&raw, &raw_len, &tpl->ph, &tpl->num_ph, paths[f]) != 0) {
            free(raw); free_paths(paths, count); return -1;
        }
        build_pipeline_from_raw(raw, raw_len, o->pipeline_depth, tpl);
        tpl->idempotent = idempotent_method(raw, raw_len);
        *num = f + 1;
        free(raw);
    }
    free_paths(paths, count);
    return 0;
}

int templates_build(options_t *o, request_tpl_t **out, int *num)
{
    *out = NULL;
    *num = 0;
    if (o->raw_files || o->raw_dir)
        return load_raw(o, out, num);

    /* A GET of the URL */
    request_tpl_t *t = calloc(1, sizeof(request_tpl_t));
    if (!t) { fprintf(stderr, "Error: out of memory\n"); return -1; }

    char *single_buf;
    int request_len = http_build_pipeline(o->host, o->port, o->path, 1, &single_buf);
    free(single_buf);

    char *pipeline_buf;
    http_build_pipeline(o->host, o->port, o->path, o->pipeline_depth, &pipeline_buf);

    t->pipeline_buf = pipeline_buf;
    t->request_len  = request_len;
    t->pipeline_len = request_len * o->pipeline_depth;
    t->idempotent   = 1;   /* a GET */
    *out = t;
    *num = 1;
    return 0;
}

void templates_free(request_tpl_t *templates, const int num)
{
    for (int i = 0; i < num; i++) {
        free(templates[i].pipeline_buf);
        free(templates[i].ph);
    }
    free(templates);
}
