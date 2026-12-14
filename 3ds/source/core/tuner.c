#include "tuner.h"
#include "audio.h"
#include "mp4demux.h"
#include "log.h"
#include "idxcache.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAMES_PER_MS (AUDIO_OUT_RATE / 1000.0)
#define LIVE_RESYNC_MS 12000.0       // jump back to live if we fall this far behind

typedef struct {
    TunerSink* sink;
    uint64_t   frames_total;          // audio frames emitted since the stream began
    uint64_t   target, emitted;       // current program's audio budget
    double     skip;                  // leading frames still to drop (precise join)
    char       host[160];             // storage server serving the current tape
    int        mirror_tried;          // already switched servers for this tape
    int        tries;                 // failed attempts on this program so far ("unavailable" only after a few)
    int        gone;                  // the tape answered "not found" (HTTP 404): it may have left archive.org
} Run;

static double now_pts(const Run* r) { return r->frames_total / FRAMES_PER_MS; }
static int stopped(Run* r) { return r->sink->stop(r->sink->user); }

// Every audio frame goes through here: trims the join point, caps the
// program at its scheduled length, and keeps the stream clock exact.
static void emit(void* u, const int16_t* pcm, uint32_t n) {
    Run* r = u;
    if (r->skip >= 1) {
        uint32_t d = r->skip < n ? (uint32_t)r->skip : n;
        pcm += d * AUDIO_OUT_CH; n -= d; r->skip -= d;
    }
    uint64_t room = r->target - r->emitted;
    if (n > room) n = (uint32_t)room;
    if (!n) return;
    r->sink->audio(r->sink->user, now_pts(r), pcm, n);
    r->frames_total += n;
    r->emitted += n;
}

static void pad_silence(Run* r) {
    static const int16_t zero[2048 * AUDIO_OUT_CH];
    r->skip = 0;
    while (r->emitted < r->target && !stopped(r)) {
        uint64_t left = r->target - r->emitted;
        emit(r, zero, left < 2048 ? (uint32_t)left : 2048);
        r->sink->wait_room(r->sink->user);
    }
}

static void rewrite(const TunerConfig* cfg, const char* in, char* out, size_t n) {
    for (int i = 0; cfg && i < 4 && cfg->rewrite_from[i]; i++) {
        size_t k = strlen(cfg->rewrite_from[i]);
        if (!strncmp(in, cfg->rewrite_from[i], k)) { snprintf(out, n, "%s%s", cfg->rewrite_to[i], in + k); return; }
    }
    snprintf(out, n, "%s", in);
}

// ------------------------------------------------------------------ video

// Where each tape's file really lives (after archive.org's redirect), kept for
// a few hours: tuning back to a tape skips the redirect and its TLS handshake.
#define RESOLVE_CACHE 48
static struct { char url[700], final[700]; double at; } rcache[RESOLVE_CACHE];
static int rcache_next;
static const char* rcache_get(const char* url, double now) {
    for (int i = 0; i < RESOLVE_CACHE; i++)
        if (rcache[i].url[0] && !strcmp(rcache[i].url, url) && now - rcache[i].at < 6 * 3600 * 1000.0) return rcache[i].final;
    return NULL;
}
static void rcache_put(const char* url, const char* final, double now) {
    for (int i = 0; i < RESOLVE_CACHE; i++) if (!strcmp(rcache[i].url, url)) { snprintf(rcache[i].final, sizeof(rcache[i].final), "%s", final); rcache[i].at = now; return; }
    int i = rcache_next++ % RESOLVE_CACHE;
    snprintf(rcache[i].url, sizeof(rcache[i].url), "%s", url);
    snprintf(rcache[i].final, sizeof(rcache[i].final), "%s", final);
    rcache[i].at = now;
}
static void rcache_drop(const char* url) {
    for (int i = 0; i < RESOLVE_CACHE; i++) if (!strcmp(rcache[i].url, url)) rcache[i].url[0] = 0;
}

typedef struct { Http* http; Http* http2; Http* http3; const char* url; IxCache* ix; int net_fail; } RangeCtx;
static int range_read(void* c, uint64_t off, void* buf, uint32_t len) {
    RangeCtx* r = c;
    IxCache* ix = r->ix;
    if (ix && ix->recording) {                       // opening / seeking: index bytes we kept last time?
        const IxPiece* p = ixc_find(ix, off, len);
        if (p) { memcpy(buf, p->data + (off - p->off), len); ix->hits++; ix->hit_bytes += len; return (int)len; }
    }
    Http* hs[3] = { r->http, r->http2, r->http2 ? r->http3 : NULL };
    int n = http_range_par(hs, hs[2] ? 3 : hs[1] ? 2 : 1, r->url, off, buf, len);   // parallel connections when configured
    if (n < 0) r->net_fail = 1;
    if (ix && ix->recording && n == (int)len) { ix->misses++; ix->miss_bytes += len; ixc_add(ix, off, buf, len); }
    return n;
}

// The cached index is only used if the tape on archive.org is still the same
// file: the deepest cached piece (sample tables, which change with any re-encode)
// is read again live and compared. One round trip instead of the usual 7-26.
// Returns 1 = same, 0 = changed, -1 = couldn't check (network).
static int ixc_still_valid(IxCache* ix, Http* http, const char* url) {
    const IxPiece* d = NULL;
    for (int i = 0; i < ix->n; i++) if (!d || ix->p[i].off > d->off) d = &ix->p[i];
    if (!d) return 0;
    uint8_t live[64];
    uint32_t k = d->len < sizeof(live) ? d->len : (uint32_t)sizeof(live);
    int got = http_range(http, url, d->off, live, k);
    if (got < 0) return -1;
    return got == (int)k && !memcmp(live, d->data, k);
}
static int range_readv(void* c, int n, const uint64_t* off, const uint32_t* len, uint8_t* out) {
    RangeCtx* r = c;
    return http_range_multi(r->http, r->url, n, off, len, out);         // slideshow audio: many ranges, one request
}

// A tape that won't open: the tuner retries on its own (it usually works on the
// second go - a busy server, a socket not free yet), so keep showing "Tuning..."
// and only say it's unavailable once a few tries have failed.
static void trouble(Run* r, const char* msg) {
    r->sink->message(r->sink->user, r->tries >= 2 ? msg : "Tuning...");
}

// Writing new index pieces to the card: on a background thread when the app
// offers one (3DS logs showed some first-time writes crawling at ~30 KB/s, which
// held up the picture for up to 40 s), otherwise right here.
typedef struct { IxCache* ix; char dir[300]; char url[700]; int64_t (*now_ms)(void); volatile int* cancel; void (*lock)(uint64_t key, int on); } IxSaveJob;
static void ixc_save_job(void* arg) {
    IxSaveJob* j = arg;
    IxSaveTimes t;
    uint32_t new_bytes = 0;
    for (int i = j->ix->saved_n; i < j->ix->n; i++) new_bytes += j->ix->p[i].len;
    int fresh = j->ix->saved_n == 0;
    uint64_t key = ixc_fnv(j->url);
    if (j->lock) j->lock(key, 1);                    // (another save of this tape waits here)
    uint32_t w = ixc_save(j->ix, j->dir, j->url, j->now_ms, &t, j->cancel);
    if (j->lock) j->lock(key, 0);
    if (new_bytes)
        log_printf("index cache: wrote %.0f of %.0f KB to the card (%s file)%s: open %d ms, write %d ms in %d pieces (slowest %d ms), close %d ms, tidy %d ms",
                   w / 1024.0, new_bytes / 1024.0, fresh ? "new" : "existing", t.stopped ? ", stopped early (exiting)" : "",
                   t.open_ms, t.write_ms, t.chunks, t.slowest_ms, t.close_ms, t.prune_ms);
    ixc_free(j->ix);
    free(j->ix);
    free(j);
}
// End of an open: log how the index cache did, hand any new pieces over to be written, free it.
static void ixc_keep(IxCache* ix, const TunerConfig* cfg, const char* url) {
    if (!ix) return;
    uint32_t pending = 0;
    for (int i = ix->saved_n; i < ix->n; i++) pending += ix->p[i].len;
    if (ix->hits || ix->misses)
        log_printf("index cache: %u of %u reads from the card (%.0f KB), %u from archive.org (%.0f KB); %.0f KB to save",
                   (unsigned)ix->hits, (unsigned)(ix->hits + ix->misses), ix->hit_bytes / 1024.0, (unsigned)ix->misses, ix->miss_bytes / 1024.0, pending / 1024.0);
    IxSaveJob* j = pending ? calloc(1, sizeof(IxSaveJob)) : NULL;
    if (j) {
        j->ix = ix;
        snprintf(j->dir, sizeof(j->dir), "%s", cfg->index_cache_dir);
        snprintf(j->url, sizeof(j->url), "%s", url);
        j->now_ms = cfg->now_ms;
        j->cancel = cfg->write_cancel;
        j->lock = cfg->cache_lock;
        if (!cfg->run_later) { ixc_save_job(j); return; }
        if (cfg->run_later(ixc_save_job, j)) return;      // (the job frees everything)
        log_printf("index cache: background writer busy - not saving this one");
        free(j);
    }
    ixc_free(ix);
    free(ix);
}
static void ixc_forget(IxCache* ix, int net_fail) {   // the open failed: don't trust these bytes next time
    if (!ix) return;
    if (ix->hits && !net_fail) {                     // (a network failure isn't the cached bytes' fault)                                  // cached bytes were used: they may be what failed
        log_printf("index cache: open failed after %u cached reads - deleted", (unsigned)ix->hits);
        ixc_drop(ix);
    } else ixc_free(ix);                             // none used (e.g. Wi-Fi dropped): keep the file for next time
    free(ix);
}

// ------------------------------------------------------------------ smaller copies
// A tape too big for this player (or bigger than it would like) often has smaller copies
// on archive.org: the item's own derivatives (name.ia.mp4, name_512kb.mp4, ...), listed in
// the item's metadata with "original" naming the file they were made from. Same tape, same
// length, so the schedule's times still line up. One metadata request per big tape,
// remembered for the session (archive.org isn't asked twice about the same file).

#define SMALL_CACHE 24
static struct { char url[700]; char alt[700]; } small_cache[SMALL_CACHE];
static int small_next;

static void small_forget(const char* url) {        // (its copy failed: don't offer it again)
    for (int i = 0; i < SMALL_CACHE; i++) if (!strcmp(small_cache[i].url, url)) small_cache[i].alt[0] = 0;
}
static void pct_decode(const char* in, size_t n, char* out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        int h1, h2;
        if (in[i] == '%' && i + 2 < n && sscanf(in + i + 1, "%1x%1x", &h1, &h2) == 2) { out[o++] = (char)(h1 * 16 + h2); i += 2; }
        else out[o++] = in[i];
    }
    out[o] = 0;
}
static void pct_encode(const char* in, char* out, size_t cap) {
    static const char* hex = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* p = (const unsigned char*)in; *p && o + 4 < cap; p++) {
        if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || strchr("-_.~/", *p)) out[o++] = (char)*p;
        else { out[o++] = '%'; out[o++] = hex[*p >> 4]; out[o++] = hex[*p & 15]; }
    }
    out[o] = 0;
}
// A string value from one file entry of archive.org's metadata ({"name":"...","width":"640",...}).
static int meta_str(const char* e, const char* end, const char* key, char* out, size_t cap) {
    char k[40]; snprintf(k, sizeof(k), "\"%s\"", key);
    size_t kl = strlen(k);
    for (const char* p = e; p + kl < end; p++) {
        if (memcmp(p, k, kl)) continue;
        const char* q = p + kl;
        while (q < end && (*q == ' ' || *q == ':')) q++;
        if (q >= end) return 0;
        size_t o = 0;
        if (*q == '"') {
            for (q++; q < end && *q != '"'; q++) {
                char c = *q;
                if (c == '\\' && q + 1 < end) {
                    q++;
                    if (*q == 'u' && q + 4 < end) { unsigned v = 0; sscanf(q + 1, "%4x", &v); q += 4; c = v < 0x80 ? (char)v : '?'; }
                    else c = *q == 'n' ? '\n' : *q == 't' ? '\t' : *q;
                }
                if (o + 1 < cap) out[o++] = c;
            }
        } else {
            while (q < end && *q != ',' && *q != '}' && o + 1 < cap) out[o++] = *q++;
        }
        out[o] = 0;
        return 1;
    }
    return 0;
}
static int ends_with_ci(const char* s, const char* suf) {
    size_t a = strlen(s), b = strlen(suf);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) { char x = s[a - b + i], y = suf[i]; if (x >= 'A' && x <= 'Z') x += 32; if (x != y) return 0; }
    return 1;
}

// Finds a smaller H.264 copy of src_url's file that fits lw x lh. 1 = found (alt filled).
static int find_smaller_copy(Http* http, const TunerConfig* cfg, const char* src_url, unsigned cw, unsigned ch,
                             double dur_s, unsigned lw, unsigned lh, char* alt, size_t alt_n) {
    for (int i = 0; i < SMALL_CACHE; i++)
        if (small_cache[i].url[0] && !strcmp(small_cache[i].url, src_url)) {
            if (!small_cache[i].alt[0]) { log_printf("tape: no smaller copy (asked before)"); return 0; }
            snprintf(alt, alt_n, "%s", small_cache[i].alt);
            return 1;
        }
    // https://archive.org/download/<item>/<file path>  ->  https://archive.org/metadata/<item>/files
    const char* d = strstr(src_url, "/download/");
    if (!d) { log_printf("tape: no smaller copy (not an archive.org download link)"); return 0; }
    const char* item = d + 10;
    const char* slash = strchr(item, '/');
    if (!slash || slash == item) return 0;
    const char* q = strchr(slash, '?');
    size_t flen = q ? (size_t)(q - slash - 1) : strlen(slash + 1);
    char file[400], meta[800], murl[800];
    pct_decode(slash + 1, flen, file, sizeof(file));
    snprintf(meta, sizeof(meta), "%.*s/metadata/%.*s/files", (int)(d - src_url), src_url, (int)(slash - item), item);
    rewrite(cfg, meta, murl, sizeof(murl));
    char* body = NULL; size_t len = 0;
    int64_t t0 = cfg && cfg->now_ms ? cfg->now_ms() : 0;
    int rc = http_get(http, murl, &body, &len, 4u << 20);
    int slot = small_next++ % SMALL_CACHE;
    snprintf(small_cache[slot].url, sizeof(small_cache[slot].url), "%s", src_url);
    small_cache[slot].alt[0] = 0;
    if (rc < 200 || rc > 299 || !body) {
        log_printf("tape: couldn't ask archive.org for a smaller copy (HTTP %d %s)", rc, rc < 0 ? http_error(http) : "");
        if (rc < 0) small_cache[slot].url[0] = 0;  // (a network failure: ask again next time)
        free(body);
        return 0;
    }
    // Our own file's length (to match copies against), when listed.
    double own_len = dur_s;
    char best[400] = ""; unsigned best_area = 0; int best_known = 0;
    const char* end = body + len;
    const char* p = strchr(body, '[');
    while (p && p < end) {
        const char* e = strchr(p, '{');
        if (!e) break;
        int depth = 0, instr = 0; const char* x = e;
        for (; x < end; x++) {                      // the end of this entry (strings may hold braces)
            if (instr) { if (*x == '\\') x++; else if (*x == '"') instr = 0; continue; }
            if (*x == '"') instr = 1; else if (*x == '{') depth++; else if (*x == '}' && --depth == 0) break;
        }
        if (x >= end) break;
        char name[400], orig[400] = "", fmt[80] = "", w[16] = "", h[16] = "", ln[32] = "";
        if (meta_str(e, x, "name", name, sizeof(name))) {
            meta_str(e, x, "original", orig, sizeof(orig));
            meta_str(e, x, "format", fmt, sizeof(fmt));
            meta_str(e, x, "width", w, sizeof(w));
            meta_str(e, x, "height", h, sizeof(h));
            meta_str(e, x, "length", ln, sizeof(ln));
            if (!strcmp(name, file)) { double l = atof(ln); if (l > 0) own_len = l; }
            else if (!strcmp(orig, file) && ends_with_ci(name, ".mp4")) {
                unsigned W = (unsigned)atoi(w), H = (unsigned)atoi(h);
                int known = W && H;
                // Sizes not listed: archive.org's own H.264 derivatives are small (<=480 lines).
                if (!known) { W = ends_with_ci(name, "_512kb.mp4") ? 320 : 640; H = ends_with_ci(name, "_512kb.mp4") ? 240 : 480; }
                double l = atof(ln);
                int len_ok = !(l > 0 && own_len > 0) || fabs(l - own_len) <= 3 + own_len * 0.01;
                if (W <= lw && H <= lh && W * H < cw * ch && len_ok &&
                    (W * H > best_area || (W * H == best_area && known > best_known))) {
                    snprintf(best, sizeof(best), "%s", name); best_area = W * H; best_known = known;
                }
                log_printf("tape: copy %.80s (%s, %s) %ux%u%s%s", name, fmt[0] ? fmt : "?", known ? "listed size" : "size not listed",
                           W, H, len_ok ? "" : ", different length", W <= lw && H <= lh ? "" : ", too big too");
            }
        }
        p = x + 1;
    }
    free(body);
    if (!best[0]) { log_printf("tape: no smaller copy on archive.org (%d ms)", cfg && cfg->now_ms ? (int)(cfg->now_ms() - t0) : 0); return 0; }
    char enc[700];
    pct_encode(best, enc, sizeof(enc));
    snprintf(alt, alt_n, "%.*s%s", (int)(slash + 1 - src_url), src_url, enc);
    snprintf(small_cache[slot].alt, sizeof(small_cache[slot].alt), "%s", alt);
    log_printf("tape: smaller copy %.120s (%d ms)", best, cfg && cfg->now_ms ? (int)(cfg->now_ms() - t0) : 0);
    return 1;
}

// Returns 1 if the tape stopped early because of a network/read failure,
// 2 if the storage server is far too slow (caller may switch to the mirror).
static int play_tape_d(Run* r, Http* http, const TunerConfig* cfg, const char* src_url, double seek, double dur_ms, int depth) {
    TunerSink* k = r->sink;
    char url[700], final[700];
    rewrite(cfg, src_url, url, sizeof(url));
    log_printf("tape: resolving %.120s", url);
    double nowms = cfg && cfg->now_ms ? (double)cfg->now_ms() : 0;
    const char* known = nowms ? rcache_get(url, nowms) : NULL;
    if (known) { snprintf(final, sizeof(final), "%s", known); log_printf("tape: storage location remembered (no redirect)"); }
    else if (http_resolve(http, url, final, sizeof(final)) == 0) { if (nowms) rcache_put(url, final, nowms); }
    else {
        log_printf("tape: resolve failed: %s", http_error(http));
        r->gone = strstr(http_error(http), "HTTP 404") != NULL ||   // not found
              strstr(http_error(http), "HTTP 403") != NULL;    // or restricted now (CH 500 WCW '92: 403 from both servers)
        trouble(r, "This tape is unavailable right now.");
        return 1;
    }

    if (cfg && cfg->http2) {                         // connect the extra connections while the index downloads
        Http* hs[3] = { http, cfg->http2, cfg->http3 };
        http_warm_begin(hs, cfg->http3 ? 3 : 2, final);
    }
    {   // remember which storage server we're on (for a mirror switch)
        const char* h = strstr(final, "://");
        h = h ? h + 3 : final;
        size_t k = strcspn(h, "/");
        if (k >= sizeof(r->host)) k = sizeof(r->host) - 1;
        memcpy(r->host, h, k); r->host[k] = 0;
    }
    // Index cache (keyed by the archive.org URL, not the storage server's, which changes).
    IxCache* ix = (cfg && cfg->index_cache_dir) ? calloc(1, sizeof(IxCache)) : NULL;
    if (ix) {
        ixc_load(ix, cfg->index_cache_dir, url, cfg->now_ms ? cfg->now_ms() / 1000 : 0);
        if (ix->n) {
            int64_t v0 = cfg->now_ms ? cfg->now_ms() : 0;
            int same = ixc_still_valid(ix, http, final);
            if (same > 0)
                log_printf("index cache: %u KB kept from last time (%d pieces), still matches (%d ms)", (unsigned)(ix->bytes / 1024), ix->n,
                           cfg->now_ms ? (int)(cfg->now_ms() - v0) : 0);
            else if (same < 0) { log_printf("index cache: couldn't check it (%s) - not using it this time", http_error(http)); ixc_free(ix); }
            else { log_printf("index cache: the tape changed on archive.org - reading it fresh"); ixc_drop(ix); ixc_load(ix, cfg->index_cache_dir, url, 0); }
        }
        ix->recording = 1;
    }
    RangeCtx rc = { http, cfg ? cfg->http2 : NULL, cfg ? cfg->http3 : NULL, final, ix };
    int64_t open_t0 = cfg && cfg->now_ms ? cfg->now_ms() : 0;
    Mp4* m = mp4_open(range_read, &rc);
    if (m) mp4_set_readv(m, range_readv);
    if (m) mp4_set_window(m, (cfg && cfg->http3) ? 3u << 20 : (cfg && cfg->http2) ? 2u << 20 : 1u << 20);   // 1 MB per connection
    if ((!m || mp4_error(m)) && stopped(r)) { log_printf("tape: open stopped (tuned away)"); mp4_close(m); ixc_keep(ix, cfg, url); return 1; }
    if (!m || mp4_error(m)) { log_printf("tape: open failed: %s", m ? mp4_error(m) : "oom"); trouble(r, "Couldn't read this tape."); rcache_drop(url); mp4_close(m); ixc_forget(ix, rc.net_fail); return 1; }
    const Mp4Info* in = mp4_info(m);
    log_printf("tape: %ux%u %.2ffps %.0fs, video %c%c%c%c, audio %uHz %uch, %u req %.0f KB",
               (unsigned)in->width, (unsigned)in->height, in->fps, in->duration,
               (char)(in->video_fourcc >> 24), (char)(in->video_fourcc >> 16), (char)(in->video_fourcc >> 8), (char)in->video_fourcc,
               (unsigned)in->sample_rate, (unsigned)in->channels, (unsigned)mp4_stats(m)->requests, mp4_stats(m)->bytes / 1024.0);
    double vstart = seek;
    if (mp4_seek(m, seek, &vstart)) {
        if (stopped(r)) { log_printf("tape: seek stopped (tuned away)"); ixc_keep(ix, cfg, url); }
        else { log_printf("tape: seek failed: %s", mp4_error(m)); trouble(r, "Couldn't seek in this tape."); ixc_forget(ix, rc.net_fail); }
        rcache_drop(url); mp4_close(m); return 1;
    }
    log_printf("tape: seek %.1fs -> keyframe %.1fs (%u req, %.0f KB so far)", seek, vstart, (unsigned)mp4_stats(m)->requests, mp4_stats(m)->bytes / 1024.0);
    ixc_keep(ix, cfg, url);                          // opened and seeking worked: keep the index bytes for next time
    rc.ix = NULL;                                    // (freed: later reads go straight to the network)

    double prog_pts = now_pts(r);
    uint16_t cw = in->coded_width ? in->coded_width : in->width;     // real picture size
    uint16_t ch = in->coded_height ? in->coded_height : in->height;
    if (in->coded_width && (in->coded_width != in->width || in->coded_height != in->height))
        log_printf("tape: coded %ux%u, displayed as %ux%u", (unsigned)cw, (unsigned)ch, (unsigned)in->width, (unsigned)in->height);
    // The 3DS hardware decoder handles 8-bit 4:2:0 Baseline/Main/Extended/High. Other
    // variants (10-bit, 4:2:2, 4:4:4) can crash the system's decoder service, so
    // those tapes play sound only. Interlaced (field-coded) H.264 too where the
    // player says so (3DS: the decoder makes about half the frames and they come
    // out green - CH FINAL FRONTIER's Star Trek Saga tape, same on two consoles).
    int interlace_bad = in->sps && !in->h264_progressive && cfg && cfg->progressive_only;
    int prof = in->h264_profile;
    int format_ok = !in->sps || ((prof == 66 || prof == 77 || prof == 88 || prof == 100) &&
                                 in->h264_chroma == 1 && in->h264_bitdepth == 8 && !interlace_bad);
    if (in->sps)
        log_printf("tape: H.264 profile %d, chroma %s, %d-bit, %s%s", prof,
                   in->h264_chroma == 1 ? "4:2:0" : in->h264_chroma == 2 ? "4:2:2" : in->h264_chroma == 3 ? "4:4:4" : "mono",
                   in->h264_bitdepth, in->h264_progressive ? "progressive" : "interlaced", format_ok ? "" : " - not playable on the 3DS decoder");
    int video_ok = in->has_video && in->sps && in->pps && in->video_fourcc == 0x61766331u /* avc1 */ && format_ok &&
                   (!cfg || !cfg->max_width || (cw <= cfg->max_width && ch <= cfg->max_height));
    {   // Too big here (or bigger than this player likes): a smaller copy of the same tape?
        int avc = in->has_video && in->sps && in->pps && in->video_fourcc == 0x61766331u && format_ok;
        int over_max = cfg && cfg->max_width && (cw > cfg->max_width || ch > cfg->max_height);
        int over_soft = cfg && cfg->soft_width && (cw > cfg->soft_width || ch > cfg->soft_height);
        if (avc && depth == 0 && (over_max || over_soft) && !stopped(r)) {
            unsigned lw = over_soft ? cfg->soft_width : cfg->max_width, lh = over_soft ? cfg->soft_height : cfg->max_height;
            log_printf("tape: %ux%u is over %ux%u here - looking for a smaller copy", (unsigned)cw, (unsigned)ch, lw, lh);
            char alt[700];
            if (find_smaller_copy(http, cfg, src_url, cw, ch, in->duration, lw, lh, alt, sizeof(alt)) && !stopped(r)) {
                mp4_close(m);
                uint64_t e0 = r->emitted;
                int rr = play_tape_d(r, http, cfg, alt, seek, dur_ms, 1);
                if (rr == 1 && r->emitted == e0 && !stopped(r)) {   // the copy wouldn't open: the original after all
                    log_printf("tape: the smaller copy didn't play - the original instead");
                    small_forget(src_url);
                    r->gone = 0;
                    return play_tape_d(r, http, cfg, src_url, seek, dur_ms, 1);
                }
                return rr;
            }
        }
    }
    if (in->has_video && !video_ok) {
        log_printf("tape: video %ux%u over the %ux%u limit (or not H.264) - audio only", (unsigned)cw, (unsigned)ch, cfg ? cfg->max_width : 0, cfg ? cfg->max_height : 0);
        k->message(k->user, format_ok ? "This tape's video is too big for the 3DS - sound only."
                          : interlace_bad ? "This tape's video is interlaced - the 3DS can't show it, so sound only."
                                      : "This tape's video format can't play on the 3DS - sound only.");
    }
    if (k->stats) k->stats(k->user, 0, in->width, in->height, video_ok);
    if (video_ok) {
        double first = prog_pts + (vstart - seek) * 1000.0;
        k->video_start(k->user, cw, ch, in->width, in->height, in->fps > 0 ? in->fps : 29.97, first, prog_pts, prog_pts + dur_ms);
        static uint8_t hdr[1024];
        if (in->sps_len + 3 <= sizeof(hdr) && in->pps_len + 3 <= sizeof(hdr)) {
            hdr[0] = 0; hdr[1] = 0; hdr[2] = 1; memcpy(hdr + 3, in->sps, in->sps_len);
            k->video_au(k->user, first, hdr, in->sps_len + 3);
            hdr[0] = 0; hdr[1] = 0; hdr[2] = 1; memcpy(hdr + 3, in->pps, in->pps_len);
            k->video_au(k->user, first, hdr, in->pps_len + 3);
        }
    }
    // Audio: AAC normally, but some archive.org files carry MP3 inside the MP4.
    int is_mp3 = in->audio_oti == 0x69 || in->audio_oti == 0x6B || in->audio_fourcc == 0x2e6d7033u /* '.mp3' */;
    AacDec* aac = (in->has_audio && !is_mp3 && in->asc && in->audio_fourcc == 0x6d703461u /* mp4a */) ? aac_open(in->asc, in->asc_len) : NULL;
    Mp3Dec* mp3 = (in->has_audio && is_mp3) ? mp3_open() : NULL;
    log_printf("tape: audio %s (codec id 0x%02X)%s", aac ? "AAC" : mp3 ? "MP3" : "none", (unsigned)in->audio_oti,
               (in->has_audio && !aac && !mp3) ? " - unsupported, playing silence" : "");

    uint8_t* buf = malloc(1u << 20);
    uint8_t* au = malloc((1u << 20) + 4096);     // Annex-B copy of one sample
    int64_t t_mark = cfg && cfg->now_ms ? cfg->now_ms() : 0;
    uint64_t b_mark = mp4_stats(m)->bytes;
    double media_mark = 0;
    Mp4Sample s;
    int logged_audio = 0, logged_video = 0, slow = 0;
    // Slideshow: the server sends this tape slower than it plays. After two slow
    // readings in a row, switch at the next keyframe to keyframes + whole audio
    // (a fraction of the bytes) so the sound keeps going and pictures still change.
    int slow_reads = 0, warned_slow = 0, sparse = 0, warn_reads = 0;
    int64_t read_ms = 0;          // time actually spent downloading in this window (not waiting for room)
    double last_slide = -1e9;     // slideshow: time of the last picture sent
    int sparse_pending = cfg && cfg->force_slideshow && video_ok;
    // Clearly too heavy for this server from the start? Opening the tape (index +
    // seek) already showed the server's speed; compare it with what the video needs.
    if (!sparse_pending && video_ok && cfg && cfg->slideshow_ok && open_t0) {
        double secs = (cfg->now_ms() - open_t0) / 1000.0;
        double got = mp4_stats(m)->bytes / (secs > 0.1 ? secs : 0.1);
        double need = mp4_video_rate(m, (uint32_t)((in->fps > 0 ? in->fps : 30) * 6), in->fps > 0 ? in->fps : 30) + 16 * 1024;
        log_printf("tape: opening took %.0f s at %.0f KB/s; the video needs about %.0f KB/s", secs, got / 1024, need / 1024);
        if (secs > 20 && got < need * 0.55) {
            sparse_pending = 1;
            log_printf("tape: far too heavy for this server - starting as a slideshow");
            if (k->notice) k->notice(k->user, "WEAK SIGNAL - playing as a slideshow with full sound.");
        }
    }
    int first_audio = 1, n;
    uint64_t a_base = r->emitted;                    // where this tape's sound starts in the program
    int a_gaps = 0, a_over = 0; double a_gap_s = 0, a_over_s = 0;
    while (buf && !stopped(r) && (n = mp4_next(m, &s)) == 1) {
        double rel_ms = (s.time - seek) * 1000.0;
        // Past the end: stop once the audio budget is full. The AAC decoder
        // holds one frame back, so audio keeps decoding a little past the end.
        int past = rel_ms >= dur_ms;
        if (past && (!(aac || mp3) || r->emitted >= r->target)) break;
        if (s.size > (1u << 20)) continue;
        if (s.track == 0) {
            if (sparse_pending && s.keyframe && !past && video_ok) {  // too slow for the full picture: slideshow from here
                sparse_pending = 0; sparse = 1;
                mp4_set_sparse(m, 1);
                if (k->slideshow) k->slideshow(k->user);
                double at = prog_pts + rel_ms;
                k->video_start(k->user, cw, ch, in->width, in->height, in->fps > 0 ? in->fps : 29.97, at, at, prog_pts + dur_ms);
                static uint8_t hdr2[1024];
                if (in->sps_len + 3 <= sizeof(hdr2) && in->pps_len + 3 <= sizeof(hdr2)) {
                    hdr2[0] = 0; hdr2[1] = 0; hdr2[2] = 1; memcpy(hdr2 + 3, in->sps, in->sps_len);
                    k->video_au(k->user, at, hdr2, in->sps_len + 3);
                    hdr2[0] = 0; hdr2[1] = 0; hdr2[2] = 1; memcpy(hdr2 + 3, in->pps, in->pps_len);
                    k->video_au(k->user, at, hdr2, in->pps_len + 3);
                }
                log_printf("tape: slideshow from %.1fs - keyframes and sound only", s.time);
            }
            // Slideshow: keyframes only, at most one every 2 s, never the frames in
            // between. If the player says the picture isn't working, sound only.
            if (sparse && k->video_wanted && !k->video_wanted(k->user)) {
                if (sparse != 2) { sparse = 2; log_printf("tape: no slideshow pictures - sound only from %.1fs", s.time); }
                continue;
            }
            if (sparse && !s.keyframe) continue;
            if (sparse && s.time < last_slide + 2.0 && s.time >= last_slide) continue;
            if (sparse) last_slide = s.time;
            if (past || !video_ok || !au) continue;
            int64_t rt0 = t_mark ? cfg->now_ms() : 0;
            int rr = mp4_read_sample(m, &s, buf);
            if (t_mark) read_ms += cfg->now_ms() - rt0;
            if (rr) continue;
            // AVCC (length-prefixed) -> one Annex-B access unit, as the hardware decoder wants.
            int nls = in->nal_length_size;
            uint32_t n_au = 0;
            for (uint32_t o = 0; o + (uint32_t)nls <= s.size;) {
                uint32_t len = 0;
                for (int i = 0; i < nls; i++) len = (len << 8) | buf[o + i];
                o += (uint32_t)nls;
                if (len > s.size - o) break;
                uint8_t type = buf[o] & 0x1f;
                if (type != 6 && type != 9 && n_au + 3 + len <= (1u << 20) + 4096) {   // drop SEI, AUD
                    au[n_au++] = 0; au[n_au++] = 0; au[n_au++] = 1;
                    memcpy(au + n_au, buf + o, len);
                    n_au += len;
                }
                o += len;
            }
            if (n_au) k->video_au(k->user, prog_pts + rel_ms, au, n_au);
            if (!aac && !mp3) {
                // No usable audio (silent film, unsupported codec): the player's
                // clock runs on audio, so keep silence flowing in step with video.
                static const int16_t zero[2048 * AUDIO_OUT_CH];
                uint64_t want = (uint64_t)(rel_ms * FRAMES_PER_MS);
                if (want > r->target) want = r->target;
                while (r->emitted < want) {
                    uint64_t left = want - r->emitted;
                    emit(r, zero, left < 2048 ? (uint32_t)left : 2048);
                }
                k->wait_room(k->user);
            }
            if (!logged_video) { logged_video = 1; log_printf("tape: first video frame queued (%u bytes, key=%d)", (unsigned)n_au, s.keyframe); }
        } else if (aac || mp3) {
            int64_t rt0 = t_mark ? cfg->now_ms() : 0;
            int rr = mp4_read_sample(m, &s, buf);
            if (t_mark) read_ms += cfg->now_ms() - rt0;
            if (rr) continue;
            if (first_audio) { r->skip = s.time < seek ? (seek - s.time) * AUDIO_OUT_RATE : 0; first_audio = 0; }
            else if (aac && r->skip < 1 && s.time > seek) {
                // A hole in the tape's sound: some VHS captures lost audio for moments, and the
                // file says so by spacing its audio frames out. Play silence for the hole, the way
                // a PC player does - played back to back, the sound ran ahead of the picture
                // (CH 8's 1994 NBC/Fox tape has ~20,000 holes, 2,000 s in all: ~8 s off a minute).
                // Normal tapes never get here: the decoder holds one frame back (~21-46 ms).
                uint64_t want = a_base + (uint64_t)((s.time - seek) * AUDIO_OUT_RATE);
                uint64_t gap = want > r->emitted ? want - r->emitted : 0;
                if (gap > (uint64_t)(0.06 * AUDIO_OUT_RATE) && gap < (uint64_t)(30 * AUDIO_OUT_RATE)) {
                    static const int16_t zero[2048 * AUDIO_OUT_CH];
                    if (!a_gaps) log_printf("tape: holes in this tape's sound (first at %.1fs, %.0f ms) - filling them with silence", s.time, gap / FRAMES_PER_MS);
                    a_gaps++; a_gap_s += gap / (double)AUDIO_OUT_RATE;
                    while (gap && r->emitted < r->target) { uint32_t c = gap < 2048 ? (uint32_t)gap : 2048; emit(r, zero, c); gap -= c; }
                } else if (r->emitted > want + (uint64_t)(0.06 * AUDIO_OUT_RATE) && r->emitted - want < (uint64_t)(30 * AUDIO_OUT_RATE)) {
                    // The other way round: the file's audio frames are stamped closer together than
                    // the sound they hold (Toonami '99: ~0.2% - the sound crept ahead of the picture,
                    // 0.4 s in a few minutes). Follow the stamps, as the picture does: drop the excess.
                    uint64_t over = r->emitted - want;
                    if (!a_over) log_printf("tape: this tape's sound runs ahead of its timestamps (first at %.1fs, %.0f ms) - trimming it to stay in sync", s.time, over / FRAMES_PER_MS);
                    a_over++; a_over_s += over / (double)AUDIO_OUT_RATE;
                    r->skip = (double)over;
                }
            }
            if (!logged_audio) { logged_audio = 1; log_printf("tape: first audio queued"); }
            if (aac) aac_decode(aac, buf, s.size, emit, r);
            else mp3_feed(mp3, buf, s.size, emit, r);
            k->wait_room(k->user);
        }
        if (r->emitted >= r->target && (!video_ok || past)) break;
        if (t_mark) {                                   // every ~5 s: how fast is the Wi-Fi vs. the tape?
            int64_t now = cfg->now_ms();
            if (now - t_mark >= 5000) {
                // Judge the server only by the time spent actually downloading: with a
                // full buffer the tuner waits for room, and counting that wait made
                // healthy channels look slow (false warnings, a needless slideshow).
                double busy = read_ms / 1000.0, win = (now - t_mark) / 1000.0;
                double bytes = (double)(mp4_stats(m)->bytes - b_mark);
                double media = rel_ms / 1000.0;
                int judged = busy > 0.6 * win;                 // mostly downloading: a fair test of the server
                double kbs = busy > 0.3 ? bytes / 1024.0 / busy : bytes / 1024.0 / win;
                double speed = busy > 0.3 ? (media - media_mark) / busy : 99;
                log_printf("net: %.0f KB/s while downloading (%.0f%% of the time), %.2fx realtime%s, %ux%u%s", kbs, 100.0 * busy / win,
                           speed > 9 ? 9.99 : speed, judged ? "" : " (buffer full - not judged)", (unsigned)in->width, (unsigned)in->height, video_ok ? "" : " (audio only)");
                if (!judged) speed = 99;                      // a mostly idle window says nothing about the server
                if (0) {     // disabled: paced downloads (full buffer) looked slow and caused needless swaps
                    log_printf("net: storage server %s is too slow (%.0f KB/s) - trying the mirror", r->host, kbs);
                    k->message(k->user, "Slow archive.org server - switching to its mirror...");
                    slow = 1;
                    break;
                }
                if (k->stats) k->stats(k->user, kbs, in->width, in->height, video_ok);
                if (!sparse && video_ok && media > 6) {
                    warn_reads = speed < 0.7 ? warn_reads + 1 : 0;      // twice in a row, clearly slow
                    if (warn_reads >= 2 && !warned_slow && k->notice) {
                        warned_slow = 1;
                        k->notice(k->user, "WEAK SIGNAL - this tape's server is slow, it may pause to buffer.");
                    }
                    slow_reads = speed < 0.55 ? slow_reads + 1 : 0;
                    if (slow_reads >= 2 && cfg && cfg->slideshow_ok && !sparse_pending) {
                        sparse_pending = 1;
                        log_printf("tape: %.2fx realtime twice in a row - switching to a slideshow", speed);
                        if (k->notice) k->notice(k->user, "WEAK SIGNAL - switching to a slideshow with full sound.");
                    }
                }
                t_mark = now; b_mark = mp4_stats(m)->bytes; media_mark = media; read_ms = 0;
            }
        }
    }
    int failed = slow ? 2 : (n < 0 && !stopped(r));
    if (failed) rcache_drop(url);                    // a remembered location that fails gets looked up fresh
    if (failed) { log_printf("tape: read error: %s", mp4_error(m)); k->message(k->user, "Lost the signal - reconnecting..."); }
    log_printf("tape: done (%u req, %.0f KB total)", (unsigned)mp4_stats(m)->requests, mp4_stats(m)->bytes / 1024.0);
    if (a_gaps) log_printf("tape: filled %d holes in the sound (%.1f s of silence)", a_gaps, a_gap_s);
    if (a_over) log_printf("tape: trimmed the sound %d times to its timestamps (%.1f s in all)", a_over, a_over_s);
    if (mp3) mp3_flush(mp3, emit, r);
    free(au);
    free(buf);
    aac_close(aac);
    mp3_close(mp3);
    mp4_close(m);
    return failed;
}

// ------------------------------------------------------------------ breaks

static void play_bump_audio(Run* r, Http* http, const TunerConfig* cfg, const char* src_url, double seek) {
    char url[700];
    rewrite(cfg, src_url, url, sizeof(url));
    // Resolve archive.org's redirect once: asked per 64 KB piece, every piece went through the
    // redirect to a fresh connection (Switch log: 9 new connections, ~1 s of handshake each,
    // in one 34 s station break).
    char final[700];
    double nowms = cfg && cfg->now_ms ? (double)cfg->now_ms() : 0;
    const char* known = nowms ? rcache_get(url, nowms) : NULL;
    if (known) snprintf(final, sizeof(final), "%s", known);
    else if (http_resolve(http, url, final, sizeof(final)) == 0) { if (nowms) rcache_put(url, final, nowms); }
    else if (stopped(r)) return;
    else snprintf(final, sizeof(final), "%s", url);
    Mp3Dec* d = mp3_open();
    uint8_t* buf = malloc(65536);
    if (!d || !buf) { free(buf); mp3_close(d); return; }
    mp3_set_skip(d, seek);
    r->skip = 0;
    for (uint64_t off = 0; r->emitted < r->target && !stopped(r);) {
        int got = http_range(http, final, off, buf, 65536);
        if (got <= 0) break;
        mp3_feed(d, buf, (uint32_t)got, emit, r);
        off += (uint64_t)got;
        r->sink->wait_room(r->sink->user);
        if (got < 65536) { mp3_flush(d, emit, r); break; }
    }
    free(buf);
    mp3_close(d);
}

// ------------------------------------------------------------------ main loop

// Index sizes, from the video reader as each tape opens: a running average over the
// session, and whether the current tape's is larger than it. The app shows its "taking
// longer" bulletin only for a slow tune of a larger-than-average tape (a big index alone
// isn't slow - only the parts needed are read - and a slow server alone isn't the tape).
static const TunerSink* g_long_sink;
static int* g_long_noticed;
static double g_index_avg, g_index_n;
static volatile int g_index_large;
int tuner_index_large(void) { return g_index_large; }
static void long_tape_hook(void* user, uint64_t bytes) {
    (void)user;
    double b = (double)bytes;
    g_index_large = g_index_n >= 5 ? b > g_index_avg : b > 1048576.0;   // (until 5 tapes are seen: over 1 MB)
    g_index_avg = (g_index_avg * g_index_n + b) / (g_index_n + 1);
    if (g_index_n < 50) g_index_n++;                                   // (a moving average after 50)
    if (g_index_large) log_printf("tuner: index %.1f MB, larger than average (%.1f MB)", b / 1048576.0, g_index_avg / 1048576.0);
}

// Remembered schedule answers: working out what's on (spelunkr's scheduler in
// QuickJS) takes ~2.2 s on a 3DS, and flipping back to a channel asks the same
// question again. A tape program found earlier is reused while it's still on,
// with its seek moved on by the time that has passed. Tapes only - breaks
// (bump music, cards) are always worked out fresh.
#define TCACHE_N 12
static struct { char ch[48]; double asked; SpkTune t; } tcache[TCACHE_N];
static int tcache_next;
static int tcache_get(const char* ch, double sched, SpkTune* out) {
    for (int i = 0; i < TCACHE_N; i++) {
        SpkTune* c = &tcache[i].t;
        if (!tcache[i].ch[0] || strcmp(tcache[i].ch, ch)) continue;
        if (sched < c->start_ms || sched > c->end_ms - 5000) continue;          // not this program any more
        double d = (sched - tcache[i].asked) / 1000.0;
        if (d < -3600 || d > 4 * 3600) continue;
        *out = *c;
        out->seek += d;
        out->offset += d;
        if (out->seek < 0) return -1;
        return 0;
    }
    return -1;
}
static void tcache_put(const char* ch, double sched, const SpkTune* t) {
    if (strcmp(t->type, "video") || !t->url[0]) return;                          // tapes only
    for (int i = 0; i < TCACHE_N; i++)
        if (!strcmp(tcache[i].ch, ch) && tcache[i].t.start_ms == t->start_ms) { tcache[i].asked = sched; tcache[i].t = *t; return; }
    int i = tcache_next++ % TCACHE_N;
    snprintf(tcache[i].ch, sizeof(tcache[i].ch), "%s", ch);
    tcache[i].asked = sched;
    tcache[i].t = *t;
}

// Mirrors that worked, for the rest of the session: some storage servers stall on every
// read for a while (Switch log 2026-12-01: an MST3K tape lost the signal on each re-tune
// until the mirror took over, ~5 s each time). Flipping back to the channel goes straight
// to the server that worked.
#define MIRROR_N 8
static struct { char tape[700], alt[700]; } mirrors[MIRROR_N];
static int mirror_next;
static const char* mirror_get(const char* tape) {
    for (int i = 0; i < MIRROR_N; i++) if (mirrors[i].tape[0] && !strcmp(mirrors[i].tape, tape)) return mirrors[i].alt;
    return NULL;
}
static void mirror_put(const char* tape, const char* alt) {
    int k = -1;
    for (int i = 0; i < MIRROR_N; i++) if (mirrors[i].tape[0] && !strcmp(mirrors[i].tape, tape)) k = i;
    if (k < 0) k = mirror_next++ % MIRROR_N;
    snprintf(mirrors[k].alt, sizeof(mirrors[k].alt), "%s", alt);
    snprintf(mirrors[k].tape, sizeof(mirrors[k].tape), "%s", tape);
}
static void mirror_drop(const char* tape) {
    for (int i = 0; i < MIRROR_N; i++) if (mirrors[i].tape[0] && !strcmp(mirrors[i].tape, tape)) mirrors[i].tape[0] = 0;
}

int tuner_run(Spelunkr* spk, Http* http, const TunerConfig* cfg, const char* channel_id,
              double start_ms, TunerSink* sink) {
    Run r;
    memset(&r, 0, sizeof(r));
    r.sink = sink;
    int fails = 0;
    static char last_tape[700];                    // so the mirror attempt resets only when the tape changes
    last_tape[0] = 0;
    int live = start_ms <= 0;
    double sched = live ? spk_now_ms(spk) + (cfg ? cfg->head_start_ms : 0) : start_ms;
    // A remembered program loads ~5 s faster (no schedule calculation), so it gets
    // its own, shorter head start - with the usual one it landed ~4.5 s ahead of live.
    if (live && cfg && cfg->head_start_cached_ms > 0) {
        static SpkTune probe;
        double alt = spk_now_ms(spk) + cfg->head_start_cached_ms;
        if (tcache_get(channel_id, alt, &probe) == 0) {
            sched = alt;
            log_printf("tuner: remembered program - starting %.1f s ahead of live instead", cfg->head_start_cached_ms / 1000);
        }
    }
    SpkTune* t = malloc(sizeof(SpkTune));
    TunerProgram* p = malloc(sizeof(TunerProgram));
    if (!t || !p) { free(t); free(p); return -1; }

    log_printf("tuner: loading schedule for %s", channel_id);
    if (spk_load_channel(spk, channel_id)) {
        log_printf("tuner: schedule failed: %s", spk_error(spk));
        sink->message(sink->user, spk_error(spk));
        free(t); free(p);
        return -1;
    }
    int first_prog = 1;
    int long_noticed = 0;                          // the "long tape" heads-up: once per tune
    while (!stopped(&r)) {
        if (live && spk_now_ms(spk) - sched > LIVE_RESYNC_MS) sched = spk_now_ms(spk);   // we stalled: rejoin live
        int cached = live && tcache_get(channel_id, sched, t) == 0;
        if (cfg && cfg->was_cached && first_prog) { *cfg->was_cached = cached; first_prog = 0; }
        if (cached) log_printf("tuner: schedule remembered for %s (no recalculation)", channel_id);
        else if (spk_tune(spk, channel_id, sched, t)) { sink->message(sink->user, spk_error(spk)); break; }
        double dur = t->end_ms - sched;
        if (dur < 40) { sched = t->end_ms; continue; }     // too short to matter

        r.target = (uint64_t)llround(dur * FRAMES_PER_MS);
        r.emitted = 0;
        r.skip = 0;
        p->pts_ms = now_pts(&r);
        p->dur_ms = dur;
        p->info = *t;
        log_printf("tuner: %s \"%.60s\" for %.0fs (offset %.0fs)", t->type, t->title, dur / 1000, t->offset);
        sink->program(sink->user, p);

        int is_tape = !strcmp(t->type, "video") || !strcmp(t->type, "ad");
        if (is_tape && t->needs_lookup) spk_lookup_file(spk, t);
        if (is_tape && !cached && !t->needs_lookup) tcache_put(channel_id, sched, t);   // (looked-up URL included)
        char this_url[sizeof(t->url)];
        snprintf(this_url, sizeof(this_url), "%s", t->url);           // the tape's own URL (before any mirror swap)
        if (strcmp(last_tape, this_url)) { snprintf(last_tape, sizeof(last_tape), "%s", this_url); r.mirror_tried = 0; }
        const char* mu = is_tape && t->url[0] ? mirror_get(this_url) : NULL;
        if (mu) { snprintf(t->url, sizeof(t->url), "%s", mu); if (!fails) log_printf("tuner: using the mirror that worked before"); }
        if (is_tape && t->url[0]) {
            r.tries = fails;
            r.gone = 0;
            // A long tape's index (its table of every frame) has to download before anything
            // plays: ~3 MB for a 2-3 hour tape vs 200-600 KB normally. The video reader reports
            // the real size the moment it finds the index (the timetable's "moov" number turned
            // out to be where the index sits in the file, not its size).
            g_long_sink = sink; g_long_noticed = &long_noticed;
            g_index_large = 0;                         // (set again once this tape's index is found)
            mp4_set_index_hook(long_tape_hook, NULL);
            int failed = play_tape_d(&r, http, cfg, t->url, t->seek, dur, 0);
            mp4_set_index_hook(NULL, NULL);
            // Gone from archive.org: "not found" here and (below) no other server has it.
            // Don't keep asking - say so and wait for the next program.
            if (failed == 1 && r.gone && r.mirror_tried && !stopped(&r)) {
                log_printf("tuner: tape not found on archive.org (and no other server) - waiting for the next program");
                sink->message(sink->user, "This tape is no longer on archive.org - back with the next show.");
                double until = t->end_ms;
                while (!stopped(&r) && spk_now_ms(spk) < until && cfg && cfg->sleep_ms) cfg->sleep_ms(250);
                sched = until + 1;
                fails = 0;
                continue;
            }
            // Slow, failing twice, "not found", or failing before any of it played (a server that
            // stalls on every read - retrying it just loses the signal again): try the other server.
            int never_started = r.emitted < AUDIO_OUT_RATE;
            if ((failed == 2 || (failed == 1 && (fails >= 1 || r.gone || never_started) && !r.mirror_tried)) && !stopped(&r) && t->archive_id[0]) {
                r.mirror_tried = 1;
                char alt[700];
                if (spk_mirror_url(spk, t->archive_id, this_url, r.host, alt, sizeof(alt)) == 0) {
                    log_printf("tuner: switching to mirror %.120s", alt);
                    mirror_put(this_url, alt);
                } else {
                    log_printf("tuner: no mirror available (%s)", spk_error(spk));
                    if (mu) mirror_drop(this_url);             // the remembered one failed too: back to archive.org's pick
                    if (r.gone) {                              // not found, and nowhere else either: it's gone
                        log_printf("tuner: tape not found on archive.org - waiting for the next program");
                        sink->message(sink->user, "This tape is no longer on archive.org - back with the next show.");
                        double until = t->end_ms;
                        while (!stopped(&r) && spk_now_ms(spk) < until && cfg && cfg->sleep_ms) cfg->sleep_ms(250);
                        sched = until + 1;
                        fails = 0;
                        continue;
                    }
                }
                sched += r.emitted / FRAMES_PER_MS;
                continue;                              // same program, from where we got to
            }
            if (failed && !stopped(&r) && r.emitted + 2 * AUDIO_OUT_RATE < r.target) {
                // Lost the connection (e.g. Wi-Fi still reconnecting after sleep):
                // give it a moment - a little silence, growing with each try -
                // then pick the same program back up. Never give up on live.
                fails++;
                if (sink->reset_video) sink->reset_video(sink->user);   // resume on a fresh decoder
                int wait_s = fails < 6 ? (1 << fails) : 60;      // back off: 2, 4, 8, 16, 32, then 60 s
                double played_ms = r.emitted / FRAMES_PER_MS;
                if (cfg && cfg->sleep_ms) {
                    // Really wait (Wi-Fi reconnecting); the player shows buffering meanwhile.
                    for (int i = 0; i < wait_s * 10 && !stopped(&r); i++) cfg->sleep_ms(100);
                    sched += played_ms + (live ? wait_s * 1000.0 : 0);   // live keeps moving while we're offline
                } else {
                    uint64_t wait = (uint64_t)(wait_s * AUDIO_OUT_RATE);
                    if (r.emitted + wait > r.target) wait = r.target - r.emitted;
                    static const int16_t zero[2048 * AUDIO_OUT_CH];
                    uint64_t goal = r.emitted + wait;
                    while (r.emitted < goal && !stopped(&r)) {
                        uint64_t left = goal - r.emitted;
                        emit(&r, zero, left < 2048 ? (uint32_t)left : 2048);
                        sink->wait_room(sink->user);
                    }
                    sched += r.emitted / FRAMES_PER_MS;
                }
                log_printf("tuner: retrying %.1fs in (attempt %d, waited %ds)", played_ms / 1000, fails, wait_s);
                continue;
            }
            fails = failed ? fails : 0;
        } else if (!is_tape && t->audio_url[0]) {
            play_bump_audio(&r, http, cfg, t->audio_url, t->audio_seek);
            for (int i = 0; i < t->nfallbacks && r.emitted < r.target && !stopped(&r); i++)
                play_bump_audio(&r, http, cfg, t->audio_fallback[i], 0);   // song ran out: next one
        }
        pad_silence(&r);                                   // exact duration, always
        sched = t->end_ms;
    }
    spk_unload_channel(spk, channel_id);
    free(t);
    free(p);
    return 0;
}
