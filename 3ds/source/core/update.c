// In-app updates (see update.h).
#include "update.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

// ---- tiny JSON helpers (GitHub's release JSON only) ------------------------

// Finds the next "key": in s (not inside an escaped string), before end. Returns
// a pointer just past the colon, or NULL.
static const char* find_key(const char* s, const char* end, const char* key) {
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    size_t pl = strlen(pat);
    for (const char* p = strstr(s, pat); p && (!end || p < end); p = strstr(p + 1, pat)) {
        if (p > s && p[-1] == '\\') continue;                  // \"key\" inside some text
        const char* q = p + pl;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        return q;
    }
    return NULL;
}
// Copies a JSON string value at p (which points at its opening quote). 1 on success.
static int get_str(const char* p, char* out, size_t n) {
    if (!p || *p != '"') return 0;
    p++;
    size_t k = 0;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;                           // (no escapes in the values we need)
        if (k + 1 < n) out[k++] = *p;
        p++;
    }
    out[k] = 0;
    return *p == '"';
}

int upd_parse_release(const char* json, const char* asset, UpdRelease* out) {
    memset(out, 0, sizeof(*out));
    if (!json) return 0;
    if (!get_str(find_key(json, NULL, "tag_name"), out->tag, sizeof(out->tag)) || !out->tag[0]) return 0;
    // Each asset object: "name": "<file>", ... "size": N, "digest": "sha256:...", "browser_download_url": "..."
    for (const char* p = find_key(json, NULL, "name"); p; p = find_key(p, NULL, "name")) {
        char name[96];
        if (!get_str(p, name, sizeof(name)) || strcmp(name, asset)) continue;
        const char* next = find_key(p, NULL, "name");          // the next asset starts here
        const char* end = next ? next : p + strlen(p);
        const char* sz = find_key(p, end, "size");
        const char* dg = find_key(p, end, "digest");
        const char* u = find_key(p, end, "browser_download_url");
        if (!sz || !u) return 0;
        out->size = (uint32_t)strtoul(sz, NULL, 10);
        if (!get_str(u, out->url, sizeof(out->url))) return 0;
        char d[80] = "";
        if (dg && get_str(dg, d, sizeof(d)) && !strncmp(d, "sha256:", 7) && strlen(d + 7) == 64)
            for (int i = 0; i < 64; i++) out->sha256[i] = (char)tolower((unsigned char)d[7 + i]);
        return out->size > 0 && !strncmp(out->url, "https://", 8);
    }
    return 0;
}

static int parse_ver(const char* s, int v[3]) {
    if (!s) return 0;
    if (*s == 'v' || *s == 'V') s++;
    for (int i = 0; i < 3; i++) {
        if (!isdigit((unsigned char)*s)) return 0;
        v[i] = (int)strtol(s, (char**)&s, 10);
        if (i < 2) { if (*s != '.') return 0; s++; }
    }
    return *s == 0 || *s == '-' || *s == '+';                 // (pre-release tags like v1.2.0-beta parse as 1.2.0)
}
int upd_version_cmp(const char* a, const char* b) {
    int x[3], y[3];
    if (!parse_ver(a, x) || !parse_ver(b, y)) return -2;
    for (int i = 0; i < 3; i++) if (x[i] != y[i]) return x[i] > y[i] ? 1 : -1;
    return 0;
}

// ---- CIA header -> TMD -> title ID + version ---------------------------------
static uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
int upd_cia_title(const uint8_t* d, size_t n, uint64_t* title_id, uint16_t* version) {
    if (!d || n < 0x20) return 0;
    uint32_t hdr = le32(d), cert = le32(d + 8), tik = le32(d + 12), tmdsz = le32(d + 16);
    #define AL64(x) (((uint64_t)(x) + 63) & ~(uint64_t)63)
    uint64_t tmd = AL64(AL64(AL64(hdr) + cert) + tik);
    if (tmdsz < 0xC4 || tmd + 4 > n) return 0;
    uint32_t sig = be32(d + tmd), sigsz;
    switch (sig) {
        case 0x10000: case 0x10003: sigsz = 0x200 + 0x3C; break;   // RSA-4096
        case 0x10001: case 0x10004: sigsz = 0x100 + 0x3C; break;   // RSA-2048
        case 0x10002: case 0x10005: sigsz = 0x3C + 0x40; break;    // ECDSA
        default: return 0;
    }
    uint64_t h = tmd + 4 + sigsz;                             // TMD header
    if (h + 0x9E > n) return 0;
    uint64_t id = 0;
    for (int i = 0; i < 8; i++) id = id << 8 | d[h + 0x4C + i];
    *title_id = id;
    *version = (uint16_t)(d[h + 0x9C] << 8 | d[h + 0x9D]);
    return 1;
}

// ---- SHA-256 -----------------------------------------------------------------
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(UpdSha* s, const uint8_t* p) {
    uint32_t w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i*4] << 24 | (uint32_t)p[i*4+1] << 16 | (uint32_t)p[i*4+2] << 8 | p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15], 7) ^ ROR(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2], 17) ^ ROR(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}
void upd_sha_init(UpdSha* s) {
    static const uint32_t H0[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    memcpy(s->h, H0, sizeof(H0)); s->len = 0; s->n = 0;
}
void upd_sha_update(UpdSha* s, const void* data, size_t len) {
    const uint8_t* p = (const uint8_t*)data;
    s->len += len;
    while (len) {
        size_t k = 64 - s->n; if (k > len) k = len;
        memcpy(s->buf + s->n, p, k); s->n += (uint32_t)k; p += k; len -= k;
        if (s->n == 64) { sha_block(s, s->buf); s->n = 0; }
    }
}
void upd_sha_hex(UpdSha* s, char out[65]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, z = 0;
    upd_sha_update(s, &pad, 1);
    while (s->n != 56) upd_sha_update(s, &z, 1);
    uint8_t L[8]; for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
    upd_sha_update(s, L, 8);
    for (int i = 0; i < 8; i++) snprintf(out + i * 8, 9, "%08x", (unsigned)s->h[i]);
}

// ---- download + install (3DS only) ------------------------------------------------
#ifdef __3DS__
#include <3ds.h>
#include "http.h"
#include "log.h"

#define CHUNK (256 * 1024)

const char* upd_install(Http* h, const UpdRelease* r, volatile uint32_t* done, volatile int* cancel) {
    static char msg[96];
    *done = 0;
    static char url[2048];                                        // GitHub's signed storage address is ~900 characters: keep all of it
    if (http_resolve(h, r->url, url, sizeof(url)) < 0) {          // GitHub redirects to its file storage: go there directly
        log_printf("update: couldn't reach %s (%s)", r->url, http_error(h));
        return "Couldn't reach GitHub. Check Wi-Fi and try again.";
    }
    log_printf("update: download address is %u characters", (unsigned)strlen(url));
    uint8_t* buf = malloc(CHUNK);
    if (!buf) return "Not enough memory to download the update.";
    Result rc = amInit();
    if (R_FAILED(rc)) { free(buf); log_printf("update: amInit failed %08lX", (unsigned long)rc); return "Couldn't start the system installer."; }
    Handle cia = 0;
    rc = AM_StartCiaInstall(MEDIATYPE_SD, &cia);
    if (R_FAILED(rc)) { free(buf); amExit(); log_printf("update: AM_StartCiaInstall failed %08lX", (unsigned long)rc); return "The system installer said no (is the SD card full?)."; }
    log_printf("update: installing %s (%lu bytes)", r->tag, (unsigned long)r->size);
    UpdSha sha; upd_sha_init(&sha);
    const char* err = NULL;
    uint32_t off = 0;
    int fails = 0;
    u64 my_id = 0;
    AM_TitleEntry mine = { 0 };
    bool have_mine = R_SUCCEEDED(APT_GetProgramID(&my_id)) && R_SUCCEEDED(AM_GetTitleInfo(MEDIATYPE_SD, 1, &my_id, &mine));
    while (off < r->size) {
        if (*cancel) { err = "Update cancelled."; break; }
        uint32_t want = r->size - off < CHUNK ? r->size - off : CHUNK;
        int got = http_range(h, url, off, buf, want);
        if (got <= 0) {                                       // a hiccup: try this piece again (3 times)
            if (++fails > 3) { err = "The download kept failing. Try again later."; break; }
            log_printf("update: piece at %lu failed (%s), retrying", (unsigned long)off, http_error(h));
            svcSleepThread(1000 * 1000000LL);
            if (http_resolve(h, r->url, url, sizeof(url)) < 0)      // ask GitHub for a fresh storage address (the old one may be refused or expired)
                log_printf("update: couldn't refresh the download address (%s)", http_error(h));
            continue;
        }
        fails = 0;
        if (off == 0) {                                       // the CIA's own title ID and version, before writing anything
            uint64_t id = 0; uint16_t v = 0;
            if (upd_cia_title(buf, (size_t)got, &id, &v)) {
                log_printf("update: %s is title %016llX version %u.%u.%u; installed: %s %u.%u.%u", r->tag, (unsigned long long)id, v >> 10, (v >> 4) & 63, v & 15,
                           have_mine ? "yes" : "unknown", mine.version >> 10, (mine.version >> 4) & 63, mine.version & 15);
                // The system installer won't put an older title version over a newer one
                // (a test build can be numbered higher than a release).
                if (have_mine && id == my_id && v < mine.version) {
                    snprintf(msg, sizeof(msg), "This copy is a newer build (%u.%u.%u) than %s. Delete SPELUNKR with FBI, then install %s.",
                             mine.version >> 10, (mine.version >> 4) & 63, mine.version & 15, r->tag, r->tag);
                    err = msg;
                    break;
                }
            } else log_printf("update: couldn't read the title version from the download");
        }
        upd_sha_update(&sha, buf, (size_t)got);
        u32 wr = 0;
        rc = FSFILE_Write(cia, &wr, off, buf, (u32)got, 0);
        if (R_FAILED(rc) || wr != (u32)got) {
            log_printf("update: write at %lu failed %08lX (wrote %lu of %d)", (unsigned long)off, (unsigned long)rc, (unsigned long)wr, got);
            if (R_MODULE(rc) == RM_FS && R_SUMMARY(rc) == RS_OUTOFRESOURCE) snprintf(msg, sizeof(msg), "The SD card is full (error %08lX).", (unsigned long)rc);
            else snprintf(msg, sizeof(msg), "The system installer refused the update (error %08lX).", (unsigned long)rc);
            err = msg;
            break;
        }
        off += (uint32_t)got;
        *done = off;
    }
    free(buf);
    if (!err && r->sha256[0]) {
        char hex[65];
        upd_sha_hex(&sha, hex);
        if (strcmp(hex, r->sha256)) { log_printf("update: SHA-256 mismatch: got %s, GitHub says %s", hex, r->sha256); err = "The download was damaged. Try again."; }
        else log_printf("update: SHA-256 matches GitHub's digest");
    }
    if (err) {
        AM_CancelCIAInstall(cia);
        amExit();
        log_printf("update: not installed - %s", err);
        return err;
    }
    rc = AM_FinishCiaInstall(cia);
    amExit();
    if (R_FAILED(rc)) {
        log_printf("update: AM_FinishCiaInstall failed %08lX", (unsigned long)rc);
        snprintf(msg, sizeof(msg), "The installer refused the update (error %08lX).", (unsigned long)rc);
        return msg;
    }
    log_printf("update: %s installed", r->tag);
    return NULL;
}
#endif
