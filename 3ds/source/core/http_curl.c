#include "http.h"
#include "log.h"
#include <curl/curl.h>
#include <sys/socket.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#ifdef __3DS__
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#endif

// Each app names itself (spelunkr's condition: a User-Agent containing "spelunkr").
// The 3DS build uses this default; the PC and Switch builds pass their own with -D.
#ifndef SPK_USER_AGENT
#define SPK_USER_AGENT "spelunkr-3ds/1.0 (Nintendo 3DS; unofficial; +https://spelunkr.tv)"
#endif

volatile uint64_t http_total_bytes;   // every body byte received, all connections
static uint8_t warm_sink[8];

typedef struct { uint8_t* p; size_t len, cap; } Fixed;

struct Http {
    CURL*   curl;
    char    ca[256];
    char    err[CURL_ERROR_SIZE];
    int64_t server_ms;
    volatile int* cancel;
    CURLM*  multi;          // parallel range reads (owned by the "primary" client)
    int warming, warmed;   // extra connections being / already connected early
    // Warm-up bookkeeping lives with the primary client (not in globals), so two
    // tuners running at once (PC: the old channel winding down while the new one
    // starts) can't take each other's connections out of their multi handles.
    struct Http* warm_hs[4];
    int warm_n, warm_ok;
    Fixed warm_f[4];
    time_t last_use;        // when this client last started a request (idle connections go stale)
};

// The 3DS network service gives each socket tiny buffers by default, which
// keeps the TCP window small and throttles downloads from far-away servers.
// 48 KiB measured fastest on a New 3DS; 64 KiB and up breaks connections
// (FBI Reloaded / 3dsDL / NSA measurements). Must be set before connect.
#define SOCK_BUF (48 * 1024)
static int sockopt_cb(void* u, curl_socket_t fd, curlsocktype purpose) {
    (void)u; (void)purpose;
    int size = SOCK_BUF;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    return CURL_SOCKOPT_OK;
}

static int progress_cb(void* u, curl_off_t dt, curl_off_t dn, curl_off_t ut, curl_off_t un) {
    (void)dt; (void)dn; (void)ut; (void)un;
    Http* h = u;
    return h->cancel && *h->cancel;   // nonzero aborts the transfer
}

typedef struct { char* p; size_t len, cap, max; int overflow; } Sink;

static size_t sink_write(char* d, size_t sz, size_t n, void* u) {
    http_total_bytes += sz * n;   // live download meter (STATS tab)
    Sink* s = u; size_t add = sz * n;
    if (s->len + add + 1 > s->max) { s->overflow = 1; return 0; }
    if (s->len + add + 1 > s->cap) {
        size_t cap = s->cap ? s->cap : 65536;
        while (cap < s->len + add + 1) cap *= 2;
        char* np = realloc(s->p, cap);
        if (!np) return 0;
        s->p = np; s->cap = cap;
    }
    memcpy(s->p + s->len, d, add); s->len += add; s->p[s->len] = 0;
    return add;
}

static size_t fixed_write(char* d, size_t sz, size_t n, void* u) {
    http_total_bytes += sz * n;   // live download meter (STATS tab)
    Fixed* f = u; size_t add = sz * n;
    size_t room = f->cap - f->len;
    size_t take = add < room ? add : room;     // ignore anything past the requested range
    memcpy(f->p + f->len, d, take); f->len += take;
    return add;
}

// Seconds since 1970 for a UTC date (mo 0-11), via days-from-civil (Howard Hinnant).
static int64_t unix_seconds(int y, int mo, int d, int H, int M, int S) {
    int yy = y - (mo < 2), era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400), mp = (unsigned)((mo + 10) % 12);   // March = 0
    unsigned doy = (153 * mp + 2) / 5 + (unsigned)d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    return days * 86400 + H * 3600 + M * 60 + S;
}

static int64_t parse_http_date(const char* v) {
    // "Thu, 19 Nov 2026 22:31:07 GMT"
    static const char* mon[] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
    int d, y, H, M, S; char ms[4];
    if (sscanf(v, "%*3s, %d %3s %d %d:%d:%d", &d, ms, &y, &H, &M, &S) != 6) return 0;
    int mo = -1;
    for (int i = 0; i < 12; i++) if (!strncasecmp(ms, mon[i], 3)) mo = i;
    if (mo < 0) return 0;
    return unix_seconds(y, mo, d, H, M, S) * 1000;
}

// Real time minus the console's clock (s), from the last Date header any server sent.
// Many 3DS clocks are set to local time (5 h off, here) or never set at all.
static volatile int32_t clock_fix_s;
static volatile int clock_fix_known;

static size_t header_cb(char* d, size_t sz, size_t n, void* u) {
    Http* h = u; size_t len = sz * n;
    if (len > 6 && !strncasecmp(d, "date:", 5)) {
        char tmp[96]; size_t k = len - 5 < sizeof(tmp) - 1 ? len - 5 : sizeof(tmp) - 1;
        memcpy(tmp, d + 5, k); tmp[k] = 0;
        char* p = tmp; while (*p == ' ') p++;
        int64_t t = parse_http_date(p);
        if (t) {
            h->server_ms = t;
            clock_fix_s = (int32_t)(t / 1000 - (int64_t)time(NULL));
            clock_fix_known = 1;
        }
    }
    return len;
}

#ifdef __3DS__
// HTTPS certificates have "valid from / until" dates, and mbedTLS checks them against
// the console's clock. A 3DS clock set to local time (or never set) then rejects any
// certificate renewed in the last few hours, or every certificate if it's years off:
// audio.spelunkr.tv's new one (valid from 23:00 UTC) failed all evening on a console
// 5 h behind UTC - no break music - and a badly set clock means "can't reach spelunkr.tv"
// with working Wi-Fi. So the dates are checked against the servers' clock instead (the
// Date header of any reply); before the first reply they aren't judged. The rest of the
// check - a trusted chain, the right host name - is unchanged.
static int tls_verify_cb(void* u, mbedtls_x509_crt* crt, int depth, uint32_t* flags) {
    (void)u; (void)depth;
    const uint32_t dates = MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE;
    if (!(*flags & dates)) return 0;
    if (clock_fix_known) {
        int64_t now = (int64_t)time(NULL) + clock_fix_s;
        int64_t from = unix_seconds(crt->valid_from.year, crt->valid_from.mon - 1, crt->valid_from.day,
                                    crt->valid_from.hour, crt->valid_from.min, crt->valid_from.sec);
        int64_t to = unix_seconds(crt->valid_to.year, crt->valid_to.mon - 1, crt->valid_to.day,
                                  crt->valid_to.hour, crt->valid_to.min, crt->valid_to.sec);
        if (now + 3600 < from || now - 3600 > to) return 0;    // outside its dates by real time too: keep the error
    }
    static int told;
    if (!told) { told = 1; log_printf("tls: the console clock is off (%+ld s) - certificate dates checked against the server clock", (long)clock_fix_s); }
    *flags &= ~dates;
    return 0;
}
static CURLcode ssl_ctx_cb(CURL* c, void* ssl_conf, void* u) {
    (void)c; (void)u;
    mbedtls_ssl_conf_verify((mbedtls_ssl_config*)ssl_conf, tls_verify_cb, NULL);
    return CURLE_OK;
}
#endif

// Optional (PC/Switch): one shared cache of DNS answers and TLS sessions for every
// connection. A new connection to an archive.org server it has met before can then
// resume TLS instead of a full handshake (seen taking 1-4 s on the Switch's Wi-Fi).
// Off unless the app calls http_enable_share() (the 3DS doesn't).
static CURLSH* g_share;
static void (*g_share_lock)(int), (*g_share_unlock)(int);
static void share_lock(CURL* c, curl_lock_data d, curl_lock_access a, void* u) { (void)c; (void)a; (void)u; g_share_lock((int)d); }
static void share_unlock(CURL* c, curl_lock_data d, void* u) { (void)c; (void)u; g_share_unlock((int)d); }
void http_enable_share(void (*lock)(int data), void (*unlock)(int data)) {
    if (g_share || !lock || !unlock) return;
    CURLSH* sh = curl_share_init();
    if (!sh) return;
    g_share_lock = lock; g_share_unlock = unlock;
    curl_share_setopt(sh, CURLSHOPT_LOCKFUNC, share_lock);
    curl_share_setopt(sh, CURLSHOPT_UNLOCKFUNC, share_unlock);
    curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
    curl_share_setopt(sh, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
    g_share = sh;
}

static void common(Http* h, const char* url) {
    curl_easy_reset(h->curl);
    curl_easy_setopt(h->curl, CURLOPT_URL, url);
    if (g_share) curl_easy_setopt(h->curl, CURLOPT_SHARE, g_share);
    curl_easy_setopt(h->curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(h->curl, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(h->curl, CURLOPT_USERAGENT, SPK_USER_AGENT);   // (spelunkr's data host turns away unnamed requests)
    curl_easy_setopt(h->curl, CURLOPT_ERRORBUFFER, h->err);
    curl_easy_setopt(h->curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(h->curl, CURLOPT_LOW_SPEED_LIMIT, 512L);   // abort stalled transfers
    curl_easy_setopt(h->curl, CURLOPT_LOW_SPEED_TIME, 8L);     // a dropped connection (e.g. sleep) fails fast
    curl_easy_setopt(h->curl, CURLOPT_ACCEPT_ENCODING, "");      // gzip for JSON
    curl_easy_setopt(h->curl, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(h->curl, CURLOPT_HEADERDATA, h);
    // Keep at most ONE idle connection per handle. Every tape lives on a different
    // archive.org server, and curl kept up to 5 old ones open per handle: with three
    // download connections plus guide/chat/reactions, the 3DS ran out of sockets and
    // new connections failed instantly ("Couldn't connect ... after 0 ms").
    curl_easy_setopt(h->curl, CURLOPT_MAXCONNECTS, 1L);
    curl_easy_setopt(h->curl, CURLOPT_NOSIGNAL, 1L);
    if (h->ca[0]) curl_easy_setopt(h->curl, CURLOPT_CAINFO, h->ca);
#ifdef __3DS__
    curl_easy_setopt(h->curl, CURLOPT_SSL_CTX_FUNCTION, ssl_ctx_cb);   // certificate dates vs the real clock
#endif
    curl_easy_setopt(h->curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h->curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(h->curl, CURLOPT_XFERINFODATA, h);
    curl_easy_setopt(h->curl, CURLOPT_BUFFERSIZE, 128L * 1024);
    curl_easy_setopt(h->curl, CURLOPT_SOCKOPTFUNCTION, sockopt_cb);
    curl_easy_setopt(h->curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(h->curl, CURLOPT_TCP_KEEPALIVE, 1L);
    // A connection left idle while the buffer was full (20-30 s between refills) can be dead
    // without curl knowing: archive.org's front ends drop idle clients. Reusing one cost a
    // LOW_SPEED timeout (8 s of nothing, then "Lost the signal") in the Switch logs of
    // 2026-12-02; after a long idle a fresh connection (about 0.3 s) is the safe bet.
    time_t now = time(NULL);
    if (h->last_use && now - h->last_use >= 18) curl_easy_setopt(h->curl, CURLOPT_FRESH_CONNECT, 1L);
    h->last_use = now;
    h->err[0] = 0;
}

Http* http_new(const char* ca_path) {
    static int inited;
    if (!inited) { curl_global_init(CURL_GLOBAL_DEFAULT); inited = 1; }
    Http* h = calloc(1, sizeof(Http));
    if (!h) return NULL;
    h->curl = curl_easy_init();
    if (!h->curl) { free(h); return NULL; }
    if (ca_path) snprintf(h->ca, sizeof(h->ca), "%s", ca_path);
    return h;
}

// Drop every open connection (keeps the CA path and cancel flag). After Wi-Fi
// drops - sleep, lid closed - kept connections can be dead and keep failing
// even once Wi-Fi is back; a reset makes the next request start fresh.
void http_reset(Http* h) {
    if (!h) return;
    if (h->multi) { curl_multi_cleanup(h->multi); h->multi = NULL; }
    if (h->curl) curl_easy_cleanup(h->curl);
    h->curl = curl_easy_init();
    h->warming = h->warmed = 0;
}

// Bumped whenever Wi-Fi comes back; threads compare it with the value they
// last saw and reset their connections when it changes.
volatile int http_net_epoch;

void http_free(Http* h) {
    if (!h) return;
    if (h->multi) curl_multi_cleanup(h->multi);
    curl_easy_cleanup(h->curl);
    free(h);
}

int http_get(Http* h, const char* url, char** body, size_t* len, size_t max_bytes) {
    Sink s = { NULL, 0, 0, max_bytes ? max_bytes : (size_t)64 << 20, 0 };
    common(h, url);
    curl_easy_setopt(h->curl, CURLOPT_WRITEFUNCTION, sink_write);
    curl_easy_setopt(h->curl, CURLOPT_WRITEDATA, &s);
    CURLcode rc = curl_easy_perform(h->curl);
    long status = 0;
    curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK || status < 200 || status >= 300) {
        if (!h->err[0]) snprintf(h->err, sizeof(h->err), s.overflow ? "response too large" : "HTTP %ld", status);
        free(s.p);
        return rc == CURLE_OK ? (int)status : -1;
    }
    if (!s.p) { s.p = malloc(1); if (s.p) s.p[0] = 0; }
    *body = s.p;
    if (len) *len = s.len;
    return (int)status;
}

static size_t discard_write(char* d, size_t sz, size_t n, void* u) { (void)d; (void)u; return sz * n; }

int http_post(Http* h, const char* url, const char* const* headers, const char* body) {
    common(h, url);
    struct curl_slist* list = NULL;
    for (int i = 0; headers && headers[i]; i++) list = curl_slist_append(list, headers[i]);
    curl_easy_setopt(h->curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h->curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h->curl, CURLOPT_WRITEFUNCTION, discard_write);
    CURLcode rc = curl_easy_perform(h->curl);
    long status = 0;
    curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(list);
    if (rc != CURLE_OK) return -1;
    return (int)status;
}

int http_post_body(Http* h, const char* url, const char* const* headers, const char* body, char** resp, size_t max_bytes) {
    Sink sk = { NULL, 0, 0, max_bytes ? max_bytes : (size_t)1 << 20, 0 };
    common(h, url);
    struct curl_slist* list = NULL;
    for (int i = 0; headers && headers[i]; i++) list = curl_slist_append(list, headers[i]);
    curl_easy_setopt(h->curl, CURLOPT_HTTPHEADER, list);
    curl_easy_setopt(h->curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(h->curl, CURLOPT_WRITEFUNCTION, sink_write);
    curl_easy_setopt(h->curl, CURLOPT_WRITEDATA, &sk);
    CURLcode rc = curl_easy_perform(h->curl);
    long status = 0;
    curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(list);
    if (rc != CURLE_OK) { free(sk.p); return -1; }
    if (!sk.p) { sk.p = malloc(1); if (sk.p) sk.p[0] = 0; }
    *resp = sk.p;
    return (int)status;
}

int http_range(Http* h, const char* url, uint64_t off, void* buf, uint32_t len) {
    char range[64];
    snprintf(range, sizeof(range), "%llu-%llu", (unsigned long long)off, (unsigned long long)(off + len - 1));
    Fixed f = { buf, 0, len };
    common(h, url);
    curl_easy_setopt(h->curl, CURLOPT_RANGE, range);
    curl_easy_setopt(h->curl, CURLOPT_ACCEPT_ENCODING, NULL);     // never compress byte ranges
    curl_easy_setopt(h->curl, CURLOPT_WRITEFUNCTION, fixed_write);
    curl_easy_setopt(h->curl, CURLOPT_WRITEDATA, &f);
    CURLcode rc = curl_easy_perform(h->curl);
    long status = 0, conns = 0;
    curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &status);
    curl_easy_getinfo(h->curl, CURLINFO_NUM_CONNECTS, &conns);
    curl_off_t total_us = 0, tls_us = 0;
    curl_easy_getinfo(h->curl, CURLINFO_TOTAL_TIME_T, &total_us);
    curl_easy_getinfo(h->curl, CURLINFO_APPCONNECT_TIME_T, &tls_us);
    if (conns > 0)
        log_printf("http: new connection (handshake %.0f ms)", tls_us / 1000.0);
    if (total_us > 1500000 && f.len > 0)
        log_printf("http: %.0f KB in %.1f s = %.0f KB/s%s", f.len / 1024.0, total_us / 1e6,
                   f.len / 1024.0 / (total_us / 1e6), conns > 0 ? " (incl. new connection)" : "");
    if (rc != CURLE_OK) { if (rc != CURLE_ABORTED_BY_CALLBACK) log_printf("http: range failed: %s", curl_easy_strerror(rc)); return -1; }
    if (status == 416) return 0;                                   // past EOF
    if (status != 206) {                                           // server ignored Range: refuse
        snprintf(h->err, sizeof(h->err), "range not supported (HTTP %ld)", status);
        return -1;
    }
    return (int)f.len;
}

// Several byte ranges in ONE request ("Range: bytes=a-b,c-d,..."); the server
// answers with a multipart/byteranges body (archive.org does, up to ~120 ranges).
// The ranges' bytes land in `out` back to back, in the order asked. Slideshow
// mode uses it to fetch a tape's scattered audio without the video in between.
typedef struct { char* p; size_t n, cap, limit; } Grow;
static size_t grow_write(char* d, size_t sz, size_t n, void* u) {
    Grow* g = u; size_t k = sz * n;
    http_total_bytes += k;
    if (g->n + k > g->limit) return 0;                               // a whole file instead of parts: stop
    if (g->n + k > g->cap) {
        size_t c = g->cap ? g->cap * 2 : 65536; while (c < g->n + k) c *= 2;
        char* q = realloc(g->p, c); if (!q) return 0; g->p = q; g->cap = c;
    }
    memcpy(g->p + g->n, d, k); g->n += k;
    return k;
}
typedef struct { char ctype[160]; char crange[96]; } MultiHdr;
static size_t multi_header(char* d, size_t sz, size_t n, void* u) {
    MultiHdr* h = u; size_t k = sz * n;
    if (k > 14 && !strncasecmp(d, "Content-Type:", 13)) { size_t m = k - 13 < sizeof(h->ctype) - 1 ? k - 13 : sizeof(h->ctype) - 1; memcpy(h->ctype, d + 13, m); h->ctype[m] = 0; }
    if (k > 15 && !strncasecmp(d, "Content-Range:", 14)) { size_t m = k - 14 < sizeof(h->crange) - 1 ? k - 14 : sizeof(h->crange) - 1; memcpy(h->crange, d + 14, m); h->crange[m] = 0; }
    return k;
}
// copy part [ps, pe] into whichever asked ranges it overlaps
static void multi_place(const uint64_t* off, const uint32_t* len, int n, uint8_t* out, uint64_t ps, uint64_t pe, const char* data, uint64_t* filled) {
    uint64_t pos = 0;
    for (int i = 0; i < n; i++) {
        uint64_t a = off[i], b = off[i] + len[i] - 1;
        uint64_t lo = a > ps ? a : ps, hi = b < pe ? b : pe;
        if (lo <= hi) { memcpy(out + pos + (lo - a), data + (lo - ps), (size_t)(hi - lo + 1)); *filled += hi - lo + 1; }
        pos += len[i];
    }
}
int http_range_multi(Http* h, const char* url, int n, const uint64_t* off, const uint32_t* len, uint8_t* out) {
    if (n <= 0) return 0;
    uint64_t want = 0;
    for (int i = 0; i < n; i++) want += len[i];
    size_t rl = (size_t)n * 44 + 16;
    char* range = malloc(rl);
    if (!range) return -1;
    size_t w = 0;
    for (int i = 0; i < n; i++)
        w += (size_t)snprintf(range + w, rl - w, "%s%llu-%llu", i ? "," : "", (unsigned long long)off[i], (unsigned long long)(off[i] + len[i] - 1));
    Grow g = { NULL, 0, 0, (size_t)want + (size_t)n * 200 + 4096 };
    MultiHdr mh; memset(&mh, 0, sizeof(mh));
    common(h, url);
    curl_easy_setopt(h->curl, CURLOPT_RANGE, range);
    curl_easy_setopt(h->curl, CURLOPT_ACCEPT_ENCODING, NULL);
    curl_easy_setopt(h->curl, CURLOPT_WRITEFUNCTION, grow_write);
    curl_easy_setopt(h->curl, CURLOPT_WRITEDATA, &g);
    curl_easy_setopt(h->curl, CURLOPT_HEADERFUNCTION, multi_header);
    curl_easy_setopt(h->curl, CURLOPT_HEADERDATA, &mh);
    CURLcode rc = curl_easy_perform(h->curl);
    curl_easy_setopt(h->curl, CURLOPT_HEADERFUNCTION, NULL);     // back to normal for the next request
    curl_easy_setopt(h->curl, CURLOPT_HEADERDATA, NULL);
    long status = 0;
    curl_easy_getinfo(h->curl, CURLINFO_RESPONSE_CODE, &status);
    free(range);
    uint64_t filled = 0;
    if (rc == CURLE_OK && status == 206) {
        const char* bnd = strstr(mh.ctype, "boundary=");
        if (bnd) {
            char b[100]; int bl = 0; bnd += 9; if (*bnd == '"') bnd++;
            while (bnd[bl] && bnd[bl] != '"' && bnd[bl] != '\r' && bnd[bl] != '\n' && bnd[bl] != ';' && bl < 98) { b[bl] = bnd[bl]; bl++; }
            b[bl] = 0;
            char* p = g.p; char* end = g.p + g.n;
            while (p && p < end) {
                char* m = NULL;                                      // next "--boundary"
                for (char* q = p; q + bl + 2 <= end; q++) if (q[0] == '-' && q[1] == '-' && !memcmp(q + 2, b, (size_t)bl)) { m = q; break; }
                if (!m) break;
                char* hs = m + 2 + bl;
                if (hs + 2 <= end && hs[0] == '-' && hs[1] == '-') break; // closing boundary
                char* he = NULL;
                for (char* q = hs; q + 4 <= end; q++) if (!memcmp(q, "\r\n\r\n", 4)) { he = q; break; }
                if (!he) break;
                unsigned long long ps = 0, pe = 0; int got = 0;
                for (char* q = hs; q < he; q++) if (!strncasecmp(q, "Content-Range:", 14)) { got = sscanf(q + 14, " bytes %llu-%llu", &ps, &pe) == 2; break; }
                char* data = he + 4;
                if (!got || data + (pe - ps + 1) > end) break;
                multi_place(off, len, n, out, ps, pe, data, &filled);
                p = data + (pe - ps + 1);
            }
        } else {                                                     // the server merged them into one range
            unsigned long long ps = 0, pe = 0;
            if (sscanf(mh.crange, " bytes %llu-%llu", &ps, &pe) == 2 && pe - ps + 1 <= g.n) multi_place(off, len, n, out, ps, pe, g.p, &filled);
        }
    }
    free(g.p);
    if (rc != CURLE_OK || status != 206 || filled < want) {
        log_printf("http: multi-range read failed (HTTP %ld, %llu of %llu bytes)", status, (unsigned long long)filled, (unsigned long long)want);
        return -1;
    }
    return (int)want;
}

// Reads [off, off+len) using a and b at the same time, each fetching half.
// Each connection's TCP window is capped (48 KiB on the 3DS), so one
// connection spends part of every round trip waiting; two keep twice as much
// data in flight. Both handles live in a's persistent multi handle so their
// connections (and TLS sessions) stay open between reads. b may be NULL or
// len small: then it's one transfer through the same multi handle.
// Connect the extra connections early: as soon as the tape's storage server is
// known, a 1-byte request on each one does its TLS handshake (2-3 s of 3DS CPU)
// in the background while the first connection reads the index. They run in the
// same multi handle the parallel reads use, so their connections get reused.
void http_warm_begin(Http** hs, int n, const char* url) {
    Http* a = hs[0];
    if (!a || n < 2) return;
    if (!a->multi && !(a->multi = curl_multi_init())) return;
    curl_multi_setopt(a->multi, CURLMOPT_MAXCONNECTS, 3L);
    // A warm-up left over from the last tape (tuned away mid-handshake) is still in the
    // multi handle: take it out first. Left in, it kept running against the old server and
    // the next tape's first parallel read waited on it, then failed with "Timeout was
    // reached" (Switch log 2026-12-01: every re-tune of a channel whose index came from the card).
    for (int i = 0; i < a->warm_n; i++) curl_multi_remove_handle(a->multi, a->warm_hs[i]->curl);
    for (int i = 1; i < n && i < 4 && hs[i]; i++) curl_multi_remove_handle(a->multi, hs[i]->curl);
    a->warm_n = 0; a->warm_ok = 1; a->warming = 0; a->warmed = 0;
    for (int i = 1; i < n && i < 4 && hs[i]; i++) {
        a->warm_f[i].p = warm_sink; a->warm_f[i].len = 0; a->warm_f[i].cap = sizeof(warm_sink);
        common(hs[i], url);
        curl_easy_setopt(hs[i]->curl, CURLOPT_RANGE, "0-0");
        curl_easy_setopt(hs[i]->curl, CURLOPT_ACCEPT_ENCODING, NULL);
        curl_easy_setopt(hs[i]->curl, CURLOPT_WRITEFUNCTION, fixed_write);
        curl_easy_setopt(hs[i]->curl, CURLOPT_WRITEDATA, &a->warm_f[i]);
        if (curl_multi_add_handle(a->multi, hs[i]->curl) == CURLM_OK) a->warm_hs[a->warm_n++] = hs[i];
    }
    a->warming = a->warm_n > 0;
}
// A finished transfer that's one of the warm-ups: take it out; when all are done, mark warm.
static int warm_done(Http* a, CURL* e, CURLcode r) {
    for (int i = 0; i < a->warm_n; i++) if (a->warm_hs[i]->curl == e) {
        curl_multi_remove_handle(a->multi, e);
        if (r != CURLE_OK) a->warm_ok = 0;
        a->warm_hs[i] = a->warm_hs[--a->warm_n];
        if (!a->warm_n) { a->warming = 0; a->warmed = a->warm_ok; a->warm_ok = 1; }
        return 1;
    }
    return 0;
}
static void warm_step(Http* a, int wait_ms) {
    int running = 0;
    curl_multi_perform(a->multi, &running);
    CURLMsg* m; int left;
    while ((m = curl_multi_info_read(a->multi, &left))) if (m->msg == CURLMSG_DONE) warm_done(a, m->easy_handle, m->data.result);
    if (a->warming && wait_ms) curl_multi_wait(a->multi, NULL, 0, wait_ms, NULL);
}
// Called on every read: nudges the handshakes along; a parallel read waits for them.
static void warm_service(Http* a, int finish) {
    if (!a->warming) return;
    if (!finish) { warm_step(a, 0); return; }
    for (int k = 0; k < 150 && a->warming && !(a->cancel && *a->cancel); k++) warm_step(a, 100);   // at most ~15 s
}

// Reads [off, off+len) split across up to 4 connections at once. Each 3DS
// connection can only keep ~48 KB in flight (bigger socket buffers break), so
// one connection tops out around 48 KB / round-trip time; parallel connections
// add up. (A PC keeps megabytes in flight - why the same tape never stalls there.)
int http_range_par(Http** hs_in, int want_n, const char* url, uint64_t off, void* buf, uint32_t len) {
    Http* a = hs_in[0];
    if (!a->multi && !(a->multi = curl_multi_init())) return http_range(a, url, off, buf, len);
    curl_multi_setopt(a->multi, CURLMOPT_MAXCONNECTS, 3L);   // the parallel downloads' pool: no more than it needs
    warm_service(a, want_n > 1 && len >= 128 * 1024);    // a big read waits for the warm-up to finish
    // Several connections only for the bigger reads after the first one: the first
    // window (256 KB right after tuning) would otherwise wait on the other
    // connections' TLS handshakes - 2-3 s of CPU each on a 3DS - before any video.
    // Once the extra connections are warm, any sizable read uses them all (even the
    // first piece of video); before that, only bigger reads do.
    int n = 1;
    if (len > 256 * 1024 || (a->warmed && len >= 128 * 1024)) for (n = 1; n < want_n && n < 4 && hs_in[n]; n++) ;
    uint32_t part = n > 1 ? (len / (uint32_t)n) & ~4095u : len;
    Fixed f[4];
    char range[4][64];
    for (int i = 0; i < n; i++) {
        uint64_t o = off + (uint64_t)part * i;
        uint32_t l = i < n - 1 ? part : len - part * (uint32_t)(n - 1);
        f[i].p = (uint8_t*)buf + (size_t)part * i; f[i].len = 0; f[i].cap = l;
        snprintf(range[i], sizeof(range[i]), "%llu-%llu", (unsigned long long)o, (unsigned long long)(o + l - 1));
        if (i > 0) {                                    // still warming up (a cancelled wait)? it's ours now
            if (!warm_done(a, hs_in[i]->curl, CURLE_ABORTED_BY_CALLBACK)) curl_multi_remove_handle(a->multi, hs_in[i]->curl);
        } else curl_multi_remove_handle(a->multi, hs_in[i]->curl);
        common(hs_in[i], url);
        curl_easy_setopt(hs_in[i]->curl, CURLOPT_RANGE, range[i]);
        curl_easy_setopt(hs_in[i]->curl, CURLOPT_ACCEPT_ENCODING, NULL);
        curl_easy_setopt(hs_in[i]->curl, CURLOPT_WRITEFUNCTION, fixed_write);
        curl_easy_setopt(hs_in[i]->curl, CURLOPT_WRITEDATA, &f[i]);
        curl_multi_add_handle(a->multi, hs_in[i]->curl);
    }
    // Wait for OUR transfers only: warm-ups for the other connections may still be
    // handshaking in the same multi handle, and a quick index read mustn't wait on them.
    int running = 1, done = 0, mine_left = n;
    int fin[4] = { 0, 0, 0, 0 };
    CURLcode res[4] = { CURLE_OK, CURLE_OK, CURLE_OK, CURLE_OK };
    while (mine_left > 0) {
        if (curl_multi_perform(a->multi, &running) != CURLM_OK) break;
        CURLMsg* m; int left;
        while ((m = curl_multi_info_read(a->multi, &left))) {
            if (m->msg != CURLMSG_DONE) continue;
            int mine = 0;
            for (int i = 0; i < n; i++) if (m->easy_handle == hs_in[i]->curl && !fin[i]) { res[i] = m->data.result; fin[i] = 1; mine_left--; mine = 1; }
            if (!mine) warm_done(a, m->easy_handle, m->data.result);
        }
        if (mine_left > 0) curl_multi_wait(a->multi, NULL, 0, 200, NULL);
        if (a->cancel && *a->cancel) break;
    }
    (void)done;
    running = mine_left > 0;
    int ok = 1;
    for (int i = 0; i < n; i++) {
        long status = 0;
        curl_easy_getinfo(hs_in[i]->curl, CURLINFO_RESPONSE_CODE, &status);
        curl_multi_remove_handle(a->multi, hs_in[i]->curl);
        if (running || res[i] != CURLE_OK || (status != 206 && status != 416)) {
            ok = 0;
            if (res[i] != CURLE_OK && res[i] != CURLE_ABORTED_BY_CALLBACK) log_printf("http: range failed: %s", curl_easy_strerror(res[i]));
            else if (!running && status != 206) snprintf(a->err, sizeof(a->err), "range not supported (HTTP %ld)", status);
        }
    }
    if (!ok) return -1;
    uint32_t total = 0;
    for (int i = 0; i < n; i++) {
        total += (uint32_t)f[i].len;
        if (f[i].len < f[i].cap) return (int)total;              // end of file in this part
    }
    return (int)total;
}

int http_range_dual(Http* a, Http* b, const char* url, uint64_t off, void* buf, uint32_t len) {
    Http* hs[2] = { a, b };
    return http_range_par(hs, b ? 2 : 1, url, off, buf, len);
}

int http_resolve(Http* h, const char* url, char* out, size_t out_len) {
    uint8_t one;
    if (http_range(h, url, 0, &one, 1) < 0) return -1;
    char* eff = NULL;
    curl_easy_getinfo(h->curl, CURLINFO_EFFECTIVE_URL, &eff);
    snprintf(out, out_len, "%s", eff ? eff : url);
    return 0;
}

int64_t http_server_time_ms(const Http* h) { return h->server_ms; }
void http_set_cancel(Http* h, volatile int* flag) { h->cancel = flag; }
const char* http_error(const Http* h) { return h->err[0] ? h->err : "network error"; }
