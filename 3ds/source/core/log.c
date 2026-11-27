#include "log.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>

static FILE* g_log;
// Background writing (log_set_async): lines queue in memory and log_pump() writes
// them to the SD card from a low-priority thread. Writing + flushing each line from
// the screen thread froze the picture whenever the card was busy (another thread
// reading a cached schedule file): ~0.5 s, sometimes 3 s.
// The lock is the platform's own blocking mutex, supplied by the app (log_set_lock):
// a spinlock could hang a 3DS core (a high-priority thread spinning while the
// low-priority holder never gets to run). No lock set = single-threaded use (tests).
static void (*g_lock)(void), (*g_unlock)(void);
static void lk(void) { if (g_lock) g_lock(); }
static void unlk(void) { if (g_unlock) g_unlock(); }
void log_set_lock(void (*lock)(void), void (*unlock)(void)) { g_lock = lock; g_unlock = unlock; }
static int g_async;
#define QCAP 65536
static char g_q[QCAP];
static size_t g_qn;
static int g_dropped;
#define RING 48
static char g_ring[RING][128];
static int g_ring_n, g_ring_head;           // head = next slot to write
static char g_last[160];
static clock_t g_t0;
static long long (*g_now)(void);
static long long g_ms0;

void log_set_clock(long long (*now_ms)(void)) { g_now = now_ms; g_ms0 = now_ms ? now_ms() : 0; }

// One file per session in a logs folder, named so testers' files never collide:
//   <dir>/2026-11-24_18-05_K7QD_bcdcb6d.txt  (start time, console id, build)
// The newest LOG_KEEP sessions are kept (a crash's log survives a few relaunches),
// and a file stops growing at LOG_MAX bytes (with a note) so long runs stay small.
#define LOG_KEEP 12
#define LOG_MAX (6L * 1024 * 1024)
static long g_bytes;
static int g_capped;
static char g_path[300];

static int name_cmp(const void* a, const void* b) { return strcmp(*(const char* const*)a, *(const char* const*)b); }

static void prune(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    char* names[256]; int n = 0;
    struct dirent* e;
    while ((e = readdir(d)) && n < 256) {
        size_t l = strlen(e->d_name);
        if (l > 4 && !strcmp(e->d_name + l - 4, ".txt") && e->d_name[0] >= '0' && e->d_name[0] <= '9') names[n++] = strdup(e->d_name);
    }
    closedir(d);
    qsort(names, (size_t)n, sizeof(names[0]), name_cmp);       // names start with the date: oldest first
    for (int i = 0; i < n; i++) {
        if (i < n - (LOG_KEEP - 1)) { char p[400]; snprintf(p, sizeof(p), "%s/%s", dir, names[i]); remove(p); }
        free(names[i]);
    }
}

void log_open_session(const char* dir, const char* stamp, const char* console_id, const char* build) {
    g_t0 = clock();
    if (!dir) return;
    mkdir(dir, 0777);
    prune(dir);                                                  // room for this one
    snprintf(g_path, sizeof(g_path), "%s/%s_%s_%s.txt", dir, stamp, console_id, build);
    g_log = fopen(g_path, "w");
    g_bytes = 0; g_capped = 0;
}
const char* log_path(void) { return g_path; }

void log_open(const char* path) {
    g_t0 = clock();
    if (!path) return;
    // Keep the file small: start fresh each launch, but keep the previous run.
    char prev[300];
    snprintf(prev, sizeof(prev), "%s.prev", path);
    remove(prev);
    rename(path, prev);
    g_log = fopen(path, "w");
}

void log_printf(const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    lk();
    snprintf(g_last, sizeof(g_last), "%.159s", line);
    double tr = g_now ? (g_now() - g_ms0) / 1000.0 : 0;
    snprintf(g_ring[g_ring_head], sizeof(g_ring[0]), "%6.1f %.118s", tr, line);
    g_ring_head = (g_ring_head + 1) % RING;
    if (g_ring_n < RING) g_ring_n++;
    if (g_log) {
        double t = g_now ? (g_now() - g_ms0) / 1000.0 : (double)(clock() - g_t0) / CLOCKS_PER_SEC;
        if (g_bytes < LOG_MAX && g_async) {             // queue it: the log thread writes it out
            char one[600];
            int w = snprintf(one, sizeof(one), "[%8.2f] %s\n", t, line);
            if (w > (int)sizeof(one) - 1) w = (int)sizeof(one) - 1;
            if (w > 0 && g_qn + (size_t)w <= QCAP) { memcpy(g_q + g_qn, one, (size_t)w); g_qn += (size_t)w; g_bytes += w; }
            else g_dropped++;
        } else if (g_bytes < LOG_MAX) {
            int w = fprintf(g_log, "[%8.2f] %s\n", t, line);
            if (w > 0) g_bytes += w;
            fflush(g_log);
        } else if (!g_capped) {
            g_capped = 1;
            if (g_async) {
                const char* m = "(log reached its size limit - later lines not saved)\n";
                size_t n = strlen(m);
                if (g_qn + n <= QCAP) { memcpy(g_q + g_qn, m, n); g_qn += n; }
            } else {
                fprintf(g_log, "[%8.2f] (log reached its size limit - later lines not saved)\n", t);
                fflush(g_log);
            }
        }
    }
    unlk();
}

void log_set_async(int on) { lk(); g_async = on; unlk(); if (!on) log_pump(); }

// Write the queued lines to the file (called from a background thread; and at exit).
void log_pump(void) {
    static char out[QCAP];
    size_t n; int dropped;
    lk();
    n = g_qn; memcpy(out, g_q, n); g_qn = 0;
    dropped = g_dropped; g_dropped = 0;
    unlk();
    if (!g_log || (!n && !dropped)) return;
    if (n) fwrite(out, 1, n, g_log);
    if (dropped) fprintf(g_log, "(%d log lines dropped - queue full)\n", dropped);
    fflush(g_log);
}

const char* log_last(void) { return g_last; }
int log_line_count(void) { return g_ring_n; }
const char* log_line(int i) {
    if (i < 0 || i >= g_ring_n) return "";
    return g_ring[(g_ring_head - g_ring_n + i + RING) % RING];
}

void log_close(void) {
    log_pump();
    if (g_log) fclose(g_log);
    g_log = NULL;
}
