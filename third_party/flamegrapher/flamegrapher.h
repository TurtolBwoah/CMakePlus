/* flamegrapher.h — write .flamegraph files from C or C++. Single header, MIT.
 *
 * In ONE source file:
 *     #define FLAMEGRAPHER_IMPLEMENTATION
 *     #include "flamegrapher.h"
 * Define FG_USE_ZSTD as well (and link libzstd) to write compressed files;
 * without it files are written uncompressed (the viewer reads both).
 *
 * Model: a merged tree. Every node has a name, an optional detail line, an
 * optional category ("header", "io", ...), a total time in nanoseconds and a
 * step count. Node 0 is the root.
 *
 *     fg_writer *w = fg_new("My build");
 *     const char *path[] = {"app", "src", "main.c"};
 *     uint32_t n = fg_add_stack(w, path, 3, 1500000000ull, 1);   // adds to root + path
 *     fg_set_detail(w, n, "CC src/main.c");
 *     uint32_t h = fg_child(w, n, "stdio.h");
 *     fg_add(w, h, 20000000ull, 1, 0);                           // this node only
 *     fg_set_category(w, h, fg_category(w, "header"));
 *     fg_write_file(w, "build.flamegraph");
 *     fg_free(w);
 *
 * Live spans (single thread): fg_begin(w, "load"); ... fg_end(w);
 */
#if defined(FLAMEGRAPHER_IMPLEMENTATION) && defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS /* fopen in fg_write_file */
#endif
#if defined(FLAMEGRAPHER_IMPLEMENTATION) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 199309L /* clock_gettime under strict -std=c89/c99 */
#endif
#ifndef FLAMEGRAPHER_H
#define FLAMEGRAPHER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fg_writer fg_writer;

fg_writer *fg_new(const char *title);
void fg_free(fg_writer *w);
void fg_set_title(fg_writer *w, const char *title);
void fg_set_root_name(fg_writer *w, const char *name);
/* Wall-clock time of the run; when unset only work time is shown. */
void fg_set_wall_ns(fg_writer *w, uint64_t wall_ns);
/* Category id for `name` (0 for "" or NULL). */
uint32_t fg_category(fg_writer *w, const char *name);
/* The child of `parent` called `name`, created if missing. Root is 0. */
uint32_t fg_child(fg_writer *w, uint32_t parent, const char *name);
/* Adds time and steps to `node`, and to all its ancestors when `propagate`. */
void fg_add(fg_writer *w, uint32_t node, uint64_t ns, uint64_t steps, int propagate);
/* Walks/creates `names[0..n)` below the root and adds to every frame on it and the root. */
uint32_t fg_add_stack(fg_writer *w, const char *const *names, size_t n, uint64_t ns, uint64_t steps);
void fg_set_detail(fg_writer *w, uint32_t node, const char *detail);
void fg_set_category(fg_writer *w, uint32_t node, uint32_t category);
/* Live spans measured with a monotonic clock. */
void fg_begin(fg_writer *w, const char *name);
void fg_end(fg_writer *w);
/* Encodes the file. Returns 0 on success. Free the buffer with free(). */
int fg_write_buffer(fg_writer *w, unsigned char **out, size_t *out_len);
int fg_write_file(fg_writer *w, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* FLAMEGRAPHER_H */

#ifdef FLAMEGRAPHER_IMPLEMENTATION
#ifndef FLAMEGRAPHER_IMPLEMENTED
#define FLAMEGRAPHER_IMPLEMENTED

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef FG_USE_ZSTD
#include <zstd.h>
#endif
#include <time.h> /* no <windows.h>: its min/max macros would leak into the including file */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t name, detail, category, parent;
    uint64_t time, steps;
    uint32_t first_kid, next_sib; /* singly linked children, 0 = none */
} fg__node;

typedef struct {
    uint32_t node;
    uint64_t start;
} fg__span;

typedef struct {
    uint32_t key_a, key_b; /* strings: (hash, idx); children: (parent, name) */
    uint32_t value;
    uint32_t used;
} fg__slot;

struct fg_writer {
    char *title;
    uint64_t wall_ns;
    int has_wall;
    char **strs;
    uint32_t nstrs, capstrs;
    fg__slot *stab; /* string interning, open addressing */
    uint32_t stab_cap;
    fg__node *nodes;
    uint32_t nnodes, capnodes;
    fg__slot *ktab; /* (parent, name) -> child */
    uint32_t ktab_cap;
    uint32_t *cats;
    uint32_t ncats, capcats;
    fg__span *spans;
    uint32_t nspans, capspans;
};

static void *fg__grow(void *p, uint32_t *cap, size_t elem, uint32_t need) {
    uint32_t c = *cap ? *cap : 16;
    while (c < need) c *= 2;
    if (c == *cap) return p;
    p = realloc(p, (size_t)c * elem);
    if (!p) abort();
    *cap = c;
    return p;
}

static char *fg__dup(const char *s) {
    size_t n = strlen(s ? s : "");
    char *d = (char *)malloc(n + 1);
    if (!d) abort();
    memcpy(d, s ? s : "", n + 1);
    return d;
}

static uint32_t fg__hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) h = (h ^ (unsigned char)*s++) * 16777619u;
    return h;
}

static uint32_t fg__mix(uint32_t a, uint32_t b) {
    uint32_t h = a * 0x9E3779B1u ^ (b + 0x7F4A7C15u + (a << 6) + (a >> 2));
    return h ^ (h >> 15);
}

static uint32_t fg__intern(fg_writer *w, const char *s);

static void fg__rehash_strings(fg_writer *w) {
    uint32_t cap = w->stab_cap ? w->stab_cap * 2 : 64, i;
    fg__slot *t = (fg__slot *)calloc(cap, sizeof *t);
    if (!t) abort();
    for (i = 0; i < w->nstrs; ++i) {
        uint32_t h = fg__hash(w->strs[i]), j = h & (cap - 1);
        while (t[j].used) j = (j + 1) & (cap - 1);
        t[j].used = 1; t[j].key_a = h; t[j].value = i;
    }
    free(w->stab);
    w->stab = t; w->stab_cap = cap;
}

static uint32_t fg__intern(fg_writer *w, const char *s) {
    uint32_t h, j;
    if (!s) s = "";
    if ((w->nstrs + 1) * 2 > w->stab_cap) fg__rehash_strings(w);
    h = fg__hash(s);
    j = h & (w->stab_cap - 1);
    while (w->stab[j].used) {
        if (w->stab[j].key_a == h && strcmp(w->strs[w->stab[j].value], s) == 0) return w->stab[j].value;
        j = (j + 1) & (w->stab_cap - 1);
    }
    w->strs = (char **)fg__grow(w->strs, &w->capstrs, sizeof(char *), w->nstrs + 1);
    w->strs[w->nstrs] = fg__dup(s);
    w->stab[j].used = 1; w->stab[j].key_a = h; w->stab[j].value = w->nstrs;
    return w->nstrs++;
}

static void fg__rehash_kids(fg_writer *w) {
    uint32_t cap = w->ktab_cap ? w->ktab_cap * 2 : 64, i;
    fg__slot *t = (fg__slot *)calloc(cap, sizeof *t);
    if (!t) abort();
    for (i = 1; i < w->nnodes; ++i) {
        uint32_t j = fg__mix(w->nodes[i].parent, w->nodes[i].name) & (cap - 1);
        while (t[j].used) j = (j + 1) & (cap - 1);
        t[j].used = 1; t[j].key_a = w->nodes[i].parent; t[j].key_b = w->nodes[i].name; t[j].value = i;
    }
    free(w->ktab);
    w->ktab = t; w->ktab_cap = cap;
}

static uint32_t fg__new_node(fg_writer *w, uint32_t name, uint32_t parent) {
    fg__node *n;
    w->nodes = (fg__node *)fg__grow(w->nodes, &w->capnodes, sizeof(fg__node), w->nnodes + 1);
    n = &w->nodes[w->nnodes];
    memset(n, 0, sizeof *n);
    n->name = name; n->parent = parent;
    return w->nnodes++;
}

fg_writer *fg_new(const char *title) {
    fg_writer *w = (fg_writer *)calloc(1, sizeof *w);
    if (!w) abort();
    w->title = fg__dup(title);
    fg__intern(w, "");
    fg__new_node(w, fg__intern(w, "all"), 0);
    return w;
}

void fg_free(fg_writer *w) {
    uint32_t i;
    if (!w) return;
    for (i = 0; i < w->nstrs; ++i) free(w->strs[i]);
    free(w->strs); free(w->stab); free(w->nodes); free(w->ktab); free(w->cats); free(w->spans); free(w->title);
    free(w);
}

void fg_set_title(fg_writer *w, const char *title) { free(w->title); w->title = fg__dup(title); }
void fg_set_root_name(fg_writer *w, const char *name) { w->nodes[0].name = fg__intern(w, name); }
void fg_set_wall_ns(fg_writer *w, uint64_t wall_ns) { w->wall_ns = wall_ns; w->has_wall = 1; }

uint32_t fg_category(fg_writer *w, const char *name) {
    uint32_t s, i;
    if (!name || !*name) return 0;
    s = fg__intern(w, name);
    for (i = 0; i < w->ncats; ++i) if (w->cats[i] == s) return i + 1;
    w->cats = (uint32_t *)fg__grow(w->cats, &w->capcats, sizeof(uint32_t), w->ncats + 1);
    w->cats[w->ncats++] = s;
    return w->ncats;
}

uint32_t fg_child(fg_writer *w, uint32_t parent, const char *name) {
    uint32_t s = fg__intern(w, name), j, k;
    if ((w->nnodes + 1) * 2 > w->ktab_cap) fg__rehash_kids(w);
    j = fg__mix(parent, s) & (w->ktab_cap - 1);
    while (w->ktab[j].used) {
        if (w->ktab[j].key_a == parent && w->ktab[j].key_b == s) return w->ktab[j].value;
        j = (j + 1) & (w->ktab_cap - 1);
    }
    k = fg__new_node(w, s, parent);
    w->ktab[j].used = 1; w->ktab[j].key_a = parent; w->ktab[j].key_b = s; w->ktab[j].value = k;
    w->nodes[k].next_sib = w->nodes[parent].first_kid;
    w->nodes[parent].first_kid = k;
    return k;
}

void fg_add(fg_writer *w, uint32_t node, uint64_t ns, uint64_t steps, int propagate) {
    for (;;) {
        w->nodes[node].time += ns;
        w->nodes[node].steps += steps;
        if (!propagate || node == 0) break;
        node = w->nodes[node].parent;
    }
}

uint32_t fg_add_stack(fg_writer *w, const char *const *names, size_t n, uint64_t ns, uint64_t steps) {
    uint32_t at = 0;
    size_t i;
    for (i = 0; i < n; ++i) at = fg_child(w, at, names[i]);
    fg_add(w, at, ns, steps, 1);
    return at;
}

void fg_set_detail(fg_writer *w, uint32_t node, const char *detail) {
    w->nodes[node].detail = (detail && *detail) ? fg__intern(w, detail) : 0;
}
void fg_set_category(fg_writer *w, uint32_t node, uint32_t category) { w->nodes[node].category = category; }

static uint64_t fg__now_ns(void) {
#if defined(_WIN32)
    struct timespec ts; /* UCRT: 100 ns resolution */
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

void fg_begin(fg_writer *w, const char *name) {
    uint32_t parent = w->nspans ? w->spans[w->nspans - 1].node : 0;
    uint32_t node = fg_child(w, parent, name);
    w->spans = (fg__span *)fg__grow(w->spans, &w->capspans, sizeof(fg__span), w->nspans + 1);
    w->spans[w->nspans].node = node;
    w->spans[w->nspans].start = fg__now_ns();
    w->nspans++;
}

void fg_end(fg_writer *w) {
    fg__span s;
    uint64_t ns;
    if (!w->nspans) return;
    s = w->spans[--w->nspans];
    ns = fg__now_ns() - s.start;
    fg_add(w, s.node, ns, 0, 0);
    fg_add(w, s.node, 0, 1, 1); /* one more step in every enclosing frame */
    if (!w->nspans) fg_add(w, 0, ns, 0, 0);
}

/* ---- encoding (see docs/format.md) ---- */

typedef struct {
    unsigned char *p;
    size_t len, cap;
} fg__buf;

static void fg__put(fg__buf *b, const void *d, size_t n) {
    if (b->len + n > b->cap) {
        size_t c = b->cap ? b->cap : 256;
        while (c < b->len + n) c *= 2;
        b->p = (unsigned char *)realloc(b->p, c);
        if (!b->p) abort();
        b->cap = c;
    }
    memcpy(b->p + b->len, d, n);
    b->len += n;
}

static void fg__var(fg__buf *b, uint64_t v) {
    unsigned char t[10];
    size_t n = 0;
    while (v >= 0x80) { t[n++] = (unsigned char)(v | 0x80); v >>= 7; }
    t[n++] = (unsigned char)v;
    fg__put(b, t, n);
}

static void fg__str(fg__buf *b, const char *s) {
    size_t n = strlen(s);
    fg__var(b, n);
    fg__put(b, s, n);
}

static const fg_writer *fg__sort_ctx;
static int fg__cmp(const void *a, const void *b) {
    const fg__node *x = &fg__sort_ctx->nodes[*(const uint32_t *)a], *y = &fg__sort_ctx->nodes[*(const uint32_t *)b];
    if (x->time != y->time) return x->time > y->time ? -1 : 1;
    return strcmp(fg__sort_ctx->strs[x->name], fg__sort_ctx->strs[y->name]);
}

int fg_write_buffer(fg_writer *w, unsigned char **out, size_t *out_len) {
    fg__buf body = {0, 0, 0}, file = {0, 0, 0};
    uint32_t i, *stack, top = 0, *kids, nk;
    unsigned char head[6] = {'F', 'L', 'M', 'G', 1, 0};
    fg__var(&body, w->nstrs - 1);
    for (i = 1; i < w->nstrs; ++i) fg__str(&body, w->strs[i]);
    fg__str(&body, w->title);
    fg__var(&body, w->has_wall ? w->wall_ns + 1 : 0);
    fg__var(&body, w->ncats);
    for (i = 0; i < w->ncats; ++i) fg__var(&body, w->cats[i]);
    fg__var(&body, w->nnodes);
    /* Pre-order, children widest first. */
    stack = (uint32_t *)malloc(sizeof(uint32_t) * w->nnodes);
    kids = (uint32_t *)malloc(sizeof(uint32_t) * w->nnodes);
    if (!stack || !kids) abort();
    stack[top++] = 0;
    fg__sort_ctx = w;
    while (top) {
        uint32_t n = stack[--top], k;
        const fg__node *x = &w->nodes[n];
        nk = 0;
        for (k = x->first_kid; k; k = w->nodes[k].next_sib) kids[nk++] = k;
        qsort(kids, nk, sizeof(uint32_t), fg__cmp);
        fg__var(&body, x->name);
        fg__var(&body, x->detail);
        fg__var(&body, x->category);
        fg__var(&body, x->time);
        fg__var(&body, x->steps);
        fg__var(&body, nk);
        while (nk) stack[top++] = kids[--nk];
    }
    free(stack);
    free(kids);
#ifdef FG_USE_ZSTD
    {
        size_t bound = ZSTD_compressBound(body.len), got;
        head[5] = 1;
        fg__put(&file, head, 6);
        if (file.cap < 6 + bound) {
            file.p = (unsigned char *)realloc(file.p, 6 + bound);
            if (!file.p) abort();
            file.cap = 6 + bound;
        }
        got = ZSTD_compress(file.p + 6, bound, body.p, body.len, 9);
        if (ZSTD_isError(got)) { free(body.p); free(file.p); return -1; }
        file.len = 6 + got;
    }
#else
    fg__put(&file, head, 6);
    fg__put(&file, body.p, body.len);
#endif
    free(body.p);
    *out = file.p;
    *out_len = file.len;
    return 0;
}

int fg_write_file(fg_writer *w, const char *path) {
    unsigned char *buf;
    size_t len;
    FILE *f;
    int ok;
    if (fg_write_buffer(w, &buf, &len) != 0) return -1;
#if defined(_MSC_VER)
    if (fopen_s(&f, path, "wb") != 0) f = NULL; /* fopen is deprecated under MSVC */
#else
    f = fopen(path, "wb");
#endif
    if (!f) { free(buf); return -1; }
    ok = fwrite(buf, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    free(buf);
    return ok ? 0 : -1;
}

#ifdef __cplusplus
}
#endif

#endif /* FLAMEGRAPHER_IMPLEMENTED */
#endif /* FLAMEGRAPHER_IMPLEMENTATION */
