#include "mp4demux.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK_SIZE   32768u      // metadata cache block (bigger blocks fetched more data, not fewer requests)
#define BLOCK_COUNT  8
#define TABLE_SPAN   2048u       // entries fetched per lazy-table refill (bigger spans measured: more data, same requests)
#define WINDOW_SIZE  (m->win_cap)      // per tape: 1 MB per download connection (see mp4_set_window)
#define WINDOW_DEFAULT (1024u * 1024u)
#define WINDOWS      2
#define SCAN_BYTES   (256u * 1024u)
#define MAX_FULL_TABLE (24u * 1024u * 1024u)
#define FOURCC(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static uint16_t be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t be32(const uint8_t* p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static uint64_t be64(const uint8_t* p) { return ((uint64_t)be32(p) << 32) | be32(p + 4); }

typedef struct {
    uint64_t off;       // file offset of first entry
    uint32_t count;
    uint8_t  esz;       // bytes per entry
    uint32_t first, n;  // cached entry range
    uint8_t* buf;
} LazyTable;

typedef struct {
    int       present;
    uint32_t  handler;
    uint32_t  timescale;
    uint64_t  duration;
    uint16_t  width, height;
    uint32_t  nsamples;

    uint32_t  stts_n;  uint32_t* stts;   // (count, delta) pairs
    uint32_t  stss_n;  uint32_t* stss;   // 1-based sync samples; NULL = all sync
    LazyTable stsc;                      // (first_chunk, spc, sdi), 12 bytes each
    uint32_t  stsz_const;
    LazyTable stsz;
    LazyTable stco;

    uint8_t*  stsd; uint32_t stsd_len;

    // Iteration state
    int       eof;
    uint32_t  cur;          // current sample
    uint32_t  chunk;        // 0-based chunk of cur
    uint32_t  chunk_first;  // first sample of that chunk
    uint32_t  stsc_i;
    uint32_t  spc;          // samples per chunk in the current stsc run
    uint32_t  next_first;   // 0-based first chunk of the next run (UINT32_MAX = none)
    uint64_t  offset;       // file offset of cur
    uint64_t  dts;          // decode time of cur (timescale units)
    uint32_t  stts_i, stts_rem;

    // Edit list (edts/elst): where the track really starts on the timeline.
    int       has_ctts;     // B-frame composition offsets present
    double    empty_s;      // initial empty edit: track starts this much later (s)
    int64_t   media_time;   // first used edit's start inside the media (timescale units)
    double    shift;        // seconds added to sample times to get presentation times
} Track;

typedef struct {
    uint64_t off;
    uint32_t len;
    uint32_t stamp;
    uint8_t* data;
} Window;

typedef struct {
    uint64_t index;     // block number, UINT64_MAX = empty
    uint32_t len;       // valid bytes
    uint32_t stamp;
    uint8_t  data[BLOCK_SIZE];
} Block;

struct Mp4 {
    mp4_read_fn read;
    void*       ctx;
    Track       t[2];   // 0 video, 1 audio
    uint32_t    movie_ts;   // mvhd timescale (edit list durations are in it)
    int         sparse;     // slideshow: read only what's asked (keyframes) + whole audio chunks
    uint8_t*    moov_buf;   // the whole index, when it was small enough to read at once
    uint64_t    moov_off;
    uint32_t    moov_len;
    mp4_readv_fn readv;     // optional: several ranges in one request (slideshow audio batches)
    // Slideshow audio batch: the next few seconds of audio chunks, fetched in one request.
    #define ABATCH_MAX 90
    uint8_t*    abuf;
    int         an;
    uint64_t    aoff[ABATCH_MAX];
    uint32_t    alen[ABATCH_MAX], apos[ABATCH_MAX];
    Block*      blocks;
    Window      win[WINDOWS];
    uint32_t    win_next;       // size of the next window read: small right after a seek, growing to WINDOW_SIZE
    uint32_t    win_cap;        // biggest read (and window buffer size)
    uint32_t    clock;
    Mp4Info     info;
    Mp4Stats    stats;
    char        err[128];
    int         io_failed;          // a network read failed (never mistake that for missing data)
};

static int fail(Mp4* m, const char* msg) {
    snprintf(m->err, sizeof(m->err), "%s", msg);
    return -1;
}

// --------------------------------------------------------------------------
// Raw reads (counted) and the metadata block cache

static uint8_t* win_alloc(Mp4* m) {
    uint8_t* p = malloc(m->win_cap);
    if (!p && m->win_cap > WINDOW_DEFAULT) {                  // not enough memory: back to 1 MB windows
        m->win_cap = WINDOW_DEFAULT;
        if (m->win_next > m->win_cap) m->win_next = m->win_cap;
        for (int i = 0; i < WINDOWS; i++) if (m->win[i].data) { free(m->win[i].data); m->win[i].data = NULL; m->win[i].len = 0; }
        p = malloc(m->win_cap);
    }
    return p;
}

static int raw_read(Mp4* m, uint64_t off, void* buf, uint32_t len) {
    if (m->moov_buf && off >= m->moov_off && off + len <= m->moov_off + m->moov_len) {
        memcpy(buf, m->moov_buf + (off - m->moov_off), len);   // the tape's index, already in memory
        return (int)len;
    }
    m->stats.requests++;
    int n = m->read(m->ctx, off, buf, len);
    if (n > 0) m->stats.bytes += (uint64_t)n;
    if (n < 0) m->io_failed = 1;
    return n;
}

static Block* get_block(Mp4* m, uint64_t index) {
    Block* victim = &m->blocks[0];
    for (int i = 0; i < BLOCK_COUNT; i++) {
        Block* b = &m->blocks[i];
        if (b->index == index) { b->stamp = ++m->clock; return b; }
        if (b->stamp < victim->stamp) victim = b;
    }
    int n = raw_read(m, index * BLOCK_SIZE, victim->data, BLOCK_SIZE);
    if (n <= 0) return NULL;
    victim->index = index;
    victim->len = (uint32_t)n;
    victim->stamp = ++m->clock;
    return victim;
}

// Reads metadata through the cache. Returns bytes copied (short at EOF) or -1.
static int meta_read(Mp4* m, uint64_t off, void* dst, uint32_t len) {
    uint8_t* out = dst;
    uint32_t done = 0;
    while (done < len) {
        uint64_t pos = off + done;
        Block* b = get_block(m, pos / BLOCK_SIZE);
        if (!b) return done ? (int)done : -1;
        uint32_t in = (uint32_t)(pos % BLOCK_SIZE);
        if (in >= b->len) break;
        uint32_t n = b->len - in;
        if (n > len - done) n = len - done;
        memcpy(out + done, b->data + in, n);
        done += n;
        if (b->len < BLOCK_SIZE) break; // EOF
    }
    return (int)done;
}

// Large contiguous metadata (e.g. stts) bypasses the cache.
static uint8_t* read_alloc(Mp4* m, uint64_t off, uint32_t len) {
    if (len > MAX_FULL_TABLE) return NULL;
    uint8_t* p = malloc(len ? len : 1);
    if (!p) return NULL;
    int n = len <= BLOCK_SIZE ? meta_read(m, off, p, len) : raw_read(m, off, p, len);
    if (n != (int)len) { free(p); return NULL; }
    return p;
}

// --------------------------------------------------------------------------
// Lazy tables (stsz, stco/co64): fetched TABLE_SPAN entries at a time

static int lazy_get(Mp4* m, LazyTable* t, uint32_t i, uint64_t* out) {
    if (i >= t->count) return -1;
    if (!t->buf || i < t->first || i >= t->first + t->n) {
        uint32_t first = (i / TABLE_SPAN) * TABLE_SPAN;
        uint32_t n = t->count - first < TABLE_SPAN ? t->count - first : TABLE_SPAN;
        if (!t->buf) t->buf = malloc((size_t)TABLE_SPAN * t->esz);
        if (!t->buf) return -1;
        if (raw_read(m, t->off + (uint64_t)first * t->esz, t->buf, n * t->esz) != (int)(n * t->esz)) return -1;
        t->first = first;
        t->n = n;
    }
    const uint8_t* p = t->buf + (size_t)(i - t->first) * t->esz;
    *out = t->esz == 8 ? be64(p) : t->esz == 2 ? be16(p) : be32(p);
    return 0;
}

static int sample_size(Mp4* m, Track* tk, uint32_t i, uint32_t* out) {
    if (tk->stsz_const) { *out = tk->stsz_const; return 0; }
    uint64_t v;
    if (lazy_get(m, &tk->stsz, i, &v)) return -1;
    *out = (uint32_t)v;
    return 0;
}

// stsc entry i -> 0-based first chunk and samples-per-chunk.
static int stsc_get(Mp4* m, Track* tk, uint32_t i, uint32_t* first0, uint32_t* spc) {
    LazyTable* t = &tk->stsc;
    uint64_t dummy;
    if (lazy_get(m, t, i, &dummy)) return -1;          // ensures entry i is cached
    const uint8_t* p = t->buf + (size_t)(i - t->first) * 12;
    *first0 = be32(p) - 1;
    *spc = be32(p + 4);
    return 0;
}

// Finds the stsc run containing sample s without reading the whole table.
// Long tapes can have multi-megabyte chunk maps, so this streams entries in
// from whichever end of the table is nearer to s and stops at the target.
static int stsc_find(Mp4* m, Track* tk, uint32_t s, uint32_t* entry, uint64_t* sbase) {
    uint32_t n = tk->stsc.count, nchunks = tk->stco.count;
    const uint32_t per = SCAN_BYTES / 12;
    uint8_t* buf = malloc(SCAN_BYTES);
    if (!buf) return -1;
    int forward = (uint64_t)s * 2 < tk->nsamples;
    if (forward) {
        uint64_t base = 0;
        uint32_t pf = 0, pspc = 0;
        for (uint32_t i = 0; i < n;) {
            uint32_t want = n - i < per ? n - i : per;
            if (raw_read(m, tk->stsc.off + (uint64_t)i * 12, buf, want * 12) != (int)(want * 12)) { free(buf); return -1; }
            for (uint32_t j = 0; j < want; j++, i++) {
                uint32_t f = be32(buf + j * 12) - 1, spc = be32(buf + j * 12 + 4);
                if (i) {
                    uint64_t run = (uint64_t)(f - pf) * pspc;
                    if (s < base + run) { *entry = i - 1; *sbase = base; free(buf); return 0; }
                    base += run;
                }
                pf = f; pspc = spc;
            }
        }
        *entry = n - 1; *sbase = base;
    } else {
        uint64_t after = 0;
        uint32_t nf = nchunks;
        for (uint32_t i = n; i > 0;) {
            uint32_t want = i < per ? i : per;
            uint32_t first = i - want;
            if (raw_read(m, tk->stsc.off + (uint64_t)first * 12, buf, want * 12) != (int)(want * 12)) { free(buf); return -1; }
            for (uint32_t j = want; j > 0; j--) {
                uint32_t k = first + j - 1;
                uint32_t f = be32(buf + (j - 1) * 12) - 1, spc = be32(buf + (j - 1) * 12 + 4);
                after += (uint64_t)(nf - f) * spc;
                uint64_t sb = tk->nsamples > after ? tk->nsamples - after : 0;
                if (sb <= s) { *entry = k; *sbase = sb; free(buf); return 0; }
                nf = f;
            }
            i = first;
        }
        *entry = 0; *sbase = 0;
    }
    free(buf);
    return 0;
}

// --------------------------------------------------------------------------
// Box walking

typedef struct {
    uint64_t off;       // box start
    uint64_t size;      // total size
    uint32_t type;
    uint32_t hdr;       // header length
} Box;

static int read_box(Mp4* m, uint64_t off, uint64_t end, Box* b) {
    uint8_t h[16];
    if (off + 8 > end) return 0;
    int n = meta_read(m, off, h, 16);
    if (n < 8) return 0;
    uint64_t size = be32(h);
    b->type = be32(h + 4);
    b->hdr = 8;
    if (size == 1) {
        if (n < 16) return 0;
        size = be64(h + 8);
        b->hdr = 16;
    } else if (size == 0) {
        size = end - off;
    }
    if (size < b->hdr) return 0;
    b->off = off;
    b->size = size;
    return 1;
}

static void parse_stbl(Mp4* m, Track* tk, uint64_t off, uint64_t end) {
    Box b;
    for (uint64_t p = off; read_box(m, p, end, &b); p += b.size) {
        uint64_t pay = b.off + b.hdr;
        uint8_t h[12];
        switch (b.type) {
        case FOURCC('s', 't', 's', 'd'):
            if (b.size - b.hdr < 65536) {
                tk->stsd_len = (uint32_t)(b.size - b.hdr);
                tk->stsd = read_alloc(m, pay, tk->stsd_len);
            }
            break;
        case FOURCC('c', 't', 't', 's'):
            tk->has_ctts = 1;
            break;
        case FOURCC('s', 't', 't', 's'):
            if (meta_read(m, pay, h, 8) == 8) {
                tk->stts_n = be32(h + 4);
                uint8_t* raw = read_alloc(m, pay + 8, tk->stts_n * 8);
                if (raw) {
                    tk->stts = malloc(tk->stts_n * 8);
                    for (uint32_t i = 0; tk->stts && i < tk->stts_n * 2; i++) tk->stts[i] = be32(raw + i * 4);
                    free(raw);
                }
            }
            break;
        case FOURCC('s', 't', 's', 's'):
            if (meta_read(m, pay, h, 8) == 8) {
                tk->stss_n = be32(h + 4);
                uint8_t* raw = read_alloc(m, pay + 8, tk->stss_n * 4);
                if (raw) {
                    tk->stss = malloc(tk->stss_n * 4 + 4);
                    for (uint32_t i = 0; tk->stss && i < tk->stss_n; i++) tk->stss[i] = be32(raw + i * 4);
                    free(raw);
                }
            }
            break;
        case FOURCC('s', 't', 's', 'c'):
            if (meta_read(m, pay, h, 8) == 8) {
                tk->stsc.off = pay + 8;
                tk->stsc.count = be32(h + 4);
                tk->stsc.esz = 12;
            }
            break;
        case FOURCC('s', 't', 's', 'z'):
            if (meta_read(m, pay, h, 12) == 12) {
                tk->stsz_const = be32(h + 4);
                tk->nsamples = be32(h + 8);
                tk->stsz.off = pay + 12;
                tk->stsz.count = tk->nsamples;
                tk->stsz.esz = 4;
            }
            break;
        case FOURCC('s', 't', 'z', '2'):
            if (meta_read(m, pay, h, 12) == 12) {
                uint8_t field = h[7];
                tk->nsamples = be32(h + 8);
                if (field == 16) { tk->stsz.off = pay + 12; tk->stsz.count = tk->nsamples; tk->stsz.esz = 2; }
                else log_printf("mp4: stz2 with %u-bit sizes not supported", field);
            }
            break;
        case FOURCC('s', 't', 'c', 'o'):
        case FOURCC('c', 'o', '6', '4'):
            if (meta_read(m, pay, h, 8) == 8) {
                tk->stco.off = pay + 8;
                tk->stco.count = be32(h + 4);
                tk->stco.esz = b.type == FOURCC('c', 'o', '6', '4') ? 8 : 4;
            }
            break;
        }
    }
}

static void parse_container(Mp4* m, Track* tk, uint64_t off, uint64_t end) {
    Box b;
    for (uint64_t p = off; read_box(m, p, end, &b); p += b.size) {
        uint64_t pay = b.off + b.hdr, bend = b.off + b.size;
        uint8_t h[96];
        switch (b.type) {
        case FOURCC('m', 'd', 'i', 'a'):
        case FOURCC('m', 'i', 'n', 'f'):
            parse_container(m, tk, pay, bend);
            break;
        case FOURCC('s', 't', 'b', 'l'):
            parse_stbl(m, tk, pay, bend);
            break;
        case FOURCC('t', 'k', 'h', 'd'): {
            int n = meta_read(m, pay, h, 92);
            int v1 = n > 0 && h[0] == 1;
            int wo = v1 ? 88 : 76;
            if (n >= wo + 8) { tk->width = be16(h + wo); tk->height = be16(h + wo + 4); }
            break;
        }
        case FOURCC('m', 'd', 'h', 'd'): {
            int n = meta_read(m, pay, h, 32);
            if (n >= 24 && h[0] == 0) { tk->timescale = be32(h + 12); tk->duration = be32(h + 16); }
            else if (n >= 32) { tk->timescale = be32(h + 20); tk->duration = be64(h + 24); }
            break;
        }
        case FOURCC('h', 'd', 'l', 'r'):
            if (meta_read(m, pay, h, 12) == 12) tk->handler = be32(h + 8);
            break;
        case FOURCC('e', 'd', 't', 's'):
            parse_container(m, tk, pay, bend);
            break;
        case FOURCC('e', 'l', 's', 't'): {
            // Up to the first two entries: an optional empty edit (media_time -1,
            // a delay before the track starts), then where playback begins.
            int n = meta_read(m, pay, h, 48);
            if (n < 8) break;
            int v1 = h[0] == 1;
            uint32_t cnt = be32(h + 4), esz = v1 ? 20 : 12;
            for (uint32_t e = 0; e < cnt && e < 2 && 8 + (e + 1) * esz <= (uint32_t)n; e++) {
                const uint8_t* q = h + 8 + e * esz;
                uint64_t seg = v1 ? be64(q) : be32(q);
                int64_t mt = v1 ? (int64_t)be64(q + 8) : (int64_t)(int32_t)be32(q + 4);
                if (mt == -1) { tk->empty_s += m->movie_ts ? (double)seg / m->movie_ts : 0; continue; }
                tk->media_time = mt;
                break;
            }
            break;
        }
        }
    }
}

static void free_track(Track* tk) {
    free(tk->stts); free(tk->stss); free(tk->stsd);
    free(tk->stsz.buf); free(tk->stco.buf); free(tk->stsc.buf);
    memset(tk, 0, sizeof(*tk));
}

// Finds a child box inside a sample entry's trailing boxes.
static const uint8_t* find_child(const uint8_t* p, const uint8_t* end, uint32_t type, uint32_t* len) {
    while (p + 8 <= end) {
        uint32_t sz = be32(p);
        if (sz < 8 || p + sz > end) return NULL;
        if (be32(p + 4) == type) { *len = sz - 8; return p + 8; }
        p += sz;
    }
    return NULL;
}

// ---------------------------------------------------------------- H.264 SPS
// The track header gives the *display* size, which differs from the coded
// picture for anamorphic rips (e.g. 720x480 shown as 640x480). The hardware
// decoder must be configured with the real size, so read it from the SPS.

typedef struct { const uint8_t* p; uint32_t len, bit; uint8_t* rbsp; } Bits;

static uint32_t bits_u(Bits* b, int n) {
    uint32_t v = 0;
    while (n--) {
        uint32_t byte = b->bit >> 3;
        int bitv = byte < b->len ? (b->p[byte] >> (7 - (b->bit & 7))) & 1 : 0;
        v = (v << 1) | (uint32_t)bitv;
        b->bit++;
    }
    return v;
}
static uint32_t bits_ue(Bits* b) {
    int zeros = 0;
    while (zeros < 32 && bits_u(b, 1) == 0) zeros++;
    return zeros ? ((1u << zeros) - 1 + bits_u(b, zeros)) : 0;
}
static int32_t bits_se(Bits* b) { uint32_t k = bits_ue(b); return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2); }
static void skip_scaling_list(Bits* b, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; j++) {
        if (next) next = (last + bits_se(b) + 256) % 256;
        last = next ? next : last;
    }
}

int h264_sps_size(const uint8_t* sps, uint32_t len, uint16_t* w, uint16_t* h) {
    if (len < 4) return -1;
    uint8_t* r = malloc(len);                      // strip emulation-prevention bytes
    if (!r) return -1;
    uint32_t n = 0, zeros = 0;
    for (uint32_t i = 1; i < len; i++) {           // skip NAL header byte
        if (zeros >= 2 && sps[i] == 3) { zeros = 0; continue; }
        zeros = sps[i] == 0 ? zeros + 1 : 0;
        r[n++] = sps[i];
    }
    Bits b = { r, n, 0, r };
    uint32_t profile = bits_u(&b, 8);
    bits_u(&b, 16);                                 // constraint flags + level
    bits_ue(&b);                                    // sps id
    uint32_t chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
        profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        chroma = bits_ue(&b);
        if (chroma == 3) bits_u(&b, 1);
        bits_ue(&b); bits_ue(&b);                   // bit depths
        bits_u(&b, 1);
        if (bits_u(&b, 1))                          // seq_scaling_matrix_present
            for (int i = 0; i < (chroma != 3 ? 8 : 12); i++)
                if (bits_u(&b, 1)) skip_scaling_list(&b, i < 6 ? 16 : 64);
    }
    bits_ue(&b);                                    // log2_max_frame_num
    uint32_t poc = bits_ue(&b);
    if (poc == 0) bits_ue(&b);
    else if (poc == 1) {
        bits_u(&b, 1); bits_se(&b); bits_se(&b);
        uint32_t cycle = bits_ue(&b);
        for (uint32_t i = 0; i < cycle && i < 256; i++) bits_se(&b);
    }
    bits_ue(&b);                                    // max_num_ref_frames
    bits_u(&b, 1);
    uint32_t mbw = bits_ue(&b) + 1, mbh = bits_ue(&b) + 1;
    uint32_t frame_mbs_only = bits_u(&b, 1);
    if (!frame_mbs_only) bits_u(&b, 1);
    bits_u(&b, 1);                                  // direct_8x8_inference
    uint32_t width = mbw * 16, height = (2 - frame_mbs_only) * mbh * 16;
    if (bits_u(&b, 1)) {                            // frame cropping
        uint32_t l = bits_ue(&b), rr = bits_ue(&b), t = bits_ue(&b), bo = bits_ue(&b);
        uint32_t cx = chroma == 0 || chroma == 3 ? 1 : 2;
        uint32_t cy = (chroma == 1 ? 2 : 1) * (2 - frame_mbs_only);
        width -= (l + rr) * cx;
        height -= (t + bo) * cy;
    }
    free(r);
    if (width < 16 || height < 16 || width > 4096 || height > 4096) return -1;
    *w = (uint16_t)width;
    *h = (uint16_t)height;
    return 0;
}

int h264_sps_format(const uint8_t* sps, uint32_t len, uint8_t* profile, uint8_t* chroma, uint8_t* bitdepth, uint8_t* progressive) {
    if (len < 4) return -1;
    uint8_t* r = malloc(len);
    if (!r) return -1;
    uint32_t n = 0, zeros = 0;
    for (uint32_t i = 1; i < len; i++) {
        if (zeros >= 2 && sps[i] == 3) { zeros = 0; continue; }
        zeros = sps[i] == 0 ? zeros + 1 : 0;
        r[n++] = sps[i];
    }
    Bits b = { r, n, 0, r };
    uint32_t prof = bits_u(&b, 8);
    bits_u(&b, 16);
    bits_ue(&b);
    uint32_t chr = 1, depth = 8;
    if (prof == 100 || prof == 110 || prof == 122 || prof == 244 || prof == 44 ||
        prof == 83 || prof == 86 || prof == 118 || prof == 128 || prof == 138 || prof == 139 || prof == 134) {
        chr = bits_ue(&b);
        if (chr == 3) bits_u(&b, 1);
        depth = bits_ue(&b) + 8;
        bits_ue(&b);
        bits_u(&b, 1);
        if (bits_u(&b, 1))
            for (int i = 0; i < (chr != 3 ? 8 : 12); i++)
                if (bits_u(&b, 1)) skip_scaling_list(&b, i < 6 ? 16 : 64);
    }
    bits_ue(&b);
    uint32_t poc = bits_ue(&b);
    if (poc == 0) bits_ue(&b);
    else if (poc == 1) { bits_u(&b, 1); bits_se(&b); bits_se(&b); uint32_t c = bits_ue(&b); for (uint32_t i = 0; i < c && i < 256; i++) bits_se(&b); }
    bits_ue(&b); bits_u(&b, 1);
    bits_ue(&b); bits_ue(&b);
    uint32_t fmo = bits_u(&b, 1);
    free(r);
    *profile = (uint8_t)prof; *chroma = (uint8_t)chr; *bitdepth = (uint8_t)depth; *progressive = (uint8_t)fmo;
    return 0;
}

// Reads an MPEG-4 descriptor length (1-4 bytes, 7 bits each).
static uint32_t desc_len(const uint8_t** p, const uint8_t* end) {
    uint32_t len = 0;
    for (int i = 0; i < 4 && *p < end; i++) {
        uint8_t c = *(*p)++;
        len = (len << 7) | (c & 0x7F);
        if (!(c & 0x80)) break;
    }
    return len;
}

static void parse_codecs(Mp4* m) {
    Mp4Info* in = &m->info;
    Track* v = &m->t[0];
    if (v->present && v->stsd && v->stsd_len > 8 + 86) {
        const uint8_t* e = v->stsd + 8;            // first sample entry
        uint32_t esz = be32(e);
        const uint8_t* end = e + (esz < v->stsd_len - 8 ? esz : v->stsd_len - 8);
        in->video_fourcc = be32(e + 4);
        uint32_t clen;
        const uint8_t* c = find_child(e + 8 + 78, end, FOURCC('a', 'v', 'c', 'C'), &clen);
        if (c && clen >= 7) {
            in->nal_length_size = (c[4] & 3) + 1;
            const uint8_t* q = c + 5, *ce = c + clen;
            int nsps = *q++ & 0x1F;
            for (int i = 0; i < nsps && q + 2 <= ce; i++) {
                uint16_t l = be16(q); q += 2;
                if (!in->sps) { in->sps = q; in->sps_len = l; }
                q += l;
            }
            if (q < ce) {
                int npps = *q++;
                for (int i = 0; i < npps && q + 2 <= ce; i++) {
                    uint16_t l = be16(q); q += 2;
                    if (!in->pps) { in->pps = q; in->pps_len = l; }
                    q += l;
                }
            }
        }
    }
    if (in->sps && h264_sps_size(in->sps, in->sps_len, &in->coded_width, &in->coded_height) != 0)
        in->coded_width = in->coded_height = 0;
    if (in->sps) h264_sps_format(in->sps, in->sps_len, &in->h264_profile, &in->h264_chroma, &in->h264_bitdepth, &in->h264_progressive);
    Track* a = &m->t[1];
    if (a->present && a->stsd && a->stsd_len > 8 + 36) {
        const uint8_t* e = a->stsd + 8;
        uint32_t esz = be32(e);
        const uint8_t* end = e + (esz < a->stsd_len - 8 ? esz : a->stsd_len - 8);
        in->audio_fourcc = be32(e + 4);
        uint16_t version = be16(e + 16);
        in->channels = be16(e + 24);
        in->sample_rate = be32(e + 32) >> 16;
        const uint8_t* kids = e + 36 + (version == 1 ? 16 : version == 2 ? 36 : 0);
        uint32_t clen;
        const uint8_t* esds = find_child(kids, end, FOURCC('e', 's', 'd', 's'), &clen);
        if (!esds) { // QuickTime: esds inside 'wave'
            uint32_t wlen;
            const uint8_t* wave = find_child(kids, end, FOURCC('w', 'a', 'v', 'e'), &wlen);
            if (wave) esds = find_child(wave, wave + wlen, FOURCC('e', 's', 'd', 's'), &clen);
        }
        if (esds && clen > 4) {
            const uint8_t* q = esds + 4, *ee = esds + clen;
            while (q + 2 < ee) {
                uint8_t tag = *q++;
                uint32_t l = desc_len(&q, ee);
                if (tag == 0x03) { uint8_t fl = q[2]; q += 3; if (fl & 0x80) q += 2; if (fl & 0x40) q += 1 + *q; if (fl & 0x20) q += 2; }
                else if (tag == 0x04) { if (q < ee) in->audio_oti = q[0]; q += 13; }
                else if (tag == 0x05) { in->asc = q; in->asc_len = l; break; }
                else q += l;
            }
        }
    }
}

static void (*g_index_hook)(void* user, uint64_t bytes);
static void* g_index_hook_user;
void mp4_set_index_hook(void (*hook)(void* user, uint64_t bytes), void* user) { g_index_hook = hook; g_index_hook_user = user; }

Mp4* mp4_open(mp4_read_fn read, void* ctx) {
    Mp4* m = calloc(1, sizeof(Mp4));
    if (m) m->win_cap = WINDOW_DEFAULT;
    if (!m) return NULL;
    m->read = read;
    m->ctx = ctx;
    m->blocks = calloc(BLOCK_COUNT, sizeof(Block));
    if (!m->blocks) { free(m); return NULL; }
    for (int i = 0; i < BLOCK_COUNT; i++) m->blocks[i].index = UINT64_MAX;

    // Top level: hop box to box (over mdat if needed) until moov.
    Box b;
    int found = 0;
    uint64_t p = 0;
    for (int hops = 0; hops < 64 && read_box(m, p, UINT64_MAX, &b); hops++, p += b.size) {
        if (b.type != FOURCC('m', 'o', 'o', 'v')) continue;
        found = 1;
        if (g_index_hook) g_index_hook(g_index_hook_user, b.size);   // (the tuner warns about very long tapes)
        // The whole index in ONE request (when it's a sensible size): on servers
        // that take 1-2 s per request, reading it - and the seek's table lookups
        // inside it - piece by piece took ~20 round trips (23 s on CH 204).
        if (b.size <= 768u * 1024 && b.size > 64) {      // (bigger ones: the full download would cost more than the round trips)
            uint8_t* mb = malloc((size_t)b.size);
            if (mb && raw_read(m, b.off, mb, (uint32_t)b.size) == (int)b.size) {
                m->moov_buf = mb; m->moov_off = b.off; m->moov_len = (uint32_t)b.size;
            } else free(mb);
        }
        Box tb;
        uint64_t end = b.off + b.size;
        for (uint64_t q = b.off + b.hdr; read_box(m, q, end, &tb); q += tb.size) {
            if (tb.type == FOURCC('m', 'v', 'h', 'd')) {
                uint8_t mh[24];
                int n = meta_read(m, tb.off + tb.hdr, mh, 24);
                if (n >= 16) m->movie_ts = mh[0] == 1 ? (n >= 24 ? be32(mh + 20) : 0) : be32(mh + 12);
                continue;
            }
            if (tb.type != FOURCC('t', 'r', 'a', 'k')) continue;
            Track tk;
            memset(&tk, 0, sizeof(tk));
            parse_container(m, &tk, tb.off + tb.hdr, tb.off + tb.size);
            int slot = tk.handler == FOURCC('v', 'i', 'd', 'e') ? 0 : tk.handler == FOURCC('s', 'o', 'u', 'n') ? 1 : -1;
            if (slot < 0 && tk.stsd && tk.stsd_len >= 16) {
                // Some tapes label tracks oddly (e.g. 'url '): go by the codec instead.
                uint32_t codec = be32(tk.stsd + 12);
                if (codec == FOURCC('a', 'v', 'c', '1') || codec == FOURCC('a', 'v', 'c', '3') ||
                    codec == FOURCC('h', 'v', 'c', '1') || codec == FOURCC('m', 'p', '4', 'v')) slot = 0;
                else if (codec == FOURCC('m', 'p', '4', 'a') || codec == FOURCC('a', 'c', '-', '3')) slot = 1;
                if (slot >= 0) log_printf("mp4: track labelled '%c%c%c%c' treated as %s (codec %c%c%c%c)",
                    (char)(tk.handler >> 24), (char)(tk.handler >> 16), (char)(tk.handler >> 8), (char)tk.handler,
                    slot ? "audio" : "video", (char)(codec >> 24), (char)(codec >> 16), (char)(codec >> 8), (char)codec);
            }
            int ok = tk.timescale && tk.nsamples && tk.stts && tk.stsc.count && tk.stco.count;
            if (!ok || slot < 0)
                log_printf("mp4: track '%c%c%c%c' %s (timescale %u, samples %u, stts %u%s, stsc %u, stco %u, stsz %s)",
                    (char)(tk.handler >> 24), (char)(tk.handler >> 16), (char)(tk.handler >> 8), (char)tk.handler,
                    ok ? "ignored" : "REJECTED", (unsigned)tk.timescale, (unsigned)tk.nsamples, (unsigned)tk.stts_n, tk.stts ? "" : " (not loaded)",
                    (unsigned)tk.stsc.count, (unsigned)tk.stco.count, tk.stsz_const ? "const" : tk.stsz.esz ? "ok" : "missing");
            if (slot >= 0 && ok && !m->t[slot].present) {
                // Presentation shift from the edit list. Video with B-frame offsets
                // (ctts): its media_time only cancels the B-frame delay, which our
                // decode-time-based display timing already doesn't add - skip it.
                double mt = tk.timescale ? (double)tk.media_time / tk.timescale : 0;
                tk.shift = tk.empty_s - ((slot == 0 && tk.has_ctts) ? 0 : mt);
                if (tk.shift > 30 || tk.shift < -30) tk.shift = 0;          // nonsense: ignore
                if (tk.shift > 0.001 || tk.shift < -0.001)
                    log_printf("mp4: %s edit list shifts it %+.0f ms (empty %.0f ms, start %.0f ms%s)", slot ? "audio" : "video",
                               tk.shift * 1000, tk.empty_s * 1000, mt * 1000, slot == 0 && tk.has_ctts ? ", B-frame offset left to the decoder" : "");
                tk.present = 1; m->t[slot] = tk;
            }
            else free_track(&tk);
        }
        break;
    }
    if (m->io_failed) { fail(m, "network read failed while opening"); return m; }
    if (!found) { fail(m, "no moov box"); return m; }
    if (!m->t[0].present && !m->t[1].present) { fail(m, "no playable tracks"); return m; }

    Mp4Info* in = &m->info;
    in->has_video = m->t[0].present;
    in->has_audio = m->t[1].present;
    if (in->has_video) {
        Track* v = &m->t[0];
        in->width = v->width;
        in->height = v->height;
        if (v->stts_n && v->stts[1]) in->fps = (double)v->timescale / v->stts[1];
        in->duration = (double)v->duration / v->timescale;
    } else {
        in->duration = (double)m->t[1].duration / m->t[1].timescale;
    }
    parse_codecs(m);
    return m;
}

// --------------------------------------------------------------------------
// Positioning and iteration

static uint32_t time_to_sample(const Track* tk, uint64_t ts) {
    uint64_t t = 0;
    uint32_t s = 0;
    for (uint32_t i = 0; i < tk->stts_n; i++) {
        uint64_t cnt = tk->stts[2 * i], d = tk->stts[2 * i + 1];
        if (d && t + cnt * d > ts) return s + (uint32_t)((ts - t) / d);
        t += cnt * d;
        s += (uint32_t)cnt;
    }
    return s ? s - 1 : 0;
}

static int locate(Mp4* m, Track* tk, uint32_t s) {
    if (s >= tk->nsamples) { tk->eof = 1; return 0; }
    tk->eof = 0;
    tk->cur = s;

    // Decode time
    tk->dts = 0;
    uint32_t base = 0;
    tk->stts_i = 0;
    tk->stts_rem = 0;
    for (uint32_t i = 0; i < tk->stts_n; i++) {
        uint32_t cnt = tk->stts[2 * i];
        if (s < base + cnt) { tk->dts += (uint64_t)(s - base) * tk->stts[2 * i + 1]; tk->stts_i = i; tk->stts_rem = base + cnt - s; break; }
        tk->dts += (uint64_t)cnt * tk->stts[2 * i + 1];
        base += cnt;
    }

    // Chunk: locate the stsc run holding s, then the chunk within it.
    uint32_t nchunks = tk->stco.count, n = tk->stsc.count;
    uint32_t i;
    uint64_t sbase;
    if (stsc_find(m, tk, s, &i, &sbase)) return fail(m, "chunk map read failed");
    uint32_t f, spc, nf, nspc;
    if (stsc_get(m, tk, i, &f, &spc)) return fail(m, "chunk map read failed");
    for (;;) {
        if (i + 1 < n) { if (stsc_get(m, tk, i + 1, &nf, &nspc)) return fail(m, "chunk map read failed"); }
        else nf = nchunks;
        uint64_t run = (uint64_t)(nf - f) * spc;
        if (spc && (s < sbase + run || i + 1 >= n)) break;
        sbase += run; i++; f = nf; spc = nspc;
    }
    tk->chunk = f + (uint32_t)((s - sbase) / spc);
    tk->chunk_first = (uint32_t)(sbase + (uint64_t)(tk->chunk - f) * spc);
    tk->stsc_i = i;
    tk->spc = spc;
    tk->next_first = i + 1 < n ? nf : UINT32_MAX;
    uint64_t off;
    if (lazy_get(m, &tk->stco, tk->chunk, &off)) return fail(m, "chunk offset read failed");
    for (uint32_t j = tk->chunk_first; j < s; j++) {
        uint32_t sz;
        if (sample_size(m, tk, j, &sz)) return fail(m, "sample size read failed");
        off += sz;
    }
    tk->offset = off;
    return 0;
}

static int advance(Mp4* m, Track* tk) {
    uint32_t prev = tk->cur;
    if (++tk->cur >= tk->nsamples) { tk->eof = 1; return 0; }

    if (tk->cur - tk->chunk_first >= tk->spc) {
        tk->chunk++;
        tk->chunk_first = tk->cur;
        if (tk->chunk >= tk->next_first) {
            uint32_t f, spc;
            tk->stsc_i++;
            if (stsc_get(m, tk, tk->stsc_i, &f, &spc)) return fail(m, "chunk map read failed");
            tk->spc = spc;
            tk->next_first = UINT32_MAX;
            if (tk->stsc_i + 1 < tk->stsc.count && stsc_get(m, tk, tk->stsc_i + 1, &tk->next_first, &spc)) return fail(m, "chunk map read failed");
        }
        if (lazy_get(m, &tk->stco, tk->chunk, &tk->offset)) return fail(m, "chunk offset read failed");
    } else {
        uint32_t sz;
        if (sample_size(m, tk, prev, &sz)) return fail(m, "sample size read failed");
        tk->offset += sz;
    }

    if (tk->stts_i < tk->stts_n) {
        tk->dts += tk->stts[2 * tk->stts_i + 1];
        if (--tk->stts_rem == 0 && ++tk->stts_i < tk->stts_n) tk->stts_rem = tk->stts[2 * tk->stts_i];
    }
    return 0;
}

int mp4_seek(Mp4* m, double t, double* video_start) {
    m->win_next = WINDOW_SIZE / 4;      // first picture sooner: 256 KB, then 512 KB, then full windows
    if (m->err[0]) return -1;
    double vstart = t;
    if (m->t[0].present) {
        Track* v = &m->t[0];
        double vt = t - v->shift; if (vt < 0) vt = 0;
        uint32_t s = time_to_sample(v, (uint64_t)(vt * v->timescale));
        uint32_t k = s;
        if (v->stss && v->stss_n) {
            uint32_t lo = 0, hi = v->stss_n; // largest stss[i] <= s+1
            while (hi - lo > 1) { uint32_t mid = (lo + hi) / 2; if (v->stss[mid] <= s + 1) lo = mid; else hi = mid; }
            k = v->stss[lo] - 1;
        }
        if (locate(m, v, k)) return -1;
        vstart = (double)v->dts / v->timescale + v->shift;
    }
    if (m->t[1].present) {
        Track* a = &m->t[1];
        double at = t - a->shift; if (at < 0) at = 0;
        if (locate(m, a, time_to_sample(a, (uint64_t)(at * a->timescale)))) return -1;
    }
    if (video_start) *video_start = vstart;
    return 0;
}

static int is_key(const Track* tk, uint32_t s) {
    if (!tk->stss) return 1;
    uint32_t lo = 0, hi = tk->stss_n;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (tk->stss[mid] < s + 1) lo = mid + 1; else hi = mid; }
    return lo < tk->stss_n && tk->stss[lo] == s + 1;
}

int mp4_next(Mp4* m, Mp4Sample* out) {
    if (m->err[0]) return -1;
    int pick = -1;
    double best = 0;
    for (int i = 0; i < 2; i++) {
        Track* tk = &m->t[i];
        if (!tk->present || tk->eof) continue;
        double tt = (double)tk->dts / tk->timescale + tk->shift;   // presentation timeline (edit list)
        if (pick < 0 || tt < best) { pick = i; best = tt; }
    }
    if (pick < 0) return 0;
    Track* tk = &m->t[pick];
    uint32_t sz;
    if (sample_size(m, tk, tk->cur, &sz)) return fail(m, "sample size read failed");
    out->track = pick;
    out->index = tk->cur;
    out->offset = tk->offset;
    out->size = sz;
    out->time = best;
    out->keyframe = pick == 0 ? is_key(tk, tk->cur) : 1;
    if (advance(m, tk)) return -1;
    return 1;
}

// Two shared read-ahead windows, least-recently-used. Interleaved files
// serve both tracks from one window; files with tracks far apart in the
// file settle into one window per track.
void mp4_set_sparse(Mp4* m, int on) { if (m) m->sparse = on; }

// Bigger reads when the downloads are split across connections: archive.org can
// take a second or more to start each request, so with 3 connections the 1 MB
// window (333 KB each) spent much of its time waiting to start. 1 MB per
// connection spreads that wait over three times the data.
void mp4_set_window(Mp4* m, uint32_t bytes) {
    if (!m || m->win[0].data || m->win[1].data) return;     // only before the first big read
    if (bytes < WINDOW_DEFAULT) bytes = WINDOW_DEFAULT;
    if (bytes > 3u * WINDOW_DEFAULT) bytes = 3u * WINDOW_DEFAULT;
    m->win_cap = bytes;
}
void mp4_set_readv(Mp4* m, mp4_readv_fn fn) { if (m) m->readv = fn; }

// Bytes per second the video needs around the current position: the sizes of
// the next `n` video samples (from the sample table, cheap) over their duration.
double mp4_video_rate(Mp4* m, uint32_t n, double fps) {
    Track* tk = &m->t[0];
    if (!tk->present || fps <= 0) return 0;
    uint64_t sum = 0; uint32_t k = 0;
    for (uint32_t i = tk->cur; i < tk->nsamples && k < n; i++, k++) { uint32_t z; if (sample_size(m, tk, i, &z)) break; sum += z; }
    return k ? sum / (k / fps) : 0;
}

// Audio for the next few seconds, starting at sample s: its chunk's remaining
// samples, then whole following chunks (merging neighbours), up to ABATCH_MAX
// ranges or 160 KB - all in ONE request. Archive.org's files interleave audio and
// video in tiny pieces, so one range per chunk would mean ~20 requests a second.
static int audio_batch(Mp4* m, const Mp4Sample* s) {
    Track* tk = &m->t[1];
    uint64_t off[ABATCH_MAX]; uint32_t len[ABATCH_MAX]; int n = 0;
    uint64_t total = 0;
    // 1) the rest of s's own chunk
    uint32_t last = s->index;
    int in_cur = s->index >= tk->chunk_first && s->index < tk->chunk_first + tk->spc;
    if (in_cur) last = tk->chunk_first + tk->spc - 1;
    uint32_t sum = 0;
    for (uint32_t i = s->index; i <= last && i < tk->nsamples; i++) { uint32_t z; if (sample_size(m, tk, i, &z)) return -1; sum += z; }
    off[n] = s->offset; len[n] = sum ? sum : s->size; total += len[n]; n++;
    // 2) following chunks: walk the chunk map from the current run
    uint32_t c = in_cur ? tk->chunk + 1 : tk->chunk;
    uint32_t sbase = in_cur ? tk->chunk_first + tk->spc : tk->chunk_first;
    uint32_t ri = tk->stsc_i, rf, rspc, nf = 0xFFFFFFFF, nspc;
    if (stsc_get(m, tk, ri, &rf, &rspc)) return -1;
    if (ri + 1 < tk->stsc.count && stsc_get(m, tk, ri + 1, &nf, &nspc)) return -1;
    if (!in_cur && c < tk->chunk) return -1;
    while (n < ABATCH_MAX && total < 160 * 1024 && c < tk->stco.count && sbase < tk->nsamples) {
        while (c >= nf) {                                       // next stsc run
            ri++; rf = nf; rspc = nspc;
            if (ri + 1 < tk->stsc.count) { if (stsc_get(m, tk, ri + 1, &nf, &nspc)) return -1; } else nf = 0xFFFFFFFF;
        }
        uint64_t co;
        if (lazy_get(m, &tk->stco, c, &co)) return -1;
        uint32_t bytes = 0;
        for (uint32_t i = sbase; i < sbase + rspc && i < tk->nsamples; i++) { uint32_t z; if (sample_size(m, tk, i, &z)) return -1; bytes += z; }
        if (n && off[n - 1] + len[n - 1] == co) len[n - 1] += bytes;   // touching: one range
        else { off[n] = co; len[n] = bytes; n++; }
        total += bytes;
        sbase += rspc; c++;
    }
    if (!m->abuf && !(m->abuf = malloc(200 * 1024))) return -1;
    if (total > 200 * 1024) return -1;
    m->stats.requests++;
    int got = m->readv(m->ctx, n, off, len, m->abuf);
    if (got < 0) { m->io_failed = 1; return -1; }
    m->stats.bytes += (uint64_t)got;
    uint32_t pos = 0;
    for (int i = 0; i < n; i++) { m->aoff[i] = off[i]; m->alen[i] = len[i]; m->apos[i] = pos; pos += len[i]; }
    m->an = n;
    return 0;
}
static int audio_from_batch(Mp4* m, const Mp4Sample* s, uint8_t* buf) {
    for (int i = 0; i < m->an; i++)
        if (s->offset >= m->aoff[i] && s->offset + s->size <= m->aoff[i] + m->alen[i]) {
            memcpy(buf, m->abuf + m->apos[i] + (s->offset - m->aoff[i]), s->size);
            return 0;
        }
    return -1;
}

int mp4_read_sample(Mp4* m, const Mp4Sample* s, uint8_t* buf) {
    if (s->size > WINDOW_SIZE) // oversized sample: read directly
        return raw_read(m, s->offset, buf, s->size) == (int)s->size ? 0 : fail(m, "sample read failed");
    Window* w = NULL;
    for (int i = 0; i < WINDOWS; i++) {
        Window* c = &m->win[i];
        if (c->len && s->offset >= c->off && s->offset + s->size <= c->off + c->len) { w = c; break; }
    }
    if (!w && m->sparse) {
        // Slideshow: never pull the in-between video. A keyframe is read exactly;
        // audio is read a whole chunk at a time (its samples sit together), sized
        // from the sample table so no video bytes come along.
        if (s->track == 0)
            return raw_read(m, s->offset, buf, s->size) == (int)s->size ? 0 : fail(m, "sample read failed");
        if (m->readv) {                                          // one request for the next few seconds of audio
            if (audio_from_batch(m, s, buf) == 0) return 0;
            if (audio_batch(m, s) == 0 && audio_from_batch(m, s, buf) == 0) return 0;
            m->readv = NULL;                                     // server won't: fall back to per-chunk reads
        }
        Track* tk = &m->t[1];
        uint32_t last = s->index;
        if (s->index >= tk->chunk_first && s->index < tk->chunk_first + tk->spc) last = tk->chunk_first + tk->spc - 1;
        uint64_t len = 0;
        for (uint32_t i = s->index; i <= last && i < tk->nsamples; i++) {
            uint32_t sz;
            if (sample_size(m, tk, i, &sz)) return fail(m, "sample size read failed");
            if (len + sz > WINDOW_SIZE / 4) break;          // keep each read modest
            len += sz;
        }
        if (len < s->size) len = s->size;
        w = &m->win[1];
        if (!w->data) w->data = win_alloc(m);
        if (!w->data) return fail(m, "out of memory");
        int n = raw_read(m, s->offset, w->data, (uint32_t)len);
        if (n < (int)s->size) return fail(m, "sample read failed");
        w->off = s->offset;
        w->len = (uint32_t)n;
    }
    if (!w) {
        w = &m->win[0];
        for (int i = 1; i < WINDOWS; i++) if (m->win[i].stamp < w->stamp) w = &m->win[i];
        if (!w->data) w->data = win_alloc(m);
        if (!w->data) return fail(m, "out of memory");
        // Start at the other track's next sample if it is just behind us, so
        // one window covers both tracks of an interleaved file.
        uint64_t start = s->offset;
        const Track* o = &m->t[1 - s->track];
        if (o->present && !o->eof && o->offset < start && start - o->offset < WINDOW_SIZE / 2) start = o->offset;
        uint32_t need = (uint32_t)(s->offset - start) + s->size;
        uint32_t want = m->win_next ? m->win_next : WINDOW_SIZE;
        if (want < need) want = need;
        if (want > WINDOW_SIZE) want = WINDOW_SIZE;
        if (m->win_next && m->win_next < WINDOW_SIZE) m->win_next *= 2;
        int n = raw_read(m, start, w->data, want);
        if (n < (int)need) return fail(m, "sample read failed");
        w->off = start;
        w->len = (uint32_t)n;
    }
    w->stamp = ++m->clock;
    memcpy(buf, w->data + (s->offset - w->off), s->size);
    return 0;
}

const Mp4Info* mp4_info(const Mp4* m) { return &m->info; }
const Mp4Stats* mp4_stats(const Mp4* m) { return &m->stats; }
const char* mp4_error(const Mp4* m) { return m->err[0] ? m->err : NULL; }

void mp4_close(Mp4* m) {
    if (!m) return;
    free(m->abuf);
    free(m->moov_buf);
    free_track(&m->t[0]);
    free_track(&m->t[1]);
    for (int i = 0; i < WINDOWS; i++) free(m->win[i].data);
    free(m->blocks);
    free(m);
}
