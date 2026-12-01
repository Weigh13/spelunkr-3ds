// Captions from archive.org subtitle files (header-only, portable C).
//
// About a third of spelunkr's tapes have a subtitle file next to the video in
// their archive.org item: most are archive.org's own speech-recognition captions
// ("<video>.asr.srt"), some were uploaded with the tape (".srt", ".en.srt",
// ".vtt"). The app fetches the item's file list
// (https://archive.org/metadata/<id>/files), picks the subtitle file that
// belongs to the video being played (caps_pick), downloads it and parses it
// (caps_parse); caps_at gives the line for a moment of the tape.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define CAP_MAX_CUES 6000
#define CAP_TEXT_MAX 300
#define CAP_HOLD_MAX_MS 8000   // longest a line stays up (see caps_at)

typedef struct { uint32_t start_ms, end_ms, text; } CapCue;   // text: offset into Caps.pool
typedef struct { CapCue* cue; int n; char* pool; } Caps;

static void caps_free(Caps* c) { free(c->cue); free(c->pool); memset(c, 0, sizeof(*c)); }

// "https://archive.org/download/<id>/<file>" -> id and file (the file %-decoded).
// Returns 0 on success.
static int caps_split_url(const char* url, char* id, size_t idn, char* file, size_t filen) {
    const char* p = strstr(url, "archive.org/download/");
    if (!p) return -1;
    p += 21;
    const char* s = strchr(p, '/');
    if (!s || (size_t)(s - p) >= idn || s == p) return -1;
    memcpy(id, p, (size_t)(s - p)); id[s - p] = 0;
    size_t k = 0;
    for (s++; *s && *s != '?' && *s != '#' && k + 1 < filen; s++) {
        if (s[0] == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hx[3] = { s[1], s[2], 0 };
            file[k++] = (char)strtol(hx, NULL, 16);
            s += 2;
        } else file[k++] = *s;
    }
    file[k] = 0;
    return k ? 0 : -1;
}

// %-encode a file name for a URL path (keeps letters, digits, -._~ and /).
static void caps_url_path(const char* in, char* out, size_t n) {
    static const char HEX[] = "0123456789ABCDEF";
    size_t k = 0;
    for (const unsigned char* s = (const unsigned char*)in; *s && k + 4 < n; s++) {
        if (isalnum(*s) || strchr("-._~/", *s)) out[k++] = (char)*s;
        else { out[k++] = '%'; out[k++] = HEX[*s >> 4]; out[k++] = HEX[*s & 15]; }
    }
    out[k] = 0;
}

static int caps_ends_with(const char* s, const char* end) {
    size_t a = strlen(s), b = strlen(end);
    if (a < b) return 0;
    for (size_t i = 0; i < b; i++) if (tolower((unsigned char)s[a - b + i]) != tolower((unsigned char)end[i])) return 0;
    return 1;
}

// One JSON string value starting just after its opening quote -> UTF-8 in out.
// Returns a pointer just past the closing quote (or NULL).
static const char* caps_json_str(const char* p, char* out, size_t n) {
    size_t k = 0;
    while (*p && *p != '"') {
        unsigned c = (unsigned char)*p++;
        if (c == '\\') {
            char e = *p++;
            if (!e) return NULL;
            if (e == 'u') {
                char hx[5] = { 0 };
                for (int i = 0; i < 4; i++) { if (!isxdigit((unsigned char)p[i])) return NULL; hx[i] = p[i]; }
                p += 4;
                c = (unsigned)strtol(hx, NULL, 16);
                if (c < 0x80) { if (k + 1 < n) out[k++] = (char)c; }
                else if (c < 0x800) { if (k + 2 < n) { out[k++] = (char)(0xC0 | (c >> 6)); out[k++] = (char)(0x80 | (c & 0x3F)); } }
                else if (k + 3 < n) { out[k++] = (char)(0xE0 | (c >> 12)); out[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[k++] = (char)(0x80 | (c & 0x3F)); }
                continue;
            }
            c = e == 'n' ? '\n' : e == 't' ? '\t' : (unsigned char)e;   // \" \\ \/ and the rest
        }
        if (k + 1 < n) out[k++] = (char)c;
    }
    out[k] = 0;
    return *p == '"' ? p + 1 : NULL;
}

// Which subtitle file in the item (metadata JSON) goes with "file"?
// Returns 1 and the file name in out, or 0 if there isn't one.
static int caps_pick(const char* json, const char* file, char* out, size_t n) {
    char stem[512], stem2[512], name[512];
    snprintf(stem, sizeof(stem), "%s", file);
    char* dot = strrchr(stem, '.');
    char* sl = strrchr(stem, '/');
    if (dot && (!sl || dot > sl)) *dot = 0;
    snprintf(stem2, sizeof(stem2), "%s", stem);                  // "x.ia.mp4" -> "x"
    if (caps_ends_with(stem2, ".ia")) stem2[strlen(stem2) - 3] = 0;
    size_t sn = strlen(stem), sn2 = strlen(stem2);
    int videos = 0, best = 0, single = 0;
    char only[512] = "";
    out[0] = 0;
    for (const char* p = json; (p = strstr(p, "\"name\"")) != NULL;) {
        p += 6;
        while (*p == ' ' || *p == ':') p++;
        if (*p != '"') continue;
        p = caps_json_str(p + 1, name, sizeof(name));
        if (!p) break;
        if (caps_ends_with(name, ".mp4") || caps_ends_with(name, ".mkv") || caps_ends_with(name, ".avi") ||
            caps_ends_with(name, ".mpg") || caps_ends_with(name, ".mpeg") || caps_ends_with(name, ".ogv")) { videos++; continue; }
        int srt = caps_ends_with(name, ".srt"), vtt = caps_ends_with(name, ".vtt");
        if (!srt && !vtt) continue;
        single++;
        snprintf(only, sizeof(only), "%s", name);
        int score = 0;
        const char* suffix = NULL;                               // what follows the video's stem
        if (!strncmp(name, stem, sn) && (name[sn] == '.' || name[sn] == '_')) { score = 100; suffix = name + sn; }
        else if (!strncmp(name, stem2, sn2) && (name[sn2] == '.' || name[sn2] == '_')) { score = 90; suffix = name + sn2; }
        if (!score) continue;
        if (suffix[0] == '_') score -= 30;                       // "x_512kb.asr.srt": another copy of the video
        if (srt) score += 5;                                     // SubRip over WebVTT (same text, simpler)
        if (strstr(suffix, ".asr.") || strstr(suffix, "autogenerated")) score -= 3;   // a person's captions first
        // A two-letter language other than English (".ar.vtt", ".es.srt"): only if nothing else.
        for (const char* q = suffix; (q = strchr(q, '.')) != NULL; q++)
            if (isalpha((unsigned char)q[1]) && isalpha((unsigned char)q[2]) && q[3] == '.') {
                if (tolower((unsigned char)q[1]) == 'e' && tolower((unsigned char)q[2]) == 'n') score += 2;
                else score -= 60;
                break;
            }
        if (score > best) { best = score; snprintf(out, n, "%s", name); }
    }
    if (!best && single == 1 && videos <= 1 && only[0]) { snprintf(out, n, "%s", only); best = 1; }   // one video, one subtitle file
    return best > 0;
}

// "01:02:03,456" / "01:02:03.456" / "02:03.456" -> ms; -1 if it isn't a time.
static int64_t caps_time(const char** pp) {
    const char* p = *pp;
    while (*p == ' ') p++;
    long part[3] = { 0, 0, 0 };
    int np = 0;
    while (np < 3) {
        if (!isdigit((unsigned char)*p)) return -1;
        long v = 0;
        while (isdigit((unsigned char)*p)) v = v * 10 + (*p++ - '0');
        part[np++] = v;
        if (*p != ':') break;
        p++;
    }
    long ms = 0;
    if (*p == ',' || *p == '.') {
        p++;
        int d = 0;
        while (isdigit((unsigned char)*p)) { if (d < 3) ms = ms * 10 + (*p - '0'); d++; p++; }
        while (d < 3) { ms *= 10; d++; }
    }
    int64_t s = np == 3 ? part[0] * 3600 + part[1] * 60 + part[2] : np == 2 ? part[0] * 60 + part[1] : -1;
    if (s < 0) return -1;
    *pp = p;
    return s * 1000 + ms;
}

static int caps_cmp(const void* a, const void* b) {
    const CapCue* x = a; const CapCue* y = b;
    return x->start_ms < y->start_ms ? -1 : x->start_ms > y->start_ms;
}

// Parses SubRip (.srt) or WebVTT (.vtt). Formatting tags (<i>, {\an8}) are dropped.
// Returns the number of lines kept (c is empty on 0).
static int caps_parse(const char* buf, size_t len, Caps* c) {
    memset(c, 0, sizeof(*c));
    int cap = 256;
    c->cue = malloc(sizeof(CapCue) * (size_t)cap);
    c->pool = malloc(len + 1);
    if (!c->cue || !c->pool) { caps_free(c); return 0; }
    size_t pk = 0;
    const char* end = buf + len;
    const char* p = buf;
    if (len >= 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    while (p < end) {
        const char* nl = memchr(p, '\n', (size_t)(end - p));
        const char* le = nl ? nl : end;
        const char* arrow = NULL;
        for (const char* q = p; q + 3 <= le; q++) if (q[0] == '-' && q[1] == '-' && q[2] == '>') { arrow = q; break; }
        if (!arrow) { p = le + 1; continue; }
        const char* t = p;
        int64_t a = caps_time(&t);
        t = arrow + 3;
        int64_t b = caps_time(&t);
        p = le + 1;
        // The text: every line up to a blank one.
        size_t start = pk;
        int lines = 0;
        while (p < end) {
            nl = memchr(p, '\n', (size_t)(end - p));
            le = nl ? nl : end;
            const char* e = le;
            while (e > p && (e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) e--;
            if (e == p) { p = le + 1; break; }                     // blank: end of this caption
            int has_arrow = 0;
            for (const char* q = p; q + 3 <= e; q++) if (q[0] == '-' && q[1] == '-' && q[2] == '>') { has_arrow = 1; break; }
            if (has_arrow) break;                                  // no blank line before the next one
            if (lines && pk - start < CAP_TEXT_MAX) c->pool[pk++] = '\n';
            int tag = 0;
            for (const char* q = p; q < e; q++) {
                if (*q == '<' || *q == '{') { tag = *q == '<' ? '>' : '}'; continue; }
                if (tag) { if (*q == tag) tag = 0; continue; }
                if (pk - start < CAP_TEXT_MAX) c->pool[pk++] = *q;
            }
            lines++;
            p = le + 1;
        }
        while (pk > start && (c->pool[pk - 1] == '\n' || c->pool[pk - 1] == ' ')) pk--;
        if (a < 0 || b <= a || pk == start || c->n >= CAP_MAX_CUES) { pk = start; continue; }
        if (c->n == cap) {
            CapCue* m = realloc(c->cue, sizeof(CapCue) * (size_t)cap * 2);
            if (!m) { pk = start; break; }
            c->cue = m; cap *= 2;
        }
        c->pool[pk++] = 0;
        c->cue[c->n].start_ms = (uint32_t)a;
        c->cue[c->n].end_ms = (uint32_t)b;
        c->cue[c->n].text = (uint32_t)start;
        c->n++;
    }
    if (!c->n) { caps_free(c); return 0; }
    qsort(c->cue, (size_t)c->n, sizeof(CapCue), caps_cmp);
    return c->n;
}

// The caption showing "ms" into the tape, or NULL. A line stays up for its
// reading time (2 s + 80 ms a letter, 8 s at most) even if the file says longer:
// speech-to-text files stretch a line over long stretches of music (20-30 s on
// "Roadshow Home Video", where it looked frozen).
static const char* caps_at(const Caps* c, double ms) {
    if (!c->n || ms < 0) return NULL;
    int lo = 0, hi = c->n - 1, at = -1;
    while (lo <= hi) {                                             // last cue starting at or before ms
        int mid = (lo + hi) / 2;
        if (c->cue[mid].start_ms <= ms) { at = mid; lo = mid + 1; } else hi = mid - 1;
    }
    for (int i = at; i >= 0 && i > at - 4; i--)                    // (overlapping cues: the newest one)
        if (ms < c->cue[i].end_ms) {
            const char* t = c->pool + c->cue[i].text;
            double hold = 2000 + 80.0 * (double)strlen(t);
            if (hold > CAP_HOLD_MAX_MS) hold = CAP_HOLD_MAX_MS;
            return ms - c->cue[i].start_ms <= hold ? t : NULL;
        }
    return NULL;
}
