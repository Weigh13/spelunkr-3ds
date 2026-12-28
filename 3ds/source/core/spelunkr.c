#include "spelunkr.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <sys/stat.h>

struct Spelunkr {
    Http*    http;
    Engine*  js;
    char     base[160], fallback[160], cache[256];
    int64_t  (*local_ms)(void);
    double   offset_ms;          // real time = local_ms() + offset_ms
    int      have_time;
    SpkChannel ch[SPK_MAX_CHANNELS];
    int      nch;
    char     err[256];
};

static int fail(Spelunkr* s, const char* fmt, const char* a) {
    snprintf(s->err, sizeof(s->err), fmt, a ? a : "");
    return -1;
}

static void sync_clock(Spelunkr* s) {
    int64_t server = http_server_time_ms(s->http);
    if (server > 0) {
        s->offset_ms = (double)server - (double)s->local_ms();
        s->have_time = 1;
    }
}

Spelunkr* spk_new(Http* http, Engine* engine, const char* data_base, const char* fallback_base,
                  const char* cache_dir, int64_t (*local_ms)(void)) {
    Spelunkr* s = calloc(1, sizeof(Spelunkr));
    if (!s) return NULL;
    s->http = http;
    s->js = engine;
    s->local_ms = local_ms;
    snprintf(s->base, sizeof(s->base), "%s", data_base);
    snprintf(s->fallback, sizeof(s->fallback), "%s", fallback_base ? fallback_base : "");
    if (cache_dir) {
        snprintf(s->cache, sizeof(s->cache), "%s", cache_dir);
        mkdir(cache_dir, 0777);
    }
    return s;
}

void spk_free(Spelunkr* s) { free(s); }

// ----------------------------------------------------------------- fetching

static void cache_path(const Spelunkr* s, const char* asset, char* out, size_t n) {
    snprintf(out, n, "%s/", s->cache);
    size_t k = strlen(out);
    for (const char* p = asset; *p && k + 1 < n; p++) out[k++] = (*p == '/') ? '_' : *p;
    out[k] = 0;
}

static char* read_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* b = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = 0;
    fclose(f);
    return b;
}

static void write_file(const char* path, const char* data, size_t len) {
    char tmp[300];
    snprintf(tmp, sizeof(tmp), "%s.part", path);
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    int ok = fwrite(data, 1, len, f) == len;
    fclose(f);
    if (ok) { remove(path); rename(tmp, path); } else remove(tmp);
}

// Everything spelunkr serves us is JSON: an object or an array.
static bool looks_like_json(const char* b) {
    if (!b) return false;
    while (*b == ' ' || *b == '\t' || *b == '\r' || *b == '\n' || (unsigned char)*b == 0xEF || (unsigned char)*b == 0xBB || (unsigned char)*b == 0xBF) b++;
    return *b == '{' || *b == '[';
}

// Fetches base+path, falling back to the snapshot host.
static char* fetch(Spelunkr* s, const char* path, size_t* len) {
    char url[400];
    const char* bases[2] = { s->base, s->fallback };
    for (int i = 0; i < 2; i++) {
        if (!bases[i][0]) continue;
        snprintf(url, sizeof(url), "%s%s", bases[i], path);
        char* body = NULL;
        int st = http_get(s->http, url, &body, len, 16u << 20);
        if (st >= 200 && st < 300 && looks_like_json(body)) { sync_clock(s); return body; }
        // A 200 that isn't JSON is a web page (Cloudflare's "Attention Required" /
        // challenge page, ~5 KB). It once got cached as CH SIGNPOST's schedule and the
        // channel failed every tune after: never accept or keep one.
        if (st >= 200 && st < 300) log_printf("data: %s%s gave a web page, not data - not keeping it", bases[i], path);
        free(body);
    }
    // Say why (a log from a console that "can't reach spelunkr.tv" needs it: no Wi-Fi,
    // no DNS, a refused certificate and a server error all looked the same before).
    char why[400];
    snprintf(why, sizeof(why), "%s (%s)", path, http_error(s->http));
    fail(s, "couldn't download %s", why);
    return NULL;
}

// Schedule assets are content-addressed (their names change when they
// change), so a cached copy never goes stale.
static char* fetch_asset(Spelunkr* s, const char* path) {
    char cp[300];
    if (s->cache[0]) {
        cache_path(s, path, cp, sizeof(cp));
        char* hit = read_file(cp);
        if (hit && !looks_like_json(hit)) {             // an old bad copy (a web page): throw it away
            log_printf("data: %s - the saved copy is a web page, fetching it again", path);
            free(hit); hit = NULL; remove(cp);
        }
        if (hit) { log_printf("data: %s (cached)", path); return hit; }
    }
    size_t len = 0;
    char* body = fetch(s, path, &len);
    if (body) log_printf("data: %s (%.0f KB downloaded)", path, len / 1024.0);
    if (body && s->cache[0]) write_file(cp, body, len);
    return body;
}

// ----------------------------------------------------------------- parsing helpers

// Splits a tab-separated line in place.
static int split(char* line, char** f, int max) {
    int n = 0;
    f[n++] = line;
    for (char* c = line; *c && n < max; c++) if (*c == '\t') { *c = 0; f[n++] = c + 1; }
    return n;
}

static void unescape_into(char* dst, size_t n, const char* src) {
    size_t w = 0;
    for (size_t r = 0; src[r] && w + 1 < n; r++) {
        if (src[r] == '\\' && src[r + 1] == 'n') { dst[w++] = '\n'; r++; }
        else dst[w++] = src[r];
    }
    dst[w] = 0;
}

#define COPY(dst, src) unescape_into((dst), sizeof(dst), (src))

// ----------------------------------------------------------------- public API

static int apply_lineup(Spelunkr* s, char* text);

// spelunkr's timetable index (data.spelunkr.tv/timetable.json): which day file to
// read for each channel and day. The schedule comes from these files - no copy of
// spelunkr's scheduler ships with the app. Refreshed every 5 minutes; the day files
// are named by their content, so they're cached for good.
#define TIMETABLE_MAX_AGE_MS (5 * 60 * 1000.0)
static int load_timetable(Spelunkr* s) {
    char body[300], meta[300];
    double fetched = 0;
    if (s->cache[0]) {
        snprintf(body, sizeof(body), "%s/timetable.json", s->cache);
        snprintf(meta, sizeof(meta), "%s/timetable.meta", s->cache);
        FILE* f = fopen(meta, "r");
        if (f) { if (fscanf(f, "%lf", &fetched) != 1) fetched = 0; fclose(f); }
    }
    double age = (double)s->local_ms() - fetched;
    char* text = NULL;
    if (s->cache[0] && fetched > 0 && age >= 0 && age < TIMETABLE_MAX_AGE_MS) text = read_file(body);
    if (text && !looks_like_json(text)) { free(text); text = NULL; }
    if (text) log_printf("data: timetable.json (cached %.0f s ago)", age / 1000);
    else {
        size_t len = 0;
        text = fetch(s, "timetable.json", &len);
        if (text) {
            log_printf("data: timetable.json %.0f KB", len / 1024.0);
            if (s->cache[0]) {
                write_file(body, text, len);
                FILE* f = fopen(meta, "w");
                if (f) { fprintf(f, "%.0f\n", (double)s->local_ms()); fclose(f); }
            }
        } else if (s->cache[0] && (text = read_file(body)) && !looks_like_json(text)) {
            free(text); text = NULL;
        } else if (text) {
            log_printf("data: timetable.json unavailable - using the copy from %.0f min ago", age / 60000);
        }
    }
    if (!text) return fail(s, "couldn't download the schedule (timetable.json)%s", "");
    char* r = engine_call(s->js, "setTimetable", "s", text);
    free(text);
    if (!r) return fail(s, "timetable: %s", engine_error(s->js));
    free(r);
    return 0;
}

// lineup.json is small but changes, so it's cached with the time it was
// fetched and the clock offset measured then.
static void lineup_cache_paths(const Spelunkr* s, char* body, char* meta, size_t n) {
    snprintf(body, n, "%s/lineup.json", s->cache);
    snprintf(meta, n, "%s/lineup.meta", s->cache);
}

int spk_load_lineup(Spelunkr* s, double max_age_ms) {
    if (s->cache[0]) {
        char body[300], meta[300];
        lineup_cache_paths(s, body, meta, sizeof(body));
        FILE* f = fopen(meta, "r");
        double fetched_local = 0, offset = 0;
        if (f) {
            if (fscanf(f, "%lf %lf", &fetched_local, &offset) != 2) fetched_local = 0;
            fclose(f);
        }
        double age = (double)s->local_ms() - fetched_local;
        if (fetched_local > 0 && age >= 0 && age < max_age_ms) {
            char* text = read_file(body);
            if (text && !looks_like_json(text)) { free(text); text = NULL; }
            if (text) {
                s->offset_ms = offset;
                s->have_time = 1;
                log_printf("data: lineup.json (cached %.0f s ago)", age / 1000);
                int rc = apply_lineup(s, text);
                return rc ? rc : load_timetable(s);
            }
        }
    }
    return spk_refresh_lineup(s);
}

int spk_refresh_lineup(Spelunkr* s) {
    size_t len = 0;
    char* text = fetch(s, "lineup.json", &len);
    if (!text) return -1;
    if (s->cache[0]) {
        char body[300], meta[300];
        lineup_cache_paths(s, body, meta, sizeof(body));
        write_file(body, text, len);
        FILE* f = fopen(meta, "w");
        if (f) { fprintf(f, "%.0f %.0f\n", (double)s->local_ms(), s->offset_ms); fclose(f); }
    }
    int rc = apply_lineup(s, text);
    return rc ? rc : load_timetable(s);
}

static int apply_lineup(Spelunkr* s, char* text) {
    size_t len = strlen(text);
    log_printf("data: lineup.json %.0f KB, clock offset %.0f s", len / 1024.0, s->have_time ? s->offset_ms / 1000 : 0);
    char* r = engine_call(s->js, "setLineup", "s", text);
    free(text);
    if (!r) return fail(s, "lineup: %s", engine_error(s->js));
    free(r);
    {   // spelunkr stamped a newer engine number than the app was written for: say so once
        // (the app reads it anyway - see noteEngine in glue.js)
        static int told;
        char* en = engine_call(s->js, "engineNote", "");
        if (en && en[0] && !told) { log_printf("data: spelunkr.tv is on schedule engine %s (app written for 5) - reading it anyway", en); told = 1; }
        free(en);
    }
    char* lines = engine_call(s->js, "channelsLines", "");
    if (!lines) return fail(s, "lineup: %s", engine_error(s->js));
    s->nch = 0;
    char* save = NULL;
    for (char* l = strtok_r(lines, "\n", &save); l && s->nch < SPK_MAX_CHANNELS; l = strtok_r(NULL, "\n", &save)) {
        char* f[5] = { 0 };
        if (split(l, f, 5) < 5) continue;
        SpkChannel* c = &s->ch[s->nch++];
        COPY(c->id, f[0]); COPY(c->dial, f[1]); COPY(c->name, f[2]); COPY(c->color, f[3]); COPY(c->description, f[4]);
    }
    free(lines);
    return s->nch ? 0 : fail(s, "lineup had no channels%s", NULL);
}

int spk_channel_count(const Spelunkr* s) { return s->nch; }
const SpkChannel* spk_channel(const Spelunkr* s, int i) { return i >= 0 && i < s->nch ? &s->ch[i] : NULL; }

int spk_load_channel(Spelunkr* s, const char* id) {
    free(engine_call(s->js, "setNow", "d", spk_now_ms(s)));   // (which day file: by server time)
    char* list = engine_call(s->js, "manifestsFor", "s", id);
    if (!list) return fail(s, "%s", engine_error(s->js));
    // list is a JSON array of plain path strings: ["manifests/a.json","..."]
    int rc = 0;
    for (char* p = strchr(list, '"'); p && !rc; p = strchr(p, '"')) {
        char* q = strchr(p + 1, '"');
        if (!q) break;
        *q = 0;
        const char* path = p + 1;
        char* text = fetch_asset(s, path);
        if (!text) { rc = -1; break; }                      // fetch_asset set the error
        char* ok = engine_call(s->js, "stage", "ss", path, text);
        free(text);
        if (!ok) { rc = fail(s, "schedule: %.200s", engine_error(s->js)); break; }
        free(ok);
        char* plat = engine_call(s->js, "platformFor", "s", path);
        if (plat && plat[0]) {
            char* ptext = fetch_asset(s, plat);
            char* pok = ptext ? engine_call(s->js, "stage", "ss", plat, ptext) : NULL;
            free(ptext);
            if (!pok) rc = fail(s, "platform file %s", plat);
            free(pok);
        }
        free(plat);
        p = q + 1;
    }
    free(list);
    if (!rc) {
        char* ok = engine_call(s->js, "loadChannel", "s", id);
        if (!ok) rc = fail(s, "schedule: %s", engine_error(s->js));
        free(ok);
    }
    free(engine_call(s->js, "clearStaged", ""));
    engine_gc(s->js);
    return rc;
}

int spk_channel_cached(Spelunkr* s, const char* id) {
    if (!s->cache[0]) return 0;
    free(engine_call(s->js, "setNow", "d", spk_now_ms(s)));
    char* list = engine_call(s->js, "manifestsFor", "s", id);
    if (!list) return 0;
    int ok = 1;
    for (char* p = strchr(list, '"'); p && ok; p = strchr(p, '"')) {
        char* q = strchr(p + 1, '"');
        if (!q) break;
        *q = 0;
        char cp[300];
        cache_path(s, p + 1, cp, sizeof(cp));
        FILE* f = fopen(cp, "rb");
        if (f) fclose(f); else ok = 0;
        p = q + 1;
    }
    free(list);
    return ok;
}

void spk_unload_channel(Spelunkr* s, const char* id) {
    free(engine_call(s->js, "unloadChannel", "s", id));
    engine_gc(s->js);
}

int spk_tune(Spelunkr* s, const char* id, double at_ms, SpkTune* t) {
    char* lines = engine_call(s->js, "tuneLines", "sd", id, at_ms);
    if (!lines) return fail(s, "%s", engine_error(s->js));
    memset(t, 0, sizeof(*t));
    char* save = NULL;
    for (char* l = strtok_r(lines, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char* f[4] = { 0 };
        int n = split(l, f, 4);
        const char* k = f[0], *v = n > 1 ? f[1] : "";
        if (!strcmp(k, "card") && n >= 4 && t->ncards < SPK_MAX_CARDS) {
            t->cards[t->ncards].start = (uint32_t)atof(f[1]);
            t->cards[t->ncards].end = (uint32_t)atof(f[2]);
            COPY(t->cards[t->ncards].text, f[3]);
            t->ncards++;
        }
        else if (!strcmp(k, "type")) COPY(t->type, v);
        else if (!strcmp(k, "title")) COPY(t->title, v);
        else if (!strcmp(k, "year")) COPY(t->year, v);
        else if (!strcmp(k, "nextTitle")) COPY(t->next_title, v);
        else if (!strcmp(k, "url")) COPY(t->url, v);
        else if (!strcmp(k, "archiveId")) COPY(t->archive_id, v);
        else if (!strcmp(k, "videoKey")) COPY(t->video_key, v);
        else if (!strcmp(k, "moov")) t->moov_bytes = atof(v);
        else if (!strcmp(k, "needsLookup")) t->needs_lookup = !strcmp(v, "true");
        else if (!strcmp(k, "seek")) t->seek = atof(v);
        else if (!strcmp(k, "startMs")) t->start_ms = atof(v);
        else if (!strcmp(k, "endMs")) t->end_ms = atof(v);
        else if (!strcmp(k, "offset")) t->offset = atof(v);
        else if (!strcmp(k, "audioUrl")) COPY(t->audio_url, v);
        else if (!strcmp(k, "audioSeek")) t->audio_seek = atof(v);
        else if (!strcmp(k, "audioFallback") && t->nfallbacks < 3) { COPY(t->audio_fallback[t->nfallbacks], v); t->nfallbacks++; }
        else if (!strcmp(k, "channel.id")) COPY(t->channel.id, v);
        else if (!strcmp(k, "channel.dial")) COPY(t->channel.dial, v);
        else if (!strcmp(k, "channel.name")) COPY(t->channel.name, v);
        else if (!strcmp(k, "channel.color")) COPY(t->channel.color, v);
    }
    free(lines);
    return 0;
}

int spk_guide_row(Spelunkr* s, const char* id, double at_ms, SpkGuideRow* g) {
    char* lines = engine_call(s->js, "guideLines", "sd", id, at_ms);
    if (!lines) return fail(s, "%s", engine_error(s->js));
    memset(g, 0, sizeof(*g));
    char* save = NULL;
    for (char* l = strtok_r(lines, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char* f[2] = { 0 };
        if (split(l, f, 2) < 2) continue;
        if (!strcmp(f[0], "title")) COPY(g->title, f[1]);
        else if (!strcmp(f[0], "year")) COPY(g->year, f[1]);
        else if (!strcmp(f[0], "type")) COPY(g->type, f[1]);
        else if (!strcmp(f[0], "nextTitle")) COPY(g->next_title, f[1]);
        else if (!strcmp(f[0], "endMs")) g->end_ms = atof(f[1]);
        else if (!strcmp(f[0], "nextStartMs")) g->next_start_ms = atof(f[1]);
    }
    free(lines);
    return 0;
}

int spk_lookup_file(Spelunkr* s, SpkTune* t) {
    if (!t->archive_id[0]) return fail(s, "no archive id%s", NULL);
    char url[400];
    snprintf(url, sizeof(url), "https://archive.org/metadata/%s", t->archive_id);
    char* body = NULL;
    size_t len;
    if (http_get(s->http, url, &body, &len, 8u << 20) != 200) { free(body); return fail(s, "metadata lookup failed for %s", t->archive_id); }
    char* r = engine_call(s->js, "pickFile", "ss", t->archive_id, body);
    free(body);
    if (!r || !r[0]) { free(r); return fail(s, "no playable file in %s", t->archive_id); }
    snprintf(t->url, sizeof(t->url), "%s", r);
    free(r);
    t->needs_lookup = 0;
    return 0;
}

int spk_mirror_url(Spelunkr* s, const char* archive_id, const char* tape_url, const char* avoid_host, char* out, size_t n) {
    char url[400];
    snprintf(url, sizeof(url), "https://archive.org/metadata/%s", archive_id);
    char* body = NULL;
    size_t len;
    if (http_get(s->http, url, &body, &len, 8u << 20) != 200) { free(body); return fail(s, "metadata lookup failed for %s", archive_id); }
    char* r = engine_call(s->js, "mirrorUrl", "sss", body, tape_url, avoid_host);
    free(body);
    if (!r || !r[0]) { free(r); return fail(s, "no mirror for %s", archive_id); }
    snprintf(out, n, "%s", r);
    free(r);
    return 0;
}

// ----------------------------------------------------------------- reactions

static char sb_url[128], sb_key[512];

static int ensure_supabase(Spelunkr* s, int force) {
    char path[300];
    snprintf(path, sizeof(path), "%s/supabase.txt", s->cache);
    if (!force && sb_url[0] && sb_key[0]) return 0;
    if (!force && s->cache[0]) {
        char* c = read_file(path);
        if (c && sscanf(c, "%127s %511s", sb_url, sb_key) == 2) { free(c); return 0; }
        free(c);
    }
    char* html = NULL; size_t len;
    if (http_get(s->http, "https://spelunkr.tv/", &html, &len, 2u << 20) != 200) { free(html); return fail(s, "couldn't reach spelunkr.tv%s", NULL); }
    char* bundle = engine_call(s->js, "findBundle", "s", html);
    free(html);
    if (!bundle || !bundle[0]) { free(bundle); return fail(s, "couldn't find the site's script%s", NULL); }
    char url[400];
    snprintf(url, sizeof(url), "https://spelunkr.tv%s", bundle);
    free(bundle);
    char* js = NULL;
    if (http_get(s->http, url, &js, &len, 16u << 20) != 200) { free(js); return fail(s, "couldn't load the site's script%s", NULL); }
    char* found = engine_call(s->js, "findSupabase", "s", js);
    free(js);
    if (!found || sscanf(found, "%127s %511s", sb_url, sb_key) != 2) { free(found); sb_url[0] = 0; return fail(s, "couldn't find the reaction service%s", NULL); }
    free(found);
    if (s->cache[0]) {
        FILE* f = fopen(path, "w");
        if (f) { fprintf(f, "%s %s\n", sb_url, sb_key); fclose(f); }
    }
    log_printf("reactions: service found (%s)", sb_url);
    return 0;
}

int spk_prime_reactions(Spelunkr* s, int force) { return ensure_supabase(s, force); }
int spk_reactions_ready(void) { return sb_url[0] && sb_key[0]; }

int spk_post_reaction(Http* h, const char* video_id, double t_s, const char* emoji, int* retry_ms) {
    if (!spk_reactions_ready()) return -2;
    char url[200], apikey[560], auth[580], body[600], esc[400];
    size_t k = 0;
    for (const char* p = video_id; *p && k + 2 < sizeof(esc); p++) {
        if (*p == '"' || *p == '\\') esc[k++] = '\\';
        esc[k++] = *p;
    }
    esc[k] = 0;
    snprintf(url, sizeof(url), "%s/rest/v1/reactions", sb_url);
    snprintf(apikey, sizeof(apikey), "apikey: %s", sb_key);
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", sb_key);
    snprintf(body, sizeof(body), "{\"video_id\":\"%s\",\"timestamp_s\":%ld,\"emoji\":\"%s\",\"user_id\":null}", esc, (long)(t_s < 0 ? 0 : t_s), emoji);
    const char* jwt_headers[] = { "Content-Type: application/json", "Prefer: return=minimal", apikey, auth, NULL };
    const char* pub_headers[] = { "Content-Type: application/json", "Prefer: return=minimal", apikey, NULL };
    char* resp = NULL;
    int st = http_post_body(h, url, strncmp(sb_key, "eyJ", 3) ? pub_headers : jwt_headers, body, &resp, 8192);
    if (retry_ms) {
        *retry_ms = 0;
        const char* r = resp ? strstr(resp, "retry_ms") : NULL;     // {"retry_ms" : 1911, "wait_ms" : 3000}
        if (r) { r = strchr(r, ':'); if (r) *retry_ms = atoi(r + 1); }
        const char* w = resp ? strstr(resp, "wait_ms") : NULL;
        if (w) { w = strchr(w, ':'); if (w && atoi(w + 1) > *retry_ms) *retry_ms = atoi(w + 1); }
    }
    log_printf("reactions: sent %s at %lds -> HTTP %d%s%.120s", emoji, (long)t_s, st, st >= 300 && resp ? " " : "", st >= 300 && resp ? resp : "");
    free(resp);
    return st;
}

int spk_send_reaction(Spelunkr* s, const char* video_id, double t_s, const char* emoji) {
    for (int attempt = 0; attempt < 2; attempt++) {
        if (ensure_supabase(s, attempt)) return -1;
        char url[200], apikey[560], auth[580], body[600], esc[400];
        size_t k = 0;
        for (const char* p = video_id; *p && k + 2 < sizeof(esc); p++) {     // JSON-escape the id
            if (*p == '"' || *p == '\\') esc[k++] = '\\';
            esc[k++] = *p;
        }
        esc[k] = 0;
        snprintf(url, sizeof(url), "%s/rest/v1/reactions", sb_url);
        snprintf(apikey, sizeof(apikey), "apikey: %s", sb_key);
        snprintf(auth, sizeof(auth), "Authorization: Bearer %s", sb_key);
        // timestamp_s is a whole number of seconds in the site's database
        snprintf(body, sizeof(body), "{\"video_id\":\"%s\",\"timestamp_s\":%ld,\"emoji\":\"%s\",\"user_id\":null}", esc, (long)(t_s < 0 ? 0 : t_s), emoji);
        const char* jwt_headers[] = { "Content-Type: application/json", "Prefer: return=minimal", apikey, auth, NULL };
        const char* pub_headers[] = { "Content-Type: application/json", "Prefer: return=minimal", apikey, NULL };
        char* resp = NULL;
        int st = http_post_body(s->http, url, strncmp(sb_key, "eyJ", 3) ? pub_headers : jwt_headers, body, &resp, 8192);
        log_printf("reactions: sent %s at %lds -> HTTP %d%s%.160s", emoji, (long)t_s, st, resp && resp[0] ? " " : "", resp ? resp : "");
        free(resp);
        if (st >= 200 && st < 300) return 0;
        if (st != 401 && st != 403) return fail(s, "reaction failed (HTTP %s)", st < 0 ? "error" : "status");
    }
    return -1;
}

double spk_now_ms(const Spelunkr* s) { return (double)s->local_ms() + s->offset_ms; }

void spk_set_time(Spelunkr* s, double unix_ms) {
    s->offset_ms = unix_ms - (double)s->local_ms();
    s->have_time = 1;
}

const char* spk_error(const Spelunkr* s) { return s->err[0] ? s->err : "unknown error"; }
