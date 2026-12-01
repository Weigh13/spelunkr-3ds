// Tape index cache: the bytes a tape's index (moov) gave us while opening and
// seeking, kept in a file so the next open of the same tape reads them from the
// card instead of making the same 7-26 round trips to archive.org again.
//
// Header-only (static functions, included by tuner.c), portable C99 + stdio, so
// the PC/Switch builds compile it unchanged; it's off unless the app passes a
// folder in TunerConfig.index_cache_dir.
//
// File: <dir>/<fnv64 of url>.idx =
//   "SPKIDX1\n", u32 url length, url, then records: u64 offset, u32 length, bytes
//   (little-endian). New pieces are appended; on load, pieces already covered
//   by an earlier one are skipped.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>

#define IXC_MAX_BYTES   (6u << 20)     // per tape (median seen 0.8 MB, max 3 MB)
#define IXC_MAX_PIECES  512
#define IXC_MAX_FILES   80             // tapes kept; the oldest go first
#define IXC_MAX_AGE_S   (21 * 24 * 3600)

typedef struct { uint64_t off; uint32_t len; uint8_t* data; } IxPiece;
typedef struct {
    char     path[300];
    IxPiece  p[IXC_MAX_PIECES];
    int      n, saved_n;               // pieces held / pieces already in the file
    uint32_t bytes;
    int      recording;                // open + seek: serve hits, keep misses
    uint32_t hits, misses;
    uint64_t hit_bytes, miss_bytes;
} IxCache;

static uint64_t ixc_fnv(const char* s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 1099511628211ULL; }
    return h;
}
static void ixc_put32(uint8_t* b, uint32_t v) { for (int i = 0; i < 4; i++) b[i] = (uint8_t)(v >> (8 * i)); }
static void ixc_put64(uint8_t* b, uint64_t v) { for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t ixc_get32(const uint8_t* b) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = v << 8 | b[i]; return v; }
static uint64_t ixc_get64(const uint8_t* b) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | b[i]; return v; }

// The piece holding all of [off, off+len), or NULL.
static const IxPiece* ixc_find(const IxCache* c, uint64_t off, uint32_t len) {
    for (int i = 0; i < c->n; i++)
        if (off >= c->p[i].off && off + len <= c->p[i].off + c->p[i].len) return &c->p[i];
    return NULL;
}
// Keeps a copy of bytes just read (if there's room and they're new). 1 if kept.
static int ixc_add(IxCache* c, uint64_t off, const void* data, uint32_t len) {
    if (!len || c->n >= IXC_MAX_PIECES || c->bytes + len > IXC_MAX_BYTES || ixc_find(c, off, len)) return 0;
    uint8_t* d = malloc(len);
    if (!d) return 0;
    memcpy(d, data, len);
    c->p[c->n].off = off; c->p[c->n].len = len; c->p[c->n].data = d;
    c->n++; c->bytes += len;
    return 1;
}
static void ixc_free(IxCache* c) {
    for (int i = 0; i < c->n; i++) free(c->p[i].data);
    c->n = c->saved_n = 0; c->bytes = 0;
}

// Loads the cache for url from dir (empty if there's none, it's stale or it
// doesn't match). now_s: wall clock (0 = don't check age).
static void ixc_load(IxCache* c, const char* dir, const char* url, int64_t now_s) {
    memset(c, 0, sizeof(*c));
    if (!dir || !dir[0] || !url) return;
    snprintf(c->path, sizeof(c->path), "%s/%016llx.idx", dir, (unsigned long long)ixc_fnv(url));
    struct stat st;
    if (stat(c->path, &st) != 0) return;
    if (now_s > 0 && st.st_mtime > 0 && now_s - (int64_t)st.st_mtime > IXC_MAX_AGE_S) { remove(c->path); return; }
    if (st.st_size < 12 || st.st_size > (off_t)(IXC_MAX_BYTES + IXC_MAX_PIECES * 12 + 1024)) { remove(c->path); return; }
    FILE* f = fopen(c->path, "rb");
    if (!f) return;
    size_t size = (size_t)st.st_size;
    uint8_t* b = malloc(size);
    size_t got = b ? fread(b, 1, size, f) : 0;
    fclose(f);
    int ok = got == size && !memcmp(b, "SPKIDX1\n", 8);
    size_t q = 12;
    uint32_t ul = ok ? ixc_get32(b + 8) : 0;
    ok = ok && ul == strlen(url) && 12 + ul <= size && !memcmp(b + 12, url, ul);   // (another tape with the same hash: not ours)
    q += ul;
    while (ok && q + 12 <= size) {
        uint64_t off = ixc_get64(b + q);
        uint32_t len = ixc_get32(b + q + 8);
        if (!len || q + 12 + len > size) break;                    // (a cut-off last record: the rest is fine)
        ixc_add(c, off, b + q + 12, len);
        q += 12 + len;
    }
    free(b);
    if (!ok) { ixc_free(c); return; }
    c->saved_n = c->n;
}

// Keeps the file count in check: deletes the oldest .idx files past the limit.
static void ixc_prune(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct { char name[40]; time_t t; } f[IXC_MAX_FILES + 16];
    int n = 0, extra = 0;
    struct dirent* e;
    while ((e = readdir(d))) {
        size_t k = strlen(e->d_name);
        if (k < 5 || k >= sizeof(f[0].name) || strcmp(e->d_name + k - 4, ".idx")) continue;
        char p[340]; struct stat st;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if (stat(p, &st) != 0) continue;
        if (n < (int)(sizeof(f) / sizeof(f[0]))) { snprintf(f[n].name, sizeof(f[n].name), "%s", e->d_name); f[n].t = st.st_mtime; n++; }
        else extra++;
    }
    closedir(d);
    for (int del = n + extra - IXC_MAX_FILES; del > 0 && n > 0; del--) {
        int o = 0;
        for (int i = 1; i < n; i++) if (f[i].t < f[o].t) o = i;
        char p[340];
        snprintf(p, sizeof(p), "%s/%s", dir, f[o].name);
        remove(p);
        f[o] = f[--n];
    }
}

// How long each step of a save took (ms; filled when a clock is given).
typedef struct { int open_ms, write_ms, close_ms, prune_ms, chunks, slowest_ms, stopped; } IxSaveTimes;

// Appends the pieces read since loading (creating the file if needed).
// Returns the bytes written. now_ms (optional) times each step into *t. Writes go
// in 64 KB pieces; if *cancel becomes nonzero (app exiting) it stops after the
// current piece and keeps what's written (a cut-off last record is skipped on load).
#define IXC_CHUNK (64u * 1024u)
static uint32_t ixc_save(IxCache* c, const char* dir, const char* url, int64_t (*now_ms)(void), IxSaveTimes* t,
                         volatile int* cancel) {
    IxSaveTimes dummy;
    if (!t) t = &dummy;
    memset(t, 0, sizeof(*t));
    if (!c->path[0] || c->n == c->saved_n) return 0;
    int fresh = c->saved_n == 0;
    int64_t t0 = now_ms ? now_ms() : 0;
    FILE* f = fopen(c->path, fresh ? "wb" : "ab");
    if (!f) return 0;
    setvbuf(f, NULL, _IOFBF, 64 * 1024);             // a few big writes, not many small ones
    int64_t t1 = now_ms ? now_ms() : 0;
    uint32_t wrote = 0;
    uint8_t h[12];
    int ok = 1;
    if (fresh) {
        uint32_t ul = (uint32_t)strlen(url);
        memcpy(h, "SPKIDX1\n", 8); ixc_put32(h + 8, ul);
        ok = fwrite(h, 1, 12, f) == 12 && fwrite(url, 1, ul, f) == ul;
    }
    for (int i = c->saved_n; ok && i < c->n && !t->stopped; i++) {
        ixc_put64(h, c->p[i].off); ixc_put32(h + 8, c->p[i].len);
        ok = fwrite(h, 1, 12, f) == 12;
        for (uint32_t q = 0; ok && q < c->p[i].len; ) {
            if (cancel && *cancel) { t->stopped = 1; break; }
            uint32_t k = c->p[i].len - q < IXC_CHUNK ? c->p[i].len - q : IXC_CHUNK;
            int64_t w0 = now_ms ? now_ms() : 0;
            ok = fwrite(c->p[i].data + q, 1, k, f) == k;
            int64_t dw = now_ms ? now_ms() - w0 : 0;
            if (dw > t->slowest_ms) t->slowest_ms = (int)dw;
            t->chunks++;
            q += k;
            if (ok) wrote += k;
        }
    }
    int64_t t2 = now_ms ? now_ms() : 0;
    if (fclose(f) != 0) ok = 0;
    int64_t t3 = now_ms ? now_ms() : 0;
    t->open_ms = (int)(t1 - t0); t->write_ms = (int)(t2 - t1); t->close_ms = (int)(t3 - t2);
    if (t->stopped) return wrote;                    // (kept; the next load reads the complete records)
    if (!ok) { remove(c->path); c->saved_n = 0; return 0; }
    c->saved_n = c->n;
    if (fresh) ixc_prune(dir);
    int64_t t4 = now_ms ? now_ms() : 0;
    t->prune_ms = (int)(t4 - t3);
    return wrote;
}

static void ixc_drop(IxCache* c) {   // the cached bytes didn't work out: forget them
    if (c->path[0]) remove(c->path);
    ixc_free(c);
}
