// SPELUNKR 3DS player.
//
// Two sources feed the same packet queues:
//   - companion server: a thread reads the server's packet stream (mono 22 kHz,
//     baseline 400x240 H.264, one frame per timestamp);
//   - direct: a thread runs the tuner (core/tuner.c), which reads Spelunkr and
//     archive.org itself (stereo 32 kHz, tapes at their own resolution, with
//     B-frames and keyframe pre-roll).
// The main thread (player_update, once per frame) feeds PCM to the DSP and
// decodes H.264 on the New 3DS hardware decoder (MVD). Audio is the master clock.

#include "player.h"
#include "net.h"
#include "core/audio.h"
#include "core/tuner.h"
#include "core/log.h"
#include "core/h264poc.h"
#include "sps_patch.h"

#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define OUT_W 400
#define OUT_H 240
#define TEX_W 1024               // texture holds frames up to 1024x512 (decode limit 864x480)
#define TEX_H 512
#define MAX_VW 1280              // decoded directly up to 720p
#define MAX_VH 720
#define HD_W 1920                // larger (up to 1080p): try the decoder's own shrink, else a keyframe slideshow
#define HD_H 1088
#define SLOT_BYTES (MAX_VW * MAX_VH * 2)
#define AUDIO_CH_ID 0
#define NUM_WAVBUFS 24
#define WAVBUF_BYTES 8192
#define MVD_INBUF_SIZE (1024 * 1024)
#define START_BUFFER_MS 1800      // first start of a channel (lower = faster first picture)
#define REBUFFER_MS 8000          // after a stall, refill this much before resuming (fewer, shorter interruptions)
#define SLOW_REBUFFER_MS 22000    // ... on a tape that keeps stalling: fewer, longer pauses
#define MAX_WAIT_MS 15000         // ...but never wait longer than this if we have something to play
#define MAX_AUDIO_QUEUE (2 * 1024 * 1024)
#define MAX_VIDEO_QUEUE (8 * 1024 * 1024)
#define NSLOTS 4                  // decoded frames waiting for their display time (720p-sized each)
#define VIDEO_LEAD_MS 250         // decode this far ahead of display (direct mode)
#define VIDEO_EARLY_MS 20         // a frame takes ~1 refresh to reach the screen: show it this much early
#define DIRECT_BUFFER_MS 30000    // tuner may run up to this far ahead of playback

// ---------------------------------------------------------------- packets

typedef struct Packet {
    struct Packet* next;
    u8 type;
    s32 pts;          // stream ms; video warm-up frames before a program starts are negative
    u32 len;
    u8 data[];
} Packet;

typedef struct { Packet* head; Packet* tail; u32 bytes; } Queue;

static LightLock qlock;
static Queue vq, aq, eq;    // video (NALs + 'S' segment starts), audio PCM, events (P/C/E)

static void q_push(Queue* q, Packet* p) {
    p->next = NULL;
    if (q->tail) q->tail->next = p; else q->head = p;
    q->tail = p;
    q->bytes += p->len;
}
static Packet* q_pop(Queue* q) {
    Packet* p = q->head;
    if (p) { q->head = p->next; if (!q->head) q->tail = NULL; q->bytes -= p->len; }
    return p;
}
static void q_clear(Queue* q) { Packet* p; while ((p = q_pop(q))) free(p); }

static Packet* packet_new(u8 type, double pts, const void* data, u32 len) {
    Packet* p = malloc(sizeof(Packet) + len + 1);
    if (!p) return NULL;
    p->type = type;
    p->pts = (s32)pts;                // keep negatives: clamping made warm-up frames share one timestamp
    p->len = len;
    if (len) memcpy(p->data, data, len);
    p->data[len] = 0;
    return p;
}

static volatile int src_quit;   // (defined with the stream state below)
static void push(u8 type, double pts, const void* data, u32 len) {
    if (src_quit) return;          // a stream thread winding down (channel changed): nothing more of it plays
    Packet* p = packet_new(type, pts, data, len);
    if (!p) return;
    LightLock_Lock(&qlock);
    if (src_quit) { LightLock_Unlock(&qlock); free(p); return; }   // (checked again under the lock: the queues may have just been cleared)
    if (type == 'V' || type == 'U' || type == 'S') q_push(&vq, p);
    else if (type == 'A') q_push(&aq, p);
    else q_push(&eq, p);
    LightLock_Unlock(&qlock);
}

// ---------------------------------------------------------------- state

static volatile PlayerState state = PLAYER_IDLE;
static char message[160];
static ProgramInfo program;
static CardSet cards;
static bool have_program;

static Thread src_thread = NULL;
static volatile int src_quit;
static char s_host[64];
static int s_port;
static char s_chan[64];

static char* d_engine_js;
static char* d_glue_js;
static char d_ca[128], d_cache[160], d_idx[180];
// Channel changes don't wait for the old stream thread (curl can sit in a DNS
// lookup for seconds, and joining it froze the screen: 8.9 s once). It's told to
// stop, its sound and pictures are cleared at once, and the new channel starts
// from player_update as soon as the old thread has finished.
static Thread wj_thread;                                     // (index cache writer, defined below)
static int run_later_cb(void (*fn)(void*), void* arg);
static volatile int wj_cancel;                               // exiting: cut the write in progress short
static volatile bool src_retiring;    // the old thread was told to stop and hasn't finished yet
static char pending_chan[64];         // the channel to start once it has
static u64 retire_t0;

static bool had_stall;          // a stall happened since tuning: use the larger refill target
static u64 buffering_since;
static volatile double st_kbs;  // stream stats for the NOW tab
static volatile u16 st_w, st_h;
static volatile int st_video_ok = 1;

static volatile int vol_q8 = 512;   // volume gain in 1/256 steps (512 = 2x)
static volatile int av_offset_ms;   // user A/V sync nudge (+ = show video earlier)
static volatile bool auto_volume = true;   // lift quiet tapes automatically
static volatile bool vol_reset;            // re-measure loudness (channel change)
static bool slow_tape;                     // keeps stalling: refill deeper before resuming
static u64 last_stall_at;
static volatile float vol_dbg_rms, vol_dbg_auto, vol_dbg_limit, vol_dbg_gain;   // for the log
static volatile int vol_dbg_peak;
static volatile bool paused;
static u32 a_rate = 22050;   // audio format of the current source
static int a_ch = 1;

static void set_message(const char* m) {
    LightLock_Lock(&qlock);
    snprintf(message, sizeof(message), "%s", m);
    LightLock_Unlock(&qlock);
}

static u32 audio_clock(void);
static u32 audio_clock_peek(void);

static u32 queued_audio_ms(void) {
    LightLock_Lock(&qlock);
    u32 b = aq.bytes;
    LightLock_Unlock(&qlock);
    return (u32)((u64)b / (2 * a_ch) * 1000 / a_rate);
}

// ---------------------------------------------------------------- server source

static void server_main(void* arg) {
    (void)arg;
    char path[128];
    snprintf(path, sizeof(path), "/3ds/stream/%s", s_chan);
    int sock = net_open_stream(s_host, s_port, path, &src_quit);
    if (sock < 0) {
        if (!src_quit) { set_message("Can't reach the Spelunkr server. Check it's running."); state = PLAYER_ERROR; }
        return;
    }
    if (state == PLAYER_CONNECTING) state = PLAYER_BUFFERING;
    u8 hdr[9];
    while (!src_quit) {
        if (!net_read_full(sock, hdr, 9, 15000, &src_quit)) break;
        u32 pts = hdr[1] | (hdr[2] << 8) | (hdr[3] << 16) | ((u32)hdr[4] << 24);
        u32 len = hdr[5] | (hdr[6] << 8) | (hdr[7] << 16) | ((u32)hdr[8] << 24);
        if (len > 1024 * 1024) break;
        for (;;) {
            LightLock_Lock(&qlock);
            bool full = aq.bytes > MAX_AUDIO_QUEUE || vq.bytes > MAX_VIDEO_QUEUE;
            LightLock_Unlock(&qlock);
            if (!full || src_quit) break;
            svcSleepThread(10 * 1000000LL);
        }
        Packet* p = malloc(sizeof(Packet) + len + 1);
        if (!p) break;
        p->type = hdr[0]; p->pts = (s32)pts; p->len = len;
        if (len && !net_read_full(sock, p->data, len, 15000, &src_quit)) { free(p); break; }
        p->data[len] = 0;
        LightLock_Lock(&qlock);
        if (p->type == 'V') q_push(&vq, p); else if (p->type == 'A') q_push(&aq, p); else q_push(&eq, p);
        LightLock_Unlock(&qlock);
    }
    net_close(sock);
    if (!src_quit) { set_message("Signal lost. Press A to retune."); state = PLAYER_ERROR; }
}

// ---------------------------------------------------------------- direct source (tuner)

static void esc_append(char* out, size_t n, const char* s) {
    size_t k = strlen(out);
    for (; *s && k + 3 < n; s++) {
        if (*s == '\n') { out[k++] = '\\'; out[k++] = 'n'; }
        else if (*s == '\t') out[k++] = ' ';
        else out[k++] = *s;
    }
    out[k] = 0;
}

static void d_program(void* u, const TunerProgram* p) {
    (void)u;
    static char buf[4096];
    buf[0] = 0;
    esc_append(buf, sizeof(buf), p->info.title);
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t%s\t%s\t%u\t%s\t", p->info.year, p->info.type,
             (unsigned)p->dur_ms, p->info.channel.dial);
    esc_append(buf, sizeof(buf), p->info.channel.name);
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t%s\t", p->info.channel.color);
    esc_append(buf, sizeof(buf), p->info.archive_id);
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t%.3f\t", p->info.seek);
    esc_append(buf, sizeof(buf), p->info.video_key);
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t%.0f", p->info.start_ms + p->info.offset * 1000.0);
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t");
    esc_append(buf, sizeof(buf), p->info.url);                 // (captions: which file of the item)
    snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\t%.0f", p->info.offset > 0 ? p->info.offset * 1000.0 : 0.0);   // how far into the program (NOW tab bar)
    push('P', p->pts_ms, buf, (u32)strlen(buf));
    if (p->info.ncards) {
        snprintf(buf, sizeof(buf), "%u", (unsigned)(p->info.offset * 1000));
        for (int i = 0; i < p->info.ncards; i++) {
            snprintf(buf + strlen(buf), sizeof(buf) - strlen(buf), "\n%u\t%u\t", p->info.cards[i].start, p->info.cards[i].end);
            esc_append(buf, sizeof(buf), p->info.cards[i].text);
        }
        push('C', p->pts_ms, buf, (u32)strlen(buf));
    }
}

static void d_video_start(void* u, uint16_t w, uint16_t h, uint16_t dw, uint16_t dh, double fps, double first, double show, double until) {
    (void)u;
    char buf[200];
    int n = snprintf(buf, sizeof(buf), "%u\t%u\t%.4f\t%.3f\t%.3f\t%.3f\t%u\t%u", w, h, fps, first, show, until, dw, dh);
    push('S', first, buf, (u32)n);
}

static void d_video_au(void* u, double dts, const uint8_t* au, uint32_t len) { (void)u; push('U', dts, au, len); }


static void d_audio(void* u, double pts, const int16_t* pcm, uint32_t frames) {
    (void)u;
    const u32 max_frames = WAVBUF_BYTES / 4;
    while (frames) {
        u32 n = frames < max_frames ? frames : max_frames;
        push('A', pts, pcm, n * 4);                     // volume is applied at playback (audio_feed)
        pcm += n * 2; frames -= n; pts += n * 1000.0 / AUDIO_OUT_RATE;
    }
}

static void d_message(void* u, const char* text) { (void)u; push('E', 0, text, (u32)strlen(text)); }
static void d_stats(void* u, double kbs, uint16_t w, uint16_t h, int video_ok) {
    (void)u; if (kbs > 0) st_kbs = kbs; st_w = w; st_h = h; st_video_ok = video_ok;
}
static int d_stop(void* u) { (void)u; return src_quit; }
static void d_wait_room(void* u) {
    (void)u;
    while (!src_quit && queued_audio_ms() > DIRECT_BUFFER_MS) svcSleepThread(20 * 1000000LL);
}

static int64_t unix_ms_local(void) { return (int64_t)osGetTime() - 2208988800000LL; }   // osGetTime counts from 1900

static Http* d_http;     // kept across channel changes: connections stay warm
static Http* d_http2;    // second connection: tape reads split across both
static Http* d_http3;    // third connection
static volatile int two_connections = 2;   // extra download connections: 0, 1 or 2 (1-3 in total)
static u32 tune_ms_hist[5], tune_ms_n;      // recent tune times (ms), for the live head start
static u32 tune_ms_hist_c[5], tune_ms_n_c;  // ...for tunes whose program was remembered (they load faster)
static volatile int tune_was_cached;        // the tuner says whether this tune's program was remembered
static volatile bool just_woke;            // the next tune follows a wake-up (slower Wi-Fi)
void player_note_wake(void) { just_woke = true; }
static volatile bool v_hold;       // HOME / sleep: keep away from the decoder and the GPU
static volatile bool v_parked;
static void sleep_ms_cb(int ms) { svcSleepThread((s64)ms * 1000000LL); }

static bool mvd_restart;   // (defined with the decoder state below)
static void d_reset_video(void* user) { (void)user; mvd_restart = true; }   // reconnect: fresh decoder for the new segment
static volatile bool want_slideshow;        // the tuner's next video segment is a keyframe slideshow
static u8 sl_sps[512], sl_pps[512];          // the tape's SPS / PPS, for fresh decoders in the slideshow
static bool sl_started;                      // the slideshow has had its first fresh decoder
static u32 sl_sps_n, sl_pps_n;
static bool net_slideshow;                  // showing one now (slow server)
static volatile bool net_sound_only;        // slow server: the tuner stopped sending video
static void d_slideshow(void* user) { (void)user; want_slideshow = true; }
static int d_video_wanted(void* user) { (void)user; return !net_sound_only; }   // the tuner stops sending video when 0
static u64 slide_since;                     // when the slideshow started (watchdog)
static u32 slide_frames0;
bool player_slideshow(void) { return false; }
static char notice_text[160];
static volatile u64 notice_until;
static void d_notice(void* user, const char* text) {             // a few seconds over the picture, not an error
    (void)user;
    snprintf(notice_text, sizeof(notice_text), "%s", text);
    notice_until = osGetTime() + 8000;
    log_printf("notice: %s", text);
}
const char* player_notice(void) { return osGetTime() < notice_until ? notice_text : NULL; }

static void direct_main(void* arg) {
    log_printf("tuner: thread on core %d", (int)svcGetProcessorID());
    (void)arg;
    if (!d_http) d_http = http_new(d_ca[0] ? d_ca : NULL);
    if (two_connections && !d_http2) d_http2 = http_new(d_ca[0] ? d_ca : NULL);
    if (two_connections > 1 && !d_http3) d_http3 = http_new(d_ca[0] ? d_ca : NULL);
    Http* http = d_http;
    static int seen_epoch;
    if (seen_epoch != http_net_epoch) {              // Wi-Fi came back since last time: don't reuse dead connections
        seen_epoch = http_net_epoch;
        http_reset(d_http); if (d_http2) http_reset(d_http2); if (d_http3) http_reset(d_http3);
    }
    if (d_http2) http_set_cancel(d_http2, &src_quit);   // same stop flag as the first connection
    if (d_http3) http_set_cancel(d_http3, &src_quit);
    Engine* js = engine_create(d_engine_js, d_glue_js);
    if (http) http_set_cancel(http, &src_quit);
    if (js) engine_set_interrupt(js, &src_quit);
    Spelunkr* spk = (http && js) ? spk_new(http, js, "https://data.spelunkr.tv/", "https://spelunkr.tv/broadcast/",
                                           d_cache[0] ? d_cache : NULL, unix_ms_local) : NULL;
    log_printf("tuner: start %s (scheduler %s, %d connection%s)", s_chan, js && !engine_failed(js) ? "ok" : engine_error(js), two_connections + 1, two_connections ? "s" : "");
    if (!spk) { if (!src_quit) { set_message("Couldn't start the tuner."); state = PLAYER_ERROR; } goto done; }
    // Lineup (reused if fetched in the last 10 min). Right after waking, Wi-Fi
    // may not be back yet: keep trying instead of giving up.
    // A download that fails is Wi-Fi (or the server); a file that downloads but can't be
    // read means spelunkr.tv changed its data. That one is not a Wi-Fi problem: say so
    // (the old "Waiting for Wi-Fi..." also made the app show NO SIGNAL) and check again
    // once a minute with a fresh download instead of re-reading the cached copy.
    bool format_err = false;
    for (int attempt = 0; format_err ? spk_refresh_lineup(spk) : spk_load_lineup(spk, 10 * 60 * 1000.0); attempt++) {
        if (src_quit) goto done;
        const char* le = spk_error(spk);
        bool net = !le || strstr(le, "couldn't download") || strstr(le, "couldn't reach");
        if (!net) {
            if (!format_err) log_printf("tuner: spelunkr.tv's lineup downloaded but couldn't be read (%s) - not a Wi-Fi problem; checking again every minute", le);
            format_err = true;
            set_message("spelunkr.tv changed how its schedule is published, and this version can't read it yet. Check for an app update in Settings (SELECT).");
            for (int i = 0; i < 600 && !src_quit; i++) svcSleepThread(100 * 1000000LL);   // 60 s
            continue;
        }
        format_err = false;
        if (attempt == 0) log_printf("tuner: lineup unavailable (%s) - waiting for Wi-Fi", le);
        set_message("Waiting for Wi-Fi...");
        for (int i = 0; i < 20 && !src_quit; i++) svcSleepThread(100 * 1000000LL);   // 2 s
        if (attempt % 5 == 4) {                       // still failing: start over with fresh connections
            http_reset(http); if (d_http2) http_reset(d_http2); if (d_http3) http_reset(d_http3);
            log_printf("tuner: lineup still unavailable - fresh connections (try %d)", attempt + 1);
        }
    }
    if (src_quit) goto done;
    set_message("");
    if (state == PLAYER_CONNECTING) state = PLAYER_BUFFERING;
    TunerConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_width = HD_W;       // up to 1080p; the player picks direct / shrink / slideshow
    cfg.max_height = HD_H;
    cfg.now_ms = unix_ms_local;
    // Start this far ahead of live so that, once tuned, the picture lands on live:
    // the average of the last few tune times here (4-20 s), plus extra right after
    // waking up, when Wi-Fi takes longer to come back.
    {
        u32 n = tune_ms_n < 5 ? tune_ms_n : 5, sum = 0;
        for (u32 i = 0; i < n; i++) sum += tune_ms_hist[i];
        double hs = n ? sum / (double)n : 8000;
        if (just_woke) { hs += 6000; just_woke = false; }
        if (hs < 4000) hs = 4000;
        if (hs > 20000) hs = 20000;
        hs += 500;                                     // (tunes landed ~0.5 s behind live on average)
        cfg.head_start_ms = hs;
        log_printf("tuner: starting %.1f s ahead of live (average tune time)", hs / 1000);
        // remembered programs: their own average (until there is one, ~2/3 of the usual)
        u32 nc = tune_ms_n_c < 5 ? tune_ms_n_c : 5, sc = 0;
        for (u32 i = 0; i < nc; i++) sc += tune_ms_hist_c[i];
        double hc = nc ? sc / (double)nc + 700 : hs * 0.66;   // (+0.7 s: remembered tunes landed ~0.9 s behind)
        if (hc < 3000) hc = 3000;
        if (hc > hs) hc = hs;
        cfg.head_start_cached_ms = hc;
        tune_was_cached = 0;
        cfg.was_cached = &tune_was_cached;
    }
    cfg.slideshow_ok = 1;                               // a tape the server can't keep up with becomes a slideshow
    cfg.http2 = two_connections ? d_http2 : NULL;
    cfg.http3 = two_connections > 1 ? d_http3 : NULL;
    cfg.sleep_ms = sleep_ms_cb;
    cfg.index_cache_dir = d_idx[0] ? d_idx : NULL;
    cfg.run_later = wj_thread ? run_later_cb : NULL;
    cfg.write_cancel = &wj_cancel;
    TunerSink sink = { NULL, d_program, d_video_start, d_video_au, d_audio, d_message, d_stop, d_wait_room, d_stats, d_reset_video, d_notice, d_slideshow, d_video_wanted };
    if (tuner_run(spk, http, &cfg, s_chan, 0, &sink) && !src_quit) {
        set_message("Tuning failed. Press A to retry.");
        state = PLAYER_ERROR;
    }
done:
    spk_free(spk);
    engine_destroy(js);
    if (http) http_set_cancel(http, NULL);           // the client itself is reused by the next tune
    if (d_http2) http_set_cancel(d_http2, NULL);
    if (d_http3) http_set_cancel(d_http3, NULL);
}

// ---------------------------------------------------------------- audio (NDSP)

static ndspWaveBuf wbuf[NUM_WAVBUFS];
static s16* wdata[NUM_WAVBUFS];
static u32 wpts[NUM_WAVBUFS];
static u32 worder[NUM_WAVBUFS];
static bool wused[NUM_WAVBUFS];
static u32 order_ctr;
static u32 clock_ms;
static u32 played_end;

static void audio_config(void) {
    ndspChnReset(AUDIO_CH_ID);
    ndspChnSetInterp(AUDIO_CH_ID, NDSP_INTERP_LINEAR);
    ndspChnSetRate(AUDIO_CH_ID, (float)a_rate);
    ndspChnSetFormat(AUDIO_CH_ID, a_ch == 2 ? NDSP_FORMAT_STEREO_PCM16 : NDSP_FORMAT_MONO_PCM16);
    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = 1.0f;
    ndspChnSetMix(AUDIO_CH_ID, mix);
}

static void audio_reset(void) {
    ndspChnWaveBufClear(AUDIO_CH_ID);
    audio_config();
    for (int i = 0; i < NUM_WAVBUFS; i++) { memset(&wbuf[i], 0, sizeof(wbuf[i])); wused[i] = false; }
    order_ctr = 0;
    clock_ms = 0;
    played_end = 0;
}

static void audio_reclaim(void) {
    for (int i = 0; i < NUM_WAVBUFS; i++) {
        if (wused[i] && wbuf[i].status == NDSP_WBUF_DONE) {
            u32 end = wpts[i] + (u32)((u64)wbuf[i].nsamples * 1000 / a_rate);
            if (end > played_end) played_end = end;
            wused[i] = false;
        }
    }
}

static int audio_active(void) { int n = 0; for (int i = 0; i < NUM_WAVBUFS; i++) n += wused[i]; return n; }

static void audio_feed(void) {
    for (int i = 0; i < NUM_WAVBUFS; i++) {
        if (wused[i]) continue;
        LightLock_Lock(&qlock);
        Packet* p = q_pop(&aq);
        LightLock_Unlock(&qlock);
        if (!p) return;
        u32 frame_bytes = 2 * a_ch;
        u32 n = p->len > WAVBUF_BYTES ? WAVBUF_BYTES : p->len - (p->len % frame_bytes);
        memcpy(wdata[i], p->data, n);
        {   // Boost at playback (instant) with a limiter: quiet tapes get the full
            // boost, loud ones are held just below clipping instead of distorting.
            static float env = 2000.0f, g_cur = 1.0f, loud = 3000.0f;
            if (vol_reset) { vol_reset = false; loud = 1500.0f; env = 2000.0f; }   // new channel: re-measure
            s16* sm = wdata[i];
            int peak = 1;
            double sq = 0;
            for (u32 k = 0; k < n / 2; k++) { int a = sm[k] < 0 ? -sm[k] : sm[k]; if (a > peak) peak = a; sq += (double)sm[k] * sm[k]; }
            // Peak memory recovers in ~0.2 s (was several seconds): one loud pop on a
            // quiet VHS tape no longer holds the boost down for the next few seconds.
            env = peak > env ? (float)peak : env * 0.90f + peak * 0.10f;
            // Auto volume: track loudness over ~10 s and lift quiet tapes toward a
            // normal level (up to 4x) before the user's own boost. Silence is ignored.
            float rms = n ? (float)sqrt(sq / (n / 2)) : 0;
            if (rms > 12) loud = loud * 0.992f + rms * 0.008f;       // ~3 s; very quiet tapes count too
            float autog = auto_volume ? 4800.0f / (loud > 60 ? loud : 60) : 1.0f;
            if (autog < 1.0f) autog = 1.0f;
            if (autog > 8.0f) autog = 8.0f;
            float want = autog * vol_q8 / 256.0f, limit = 30000.0f / env;
            float g = want < limit ? want : limit;
            g_cur = g < g_cur ? g : g_cur + (g - g_cur) * 0.15f;         // fast attack, quicker release
            vol_dbg_rms = rms; vol_dbg_peak = peak; vol_dbg_auto = autog; vol_dbg_limit = limit; vol_dbg_gain = g_cur;
            if (g_cur < 0.999f || g_cur > 1.001f) {
                int gq = (int)(g_cur * 256);
                for (u32 k = 0; k < n / 2; k++) {
                    int v = (sm[k] * gq) >> 8;
                    if (v > 24000) v = 24000 + (v - 24000) / 4;          // soft knee above -2.7 dB
                    else if (v < -24000) v = -24000 + (v + 24000) / 4;
                    sm[k] = (s16)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
                }
            }
        }
        DSP_FlushDataCache(wdata[i], n);
        memset(&wbuf[i], 0, sizeof(wbuf[i]));
        wbuf[i].data_vaddr = wdata[i];
        wbuf[i].nsamples = n / frame_bytes;
        wpts[i] = p->pts < 0 ? 0 : (u32)p->pts;
        worder[i] = order_ctr++;
        wused[i] = true;
        free(p);
        ndspChnWaveBufAdd(AUDIO_CH_ID, &wbuf[i]);
    }
}

// Same as audio_clock() but doesn't update shared state (safe from the video thread).
static u32 audio_clock_peek(void) {
    int best = -1;
    u32 best_order = 0xFFFFFFFF;
    for (int i = 0; i < NUM_WAVBUFS; i++)
        if (wused[i] && wbuf[i].status != NDSP_WBUF_DONE && worder[i] < best_order) { best_order = worder[i]; best = i; }
    u32 c;
    if (best < 0) c = played_end;
    else if (wbuf[best].status == NDSP_WBUF_PLAYING) c = wpts[best] + (u32)((u64)ndspChnGetSamplePos(AUDIO_CH_ID) * 1000 / a_rate);
    else c = wpts[best];
    return c > clock_ms ? c : clock_ms;
}

static u32 audio_clock(void) {
    int best = -1;
    u32 best_order = 0xFFFFFFFF;
    for (int i = 0; i < NUM_WAVBUFS; i++)
        if (wused[i] && wbuf[i].status != NDSP_WBUF_DONE && worder[i] < best_order) { best_order = worder[i]; best = i; }
    u32 c;
    if (best < 0) c = played_end;
    else if (wbuf[best].status == NDSP_WBUF_PLAYING) c = wpts[best] + (u32)((u64)ndspChnGetSamplePos(AUDIO_CH_ID) * 1000 / a_rate);
    else c = wpts[best];
    if (c > clock_ms) clock_ms = c;
    return clock_ms;
}

// ---------------------------------------------------------------- video (MVD)
//
// Mirrors how ThirdTube / Video player for 3DS drive the New 3DS hardware
// decoder (both proven on hardware): initialise MVD once and keep it alive,
// decode at the stream's own size (rounded up to 16) with no hardware
// scaling, feed one whole access unit per call, send the first frame of a new
// stream twice and discard the first output. Scaling to the screen happens on
// the GPU when the frame is drawn.

static bool mvd_ok;
static u16 vw = OUT_W, vh = OUT_H;          // coded decode size (multiple of 16)
static u16 dec_w = OUT_W, dec_h = OUT_H;    // what the decoder outputs (smaller than vw/vh when shrinking)
static u16 slot_w = OUT_W, slot_h = OUT_H;  // layout of frames stored in slots (stride = slot_w)

// 1080p handling. The first HD frame goes into a full-size probe buffer so a
// decoder that ignores the shrink request can't overrun a normal slot.
enum { HD_OFF, HD_PROBE, HD_SCALE, HD_SLIDE, HD_NONE };
static bool sd_fast;                        // (half-size SD experiment: removed - always false)
static bool video_dead;                     // the decoder errored on this segment: no more feeding until the next one
static void hide_video(void);
// The decoder returned an error. Feeding it more after that crashed the system's
// decoder service (data abort in mvd) - so stop: keep the sound, drop this
// segment's picture, and start the next segment on a fresh decoder.
static bool hd_stills;                      // HD tape whose picture buffer won't fit the decoder: keyframes only, as stills
static int stills_fails;                    // keyframes the decoder refused in stills mode (this segment)
static bool hd_slides_ok = true;            // Settings > PICTURE > HD slideshow (off: such tapes play sound only)
static bool big_dec;                        // the decoder was given more than 15 MB for this HD tape
static bool big_fallback;                   // ...and refused it: switch to stills at the next unit
static bool big_refused;                    // (then don't try a bigger decoder again this session)
static u8 sl_sps_st[512];                   // the stills version of this tape's SPS, for that switch
static u32 sl_sps_st_n;
static void video_fault(Result r, const char* what) {
    if (big_dec && !hd_stills) {             // the bigger decoder didn't take this tape: back to stills
        log_printf("mvd: %s decode error %08lX with the bigger decoder - switching to stills", what, (unsigned long)r);
        big_dec = false; big_refused = true; big_fallback = true;
        return;
    }
    if (hd_stills && stills_fails < 4) {     // stills: every keyframe gets a fresh decoder, so try the next one
        stills_fails++;
        log_printf("mvd: %s decode error %08lX on a still - trying the next keyframe (%d of 4)", what, (unsigned long)r, stills_fails);
        mvd_restart = true;
        return;
    }
    log_printf("mvd: %s decode error %08lX - picture off for this segment, fresh decoder next time", what, (unsigned long)r);
    video_dead = true;
    mvd_restart = true;
    hide_video();
    set_message("The picture had a problem - sound continues.");
}
static int hd = HD_OFF;
static int mvd_mb = 15;                     // the decoder's work memory (MB), from mvd_init_once
static u16* probe;                          // the HD tape's full frame (probe_bytes), only while one plays
static int probe_tries;
static bool probe_full;                     // second probe stage: no shrink, full-size decode
static s32 cur_pts;                         // pts of the unit being decoded (may be negative: warm-up)
static u16 pic_w = OUT_W, pic_h = OUT_H;    // visible picture size
static u16 disp_w = OUT_W, disp_h = OUT_H;  // display shape (anamorphic tapes differ from pic)
static u8* mvd_in;
static MVDSTD_Config mvd_cfg;
// Three textures rotate: the video thread fills one while the GPU draws
// another, so drawing never waits on video work (ThirdTube does the same
// with two). Indices are guarded by tlock.
#define NTEX 3
static C3D_Tex texs[NTEX];
static Tex3DS_SubTexture subs[NTEX];
static LightLock tlock;
static int tex_front = -1, tex_ready = -1, tex_retired = -1;

// The video thread does all decoding and texture uploads; vlock guards the
// decoder/slot state it shares with tune/stop on the main thread.
static Thread v_thread;
static volatile int v_quit;
static LightLock vlock;
static void video_main(void* arg);
static u32 xtab[TEX_W], ytab[TEX_H];
static bool seg_first_au;                   // next VCL unit is the stream's first frame
static bool seg_discard_first;              // drop the first decoded output (stale frame)
static u32 frames_decoded, frames_shown, frames_late;
static u64 mvd_ticks; static u32 mvd_calls;           // time spent waiting on the decoder
static u64 vstat_t0; static u32 vs_dec0, vs_show0, vs_late0;
static float vs_dec_fps, vs_show_fps, vs_mvd_ms; static u32 vs_late;
static u32 vs_resorted, vs_resorted0;
static u64 last_show_ms; static u32 show_gap_sum, show_gap_n, show_gap_max, show_hiccups;
static u32 clock_jumps, clock_freezes; static u32 last_clock_seen; static u64 last_clock_wall;
static float vs_gap_avg; static u32 vs_gap_max, vs_hiccups, vs_jumps, vs_freezes, vs_loop_max, vs_slow_loops;
static u64 last_update_ms; static u32 loop_max, slow_loops;
static bool mvd_restart;                    // set on channel change: start the decoder fresh
static volatile bool seg_video_ready;       // the current segment has its first picture
static u16 mvd_vw, mvd_vh;                  // frame size the decoder was started for
static volatile bool seg_waiting_video;     // a video segment has started (sound waits for its picture)
static bool defer_mvd;                      // don't start the decoder at launch (HOME diagnostic)
static bool mvd_ever;                       // the decoder ran at some point this session

// Timed mode (direct): frame n of a segment is shown at seg_first + n * seg_frame_ms.
static bool timed;
static double seg_first, seg_frame_ms, seg_show, seg_until;
static u32 seg_frame_n;
typedef struct { u16* buf; double t; bool used; bool shown; bool pending; s32 poc; u32 gop, seq; } Slot;

// Display-order sorting. The hardware decoder returns frames in the order
// they're stored; with B-frames that isn't the order they're shown. Decoded
// frames wait in a small buffer and are released by picture order count.
#define REORDER_DEPTH 3
static H264Params hpar;
static H264PocState hpoc;
static u32 gop_id, arrive_seq, max_released_seq, frames_resorted;
static volatile bool reorder_on = false;   // superseded: the decoder already outputs display order (see decode_unit)
static bool drain_pending;                  // the decoder may hold more frames: ask before feeding new data

// Frame timing (as Video player for 3DS does): every frame fed in leaves its
// timestamp here; each frame that comes out (in display order) takes the
// earliest one. Extra outputs (repeats) find nothing and are dropped; missing
// outputs can't make the picture drift.
#define DTS_Q 32
static s32 dts_q[DTS_Q];
static int dts_n;
static u32 feed_count, out_delay = 0xFFFFFFFF;   // frames fed before the first came out (B-frame delay)
static u32 holdback_known;                        // last measured hold-back on this channel (used until re-measured)
static u32 frames_dropped_late, frames_dup;
static u32 frames_out_late, ring_full_n, field_stops;   // (choppy-tape clues for the 5 s stats line)
static u32 units_refed, dts_trimmed;         // (v1.2.2: frames handed back by the decoder and fed again; stale times dropped)
static u32 frames_thinned;                   // 50/60 fps tapes: frames skipped before decoding (nothing depends on them)
static s32 thin_last_pts = -100000;          // ...time of the last frame fed to the decoder
static double keep_last_t = -1e9;            // ...display time of the last frame kept for the screen

static void dts_push(s32 t) {
    if (dts_n == DTS_Q) { memmove(dts_q, dts_q + 1, (DTS_Q - 1) * sizeof(s32)); dts_n--; }   // outputs went missing
    int i = dts_n++;
    while (i > 0 && dts_q[i - 1] > t) { dts_q[i] = dts_q[i - 1]; i--; }
    dts_q[i] = t;
}
static bool dts_pop(s32* t) {
    if (!dts_n) return false;
    *t = dts_q[0];
    memmove(dts_q, dts_q + 1, (--dts_n) * sizeof(s32));
    return true;
}
static s32 cur_poc; static bool cur_poc_ok, cur_idr;
static Slot slots[NSLOTS];
static int shown_slot = -1;

static void build_swizzle_tables(void) {
    for (u32 x = 0; x < TEX_W; x++) xtab[x] = ((x >> 3) << 6) | (x & 1) | ((x & 2) << 1) | ((x & 4) << 2);
    for (u32 y = 0; y < TEX_H; y++) ytab[y] = (((y >> 3) * (TEX_W >> 3)) << 6) | ((y & 1) << 1) | ((y & 2) << 2) | ((y & 4) << 3);
}

static bool mvd_init_once(void) {
    if (mvd_ok) return true;
    for (int mb = 15; mb >= 5; mb--) {                 // same fallback ladder as ThirdTube
        Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, 1000000 * mb, NULL);
        if (R_SUCCEEDED(r)) { log_printf("mvd: init ok with %d MB work buffer", mb); mvd_ok = true; mvd_ever = true; mvd_mb = mb; big_dec = false; return true; }
        log_printf("mvd: init with %d MB failed (%08lX)", mb, (unsigned long)r);
    }
    return false;
}

static void set_video_size(u16 w, u16 h) {
    pic_w = w ? w : OUT_W;
    pic_h = h ? h : OUT_H;
    disp_w = pic_w; disp_h = pic_h;     // segment_start overrides for anamorphic tapes
    vw = (pic_w + 15) & ~15;
    vh = (pic_h + 15) & ~15;
    dec_w = slot_w = vw;
    dec_h = slot_h = vh;
}

// MVD calls as Video player for 3DS uses them. libctru keeps the bare
// "set config" / "render" steps internal in some versions, so they're issued
// here directly with the same commands (session handle from libctru).
extern Handle mvdstdHandle;
static Result mvd_setconfig(MVDSTD_Config* c) {
    u32* cmd = getThreadCommandBuffer();
    cmd[0] = IPC_MakeHeader(0x1E, 1, 4);
    cmd[1] = sizeof(MVDSTD_Config);
    cmd[2] = IPC_Desc_SharedHandles(1);
    cmd[3] = CUR_PROCESS_HANDLE;
    cmd[4] = IPC_Desc_Buffer(sizeof(MVDSTD_Config), IPC_BUFFER_R);
    cmd[5] = (u32)c;
    Result r = svcSendSyncRequest(mvdstdHandle);
    return R_FAILED(r) ? r : (Result)cmd[1];
}
static Result mvd_render(void) {
    Result r = MVD_STATUS_BUSY;
    for (int tries = 0; r == MVD_STATUS_BUSY && tries < 2000; tries++) {
        u32* cmd = getThreadCommandBuffer();
        cmd[0] = IPC_MakeHeader(0x9, 1, 2);
        cmd[1] = 0;
        cmd[2] = IPC_Desc_SharedHandles(1);
        cmd[3] = CUR_PROCESS_HANDLE;
        Result rr = svcSendSyncRequest(mvdstdHandle);
        r = R_FAILED(rr) ? rr : (Result)cmd[1];
    }
    return r;
}

// Marker bytes in the four corners of an output buffer: if any changes, the
// decoder wrote a frame there (frames can arrive during processing, or later).
static void marker_lines(u32 w, u32 h, u32* off) {
    u32 sz = w * h * 2;
    off[0] = 0; off[1] = w * 2 - 1; off[2] = sz - w * 2; off[3] = sz - 1;
}
static void put_marker(u8* b, u32 off) { b[off] = 0x11; GSPGPU_FlushDataCache(b + (off & ~31u), 32); }
static bool marker_changed(u8* b, u32 off) { GSPGPU_InvalidateDataCache(b + (off & ~31u), 32); return b[off] != 0x11; }

// Points the decoder at buffer b (output dec_w x dec_h) with corner markers.
static void mark_buf(u8* b) {
    u32 off[4];
    if (!b) return;                                   // never hand the decoder an empty address
    marker_lines(dec_w, dec_h, off);
    for (int i = 0; i < 4; i++) put_marker(b, off[i]);   // touch only the cache lines holding markers
    mvdstdGenerateDefaultConfig(&mvd_cfg, vw, vh, dec_w, dec_h, NULL, NULL, NULL);
    mvd_cfg.physaddr_outdata0 = osConvertVirtToPhys(b);
    mvd_setconfig(&mvd_cfg);
}
static bool buf_written(u8* b) {
    u32 off[4];
    marker_lines(dec_w, dec_h, off);
    bool changed = false;
    for (int i = 0; i < 4; i++) changed |= marker_changed(b, off[i]);
    return changed;
}
static void mark_slot(int slot) { mark_buf((u8*)slots[slot].buf); }
static bool slot_written(int slot) { return buf_written((u8*)slots[slot].buf); }

static void hide_video(void) {
    LightLock_Lock(&tlock);
    tex_front = tex_ready = -1;
    LightLock_Unlock(&tlock);
}

// Copies the decoded frame (vw x vh, linear BGR565) into a free texture
// (tiled layout) on the video thread, then publishes it for drawing.
static void upload(const u16* src) {
    LightLock_Lock(&tlock);
    int idx = -1;
    for (int i = 0; i < NTEX && idx < 0; i++)
        if (i != tex_front && i != tex_ready && i != tex_retired) idx = i;
    LightLock_Unlock(&tlock);
    if (idx < 0) return;                            // all busy this instant: skip (very rare)
    GSPGPU_InvalidateDataCache(src, (u32)slot_w * slot_h * 2);
    u16* dst = (u16*)texs[idx].data;
    // Frames bigger than the 1024x512 texture (e.g. 1024x576) are halved on
    // the way in; the top screen is only 400x240 anyway.
    // Halve on the way in when it can't fit, or when half still covers the
    // 400 px screen (854-wide and up): 4x less copying, no visible loss.
    u32 step = (pic_w > TEX_W || pic_h > TEX_H || pic_w >= 800) ? 2 : 1;
    u32 w = pic_w / step, h = pic_h / step;
    if (w > TEX_W) w = TEX_W;
    if (h > TEX_H) h = TEX_H;
    u32* dst32 = (u32*)dst;
    for (u32 y = 0; y < h; y++) {
        u32 yo = ytab[y];
        const u16* row = src + (y * step) * slot_w;
        if (step == 1) {
            // Even/odd x land next to each other in a tile: copy 2 pixels per write.
            const u32* row32 = (const u32*)row;
            for (u32 x = 0; x + 1 < w; x += 2) dst32[(yo + xtab[x]) >> 1] = row32[x >> 1];
        } else for (u32 x = 0; x < w; x++) dst[yo + xtab[x]] = row[x * 2];
    }
    u32 rows8 = (h + 7) / 8;                        // flush only the tile rows written
    GSPGPU_FlushDataCache(dst, rows8 * TEX_W * 8 * 2);
    LightLock_Lock(&tlock);
    subs[idx] = (Tex3DS_SubTexture){ (u16)w, (u16)h, 0.0f, 1.0f, w / (float)TEX_W, 1.0f - h / (float)TEX_H };
    tex_ready = idx;                                // newest wins; an unconsumed older one is simply dropped
    LightLock_Unlock(&tlock);
    frames_shown++;
}

static int free_slot(void) { for (int i = 0; i < NSLOTS; i++) if (!slots[i].used && slots[i].buf) return i; return -1; }   // (a slot moved aside for HD has no buffer)
static void clear_slots(void) {
    for (int i = 0; i < NSLOTS; i++) { slots[i].used = false; slots[i].pending = false; }
    shown_slot = -1;
}

// Gives a decoded frame its display time (next in display order).
static void assign_time(int slot) {
    s32 d;
    slots[slot].pending = false;
    // v1.2.2: every frame fed leaves a time here and every frame out takes the earliest. If a
    // frame goes in but never comes out, its time stays behind, and from then on every frame
    // takes a time a frame too early - "came out late" over and over (B-frame tapes, 1.2.1
    // logs: ~140 a 5 s). In step, the queue holds hold-back + 1 times; more than hold-back + 3
    // means some were left behind: drop the oldest down to hold-back + 1.
    if (out_delay != 0xFFFFFFFF && dts_n > (int)out_delay + 3) {
        int drop = dts_n - ((int)out_delay + 1);
        memmove(dts_q, dts_q + drop, (dts_n - drop) * sizeof(s32));
        dts_n -= drop;
        dts_trimmed += drop;
    }
    if (!dts_pop(&d)) { frames_dup++; slots[slot].used = false; return; }     // a repeat: no input left for it
    if (out_delay == 0xFFFFFFFF) { out_delay = feed_count ? feed_count - 1 : 0; holdback_known = out_delay; }
    // Output is display order and takes the earliest input time; B-frame
    // tapes (POC type 0) show each frame ~2 frames after its decode time.
    double t = d;     // output order is display order; the earliest input time is this frame's time
    seg_frame_n++;
    if (t + 1 < seg_show || t >= seg_until) { slots[slot].used = false; return; }   // pre-roll or past the end
    // 50/60 fps tapes on a 60 Hz screen came out as an uneven ~45 fps (stutter).
    // Every frame is still decoded (later ones depend on them); only every other
    // one is shown - a steady ~30 fps, and half the copying work.
    // (By time, not every other frame: with frames thinned or lost, "every other" gave
    // uneven gaps. Keep one at least 25 ms after the last kept: a steady ~30 fps.)
    if (seg_frame_ms > 0 && seg_frame_ms < 25.0 && !net_slideshow) {
        if (t >= keep_last_t && t < keep_last_t + 25.0) { slots[slot].used = false; return; }
        keep_last_t = t;
    }
    slots[slot].t = t;
    slots[slot].used = true;
    slots[slot].shown = false;
    if (t + VIDEO_EARLY_MS < (double)audio_clock_peek()) frames_out_late++;   // came out after its moment
}

// Releases the waiting frame that comes first in display order.
static void release_next(void) {
    int best = -1;
    for (int i = 0; i < NSLOTS; i++)
        if (slots[i].used && slots[i].pending &&
            (best < 0 || slots[i].gop < slots[best].gop ||
             (slots[i].gop == slots[best].gop && slots[i].poc < slots[best].poc))) best = i;
    if (best < 0) return;
    if (slots[best].seq < max_released_seq) frames_resorted++;   // shown before a frame that was stored ahead of it
    if (slots[best].seq > max_released_seq) max_released_seq = slots[best].seq;
    assign_time(best);
}

// A finished frame in display order: drop the stale first one after a
// restart, then time it (direct mode) or show it now (companion server).
static void deliver_frame(int slot) {
    frames_decoded++;
    if (seg_discard_first) seg_discard_first = false;   // decoder restarted per segment: nothing stale to drop
    if (!seg_video_ready) log_printf("mvd: first picture of this segment decoded (%ux%u)", vw, vh);
    seg_video_ready = true;
    if (!timed) { upload(slots[slot].buf); return; }
    assign_time(slot);
}

// True if no slice in the unit is used as a reference (safe to skip decoding).
static bool unit_is_disposable(const u8* d, u32 len) {
    bool any = false;
    for (u32 i = 0; i + 3 < len; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            u8 t = d[i + 3] & 0x1f, ref = (d[i + 3] >> 5) & 3;
            if (t == 1 || t == 5) { if (ref || t == 5) return false; any = true; }
            i += 2;
        }
    return any;
}

// Takes the SPS / PPS out of an access unit, in place, and returns the new length. CH 12's
// Bob Ross tapes repeat them in every keyframe, so the patched ones sent at the start of a
// segment (sps_patch.h) were replaced by the originals - 4 references, 5 frames of memory -
// before each picture, and the decoder refused it (D86170CC) even in stills mode.
static u32 strip_param_sets(u8* d, u32 len) {
    u32 st[64]; int n = 0;
    for (u32 i = 0; i + 3 < len; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { if (n == 64) return len; st[n++] = i; i += 2; }
    u32 w = n ? st[0] : len;
    for (int k = 0; k < n; k++) {
        u32 a = st[k], b = k + 1 < n ? st[k + 1] : len;
        u8 t = d[a + 3] & 0x1f;
        if (t == 7 || t == 8) continue;
        if (w != a) memmove(d + w, d + a, b - a);
        w += b - a;
    }
    return w;
}

static bool unit_has_vcl(const u8* d, u32 len) {
    for (u32 i = 0; i + 3 < len; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { u8 t = d[i + 3] & 0x1f; if (t == 1 || t == 5) return true; i += 2; }
    return false;
}

static bool unit_is_intra(const u8* d, u32 len) {
    for (u32 i = 0; i + 3 < len; i++)
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
            u8 t = d[i + 3] & 0x1f;
            if (t == 1 || t == 5) return h264_slice_is_intra(d + i + 3, len - (i + 3));
            i += 2;
        }
    return false;
}

// HD needs a picture buffer the size of the tape's full frame (1440x1088: 3060 KB,
// 1920x1088: 4080 KB), and ~4060 KB of linear memory is left once everything is set
// up. Build #141 always asked for the 1920x1088 size and, when that failed, freed one
// 720p frame slot: 5861 KB free, but in two separate pieces, so it still failed. Now:
//  1. the buffer is only as big as this tape's frame (1440-wide tapes fit as is);
//  2. if it still doesn't fit, all four frame slots (which sit together in memory)
//     go back to the heap, the picture buffer is taken first, and as many slots as
//     then fit are rebuilt (HD needs one or two). They're all rebuilt when it's freed.
static u32 probe_bytes;
static int slots_missing(void) { int n = 0; for (int i = 0; i < NSLOTS; i++) n += !slots[i].buf; return n; }
static void slots_refill(void) {
    if (!slots_missing()) return;
    for (int i = 0; i < NSLOTS; i++)
        if (!slots[i].buf && (slots[i].buf = linearAlloc(SLOT_BYTES))) { slots[i].used = false; slots[i].pending = false; }
    if (slots_missing()) log_printf("video: %d frame slot(s) couldn't be rebuilt (%lu KB free)", slots_missing(), (unsigned long)(linearSpaceFree() / 1024));
}
static void free_probe(void) { if (probe) { linearFree(probe); probe = NULL; probe_bytes = 0; } slots_refill(); }
static u16* probe_get(u32 bytes) {
    if (probe && probe_bytes >= bytes) return probe;
    if (probe) { linearFree(probe); probe = NULL; probe_bytes = 0; }
    slots_refill();
    probe = linearAlloc(bytes);
    if (!probe) {
        u32 before = linearSpaceFree() / 1024;
        for (int i = 0; i < NSLOTS; i++) if (slots[i].buf) { linearFree(slots[i].buf); slots[i].buf = NULL; slots[i].used = false; slots[i].pending = false; }
        probe = linearAlloc(bytes);
        int kept = 0;
        for (int i = 0; i < NSLOTS; i++) if ((slots[i].buf = linearAlloc(SLOT_BYTES))) kept++; else break;
        if (probe && kept < 1) { linearFree(probe); probe = NULL; }
        if (!probe) slots_refill();                       // (no HD: every slot back)
        log_printf("video: HD picture buffer (%lu KB) %s - frame slots moved aside, %d of %d kept (%lu KB free before, %lu after)",
                   (unsigned long)(bytes / 1024), probe ? "ready" : "still doesn't fit", probe ? kept : NSLOTS - slots_missing(), NSLOTS,
                   (unsigned long)before, (unsigned long)(linearSpaceFree() / 1024));
    } else log_printf("video: HD picture buffer ready (%lu KB, %lu KB left)", (unsigned long)(bytes / 1024), (unsigned long)(linearSpaceFree() / 1024));
    if (probe) probe_bytes = bytes;
    return probe;
}

// HD tapes with more reference frames than 15 MB of decoder memory holds (Bob Ross on
// CH 12: 5 x 3.1 MB frames). Give the decoder more for this tape: the picture buffer and
// the frame slots go back to the heap first so the bigger block has room, then come back
// (at least one slot). If anything doesn't fit, everything is put back as it was.
static bool try_big_decoder(int want) {
    u32 pbytes = probe_bytes, before = linearSpaceFree() / 1024;
    if (probe) { linearFree(probe); probe = NULL; probe_bytes = 0; }
    for (int i = 0; i < NSLOTS; i++) if (slots[i].buf) { linearFree(slots[i].buf); slots[i].buf = NULL; slots[i].used = false; slots[i].pending = false; }
    if (mvd_ok) { mvdstdExit(); mvd_ok = false; }
    int got = 0;
    for (int mb = want + 1; mb >= want && !got; mb--) {
        Result r = mvdstdInit(MVDMODE_VIDEOPROCESSING, MVD_INPUT_H264, MVD_OUTPUT_BGR565, 1000000 * mb, NULL);
        if (R_SUCCEEDED(r)) got = mb;
        else log_printf("mvd: a %d MB decoder was refused (%08lX)", mb, (unsigned long)r);
    }
    int kept = 0;
    if (got) {
        probe = pbytes ? linearAlloc(pbytes) : NULL;
        for (int i = 0; i < NSLOTS; i++) if ((slots[i].buf = linearAlloc(SLOT_BYTES))) kept++; else break;
        if (probe && kept >= 1) {
            probe_bytes = pbytes; mvd_ok = true; mvd_ever = true; mvd_mb = got; big_dec = true;
            log_printf("mvd: bigger decoder - %d MB work buffer for this HD tape (%d of %d frame slots, %lu KB free before, %lu after)",
                       got, kept, NSLOTS, (unsigned long)before, (unsigned long)(linearSpaceFree() / 1024));
            return true;
        }
        log_printf("mvd: a %d MB decoder fits, but then the picture buffer doesn't (%d frame slots) - putting things back", got, kept);
        if (probe) { linearFree(probe); probe = NULL; }
        for (int i = 0; i < NSLOTS; i++) if (slots[i].buf) { linearFree(slots[i].buf); slots[i].buf = NULL; }
        mvdstdExit();
    }
    big_refused = true;                                // (the 3DS's linear memory doesn't have the room: don't try again this session)
    mvd_init_once();                                   // (15 MB, as before)
    slots_refill();
    if (pbytes) probe_get(pbytes);
    return false;
}

// The decoder takes one picture per call. Handed more, it decodes the first and answers
// "not all of the input was processed" (MVD_STATUS_INCOMPLETEPROCESSING, with how much is
// left), which counts as success, so the rest was silently dropped. Interlaced tapes code
// each frame as two field pictures in one unit, so every second field never reached the
// decoder: about half the frames came out, all green (CH FINAL FRONTIER's Star Trek Saga
// tape: Main profile 720x480, bottom field first, one slice per field). Feed the rest until
// the decoder has taken it all. Units holding one picture (every progressive tape) take
// the single call they always did.
static u8* unit_keep; static u32 unit_keep_n;
static bool fields_logged;
static bool at_start_code(const u8* d, u32 i, u32 len) {
    return i + 3 <= len && !d[i] && !d[i + 1] && (d[i + 2] == 1 || (i + 4 <= len && !d[i + 2] && d[i + 3] == 1));
}
// Test 2: the decoder took both fields in one call without complaint (no "not all processed"),
// yet still made ~13 frames a second, green. So hand it one field per call: a unit with more
// than one picture slice is cut before each slice after the first (anything ahead of the
// first slice - SEI, delimiters - goes with it). The first few such units of each tape log
// what the decoder answered to each part, so the next log says what it makes of fields.
static int split_diag;
static Result mvd_process_split(u32 len, const u32* cut, int ncut, int* slot, bool* delivered, u32 start) {
    if (unit_keep_n < len) {
        u8* k = realloc(unit_keep, len);
        if (!k) return mvdstdProcessVideoFrame(mvd_in, len, 0, NULL);
        unit_keep = k; unit_keep_n = len;
    }
    memcpy(unit_keep, mvd_in, len);
    Result r = 0;
    char diag[480]; int dn = 0;
    diag[0] = 0;
    // Test 3 (test 2's log): the decoder answers a field with "frame ready" (0x17003) and the
    // amount it did NOT take yet - often all of it. It wants the finished picture collected
    // first, then the same data again. Test 2 moved on instead, so fields were lost (blocky,
    // a frame every few seconds). Now: collect the picture (render it into a free slot) and
    // hand the decoder the untaken part again, until it has taken the whole field.
    for (int k = 0; k <= ncut; k++) {
        u32 a = k ? cut[k - 1] : start, b = k < ncut ? cut[k] : len, pos = a;
        int stalls = 0;
        for (int tries = 0; tries < 8 && pos < b; tries++) {
            if (slot && slot_written(*slot)) {        // a finished frame is waiting in the slot: pass it on
                int s = -1;
                for (int i = 0; i < NSLOTS; i++) if (i != *slot && !slots[i].used && slots[i].buf) { s = i; break; }
                if (s < 0) { field_stops++; break; }   // (nowhere for the next one: stop here)
                deliver_frame(*slot); *delivered = true; *slot = s; mark_slot(s);
            }
            u32 n = b - pos;
            memmove(mvd_in, unit_keep + pos, n);
            GSPGPU_FlushDataCache(mvd_in, n);
            MVDSTD_ProcessNALUnitOut out;
            memset(&out, 0, sizeof(out));
            r = mvdstdProcessVideoFrame(mvd_in, n, 0, &out);
            u32 rem = out.remaining_size <= n ? out.remaining_size : 0;   // (once it said 4294967154: means none)
            bool ready = r == MVD_STATUS_FRAMEREADY;
            if (ready && slot && !slot_written(*slot)) mvd_render();      // collect the picture it has
            if (split_diag < 6 && dn < (int)sizeof(diag) - 48)
                dn += snprintf(diag + dn, sizeof(diag) - dn, " [%lu B: %05lX left %lu%s]", (unsigned long)n, (unsigned long)r & 0xFFFFF,
                               (unsigned long)rem, slot && slot_written(*slot) ? " frame" : "");
            if (R_FAILED(r) || !rem) break;
            if (rem == n && !(slot && slot_written(*slot))) {          // took nothing and gave nothing
                if (++stalls > 2) break;
                if (slot) mvd_render();
            }
            pos = b - rem;
        }
        if (R_FAILED(r)) break;
    }
    memcpy(mvd_in, unit_keep, len);
    GSPGPU_FlushDataCache(mvd_in, len);
    if (split_diag < 6) { split_diag++; if (ncut) log_printf("mvd: field unit fed in %d parts:%s", ncut + 1, diag); else log_printf("mvd: frame handed back, fed again from byte %lu:%s", (unsigned long)start, diag); }
    return r;
}
static Result mvd_process(u32 len, int* slot, bool* delivered) {
    // Where does each picture slice start? (more than one = fields, or a frame in several slices)
    u32 cut[15]; int ncut = 0, nvcl = 0;
    for (u32 i = 0; i + 4 < len; i++) {
        if (!at_start_code(mvd_in, i, len)) continue;
        u32 h = mvd_in[i + 2] == 1 ? i + 3 : i + 4;
        u8 t = mvd_in[h] & 0x1f;
        if (t == 1 || t == 5) {
            // a new picture starts where first_mb_in_slice is 0 (its first bit is 1: ue(v) == 0)
            bool new_pic = nvcl == 0 || (h + 1 < len && (mvd_in[h + 1] & 0x80));
            if (nvcl && new_pic && ncut < 15) cut[ncut++] = i;
            nvcl++;
        }
        i = h;
    }
    if (ncut) return mvd_process_split(len, cut, ncut, slot, delivered, 0);
    MVDSTD_ProcessNALUnitOut out;
    memset(&out, 0, sizeof(out));
    Result r = mvdstdProcessVideoFrame(mvd_in, len, 0, &out);
    // v1.2.2: the same answer the interlaced fix handles, on a one-picture unit: "frame ready"
    // with part (or all) of the unit not taken. The decoder wants its finished picture
    // collected first. Until now the untaken picture was dropped here (it never came out, and
    // its time was left in the queue). Collect the picture and feed the rest again.
    // (Not on tapes known to have no hold-back: they already play perfectly, so leave them be.)
    if (r == MVD_STATUS_FRAMEREADY && slot && out_delay != 0 && out.remaining_size > 0 && out.remaining_size <= len) {
        units_refed++;
        if (!slot_written(*slot)) mvd_render();
        return mvd_process_split(len, NULL, 0, slot, delivered, len - out.remaining_size);
    }
    if (r != MVD_STATUS_INCOMPLETEPROCESSING || out.remaining_size < 5 || out.remaining_size >= len) return r;
    if (unit_keep_n < len) {
        u8* k = realloc(unit_keep, len);
        if (!k) return r;
        unit_keep = k; unit_keep_n = len;
    }
    memcpy(unit_keep, mvd_in, len);                  // (the whole unit, put back afterwards for a second feed)
    u32 left = out.remaining_size;
    int calls = 1;
    while (left >= 5 && left < len && calls < 16) {
        u32 pos = len - left;
        if (!at_start_code(unit_keep, pos, len)) {    // keep the next part starting on its start code
            if (pos >= 3 && at_start_code(unit_keep, pos - 3, len)) pos -= 3;
            else if (pos >= 4 && at_start_code(unit_keep, pos - 4, len)) pos -= 4;
            else { while (pos + 3 < len && !at_start_code(unit_keep, pos, len)) pos++; if (pos + 3 >= len) break; }
        }
        if (slot && slot_written(*slot)) {           // a frame came out between pictures: pass it on
            int s = -1;                               // (only with another slot to take the next one)
            for (int i = 0; i < NSLOTS; i++) if (i != *slot && !slots[i].used && slots[i].buf) { s = i; break; }
            if (s >= 0) { deliver_frame(*slot); *delivered = true; *slot = s; mark_slot(s); }
        }
        u32 n = len - pos;
        memmove(mvd_in, unit_keep + pos, n);
        GSPGPU_FlushDataCache(mvd_in, n);
        memset(&out, 0, sizeof(out));
        r = mvdstdProcessVideoFrame(mvd_in, n, 0, &out);
        calls++;
        if (R_FAILED(r) || r != MVD_STATUS_INCOMPLETEPROCESSING || out.remaining_size >= n) break;
        left = out.remaining_size;
    }
    memcpy(mvd_in, unit_keep, len);
    GSPGPU_FlushDataCache(mvd_in, len);
    if (!fields_logged) {
        fields_logged = true;
        log_printf("mvd: this tape puts more than one picture in a unit (interlaced fields?) - fed in %d calls", calls);
    }
    return r;
}

// HD (above 720p): decode into the full-size probe buffer, then settle on
// shrink (decoder outputs half size), slideshow (keyframes, halved on the CPU)
// or audio only.
static bool decode_hd(u32 len, bool vcl) {
    int slot = free_slot();
    if (slot < 0) return false;
    if (!probe) { hd = HD_NONE; hide_video(); return true; }   // no probe buffer: sound only, never a null target
    u8* pb = (u8*)probe;
    bool shrinking = hd == HD_PROBE && !probe_full;
    u32 full_end = (u32)vw * vh * 2 - 1, beyond = (u32)dec_w * dec_h * 2 + 4096;
    if (shrinking) { put_marker(pb, full_end); put_marker(pb, beyond); }   // catch a full-size write
    GSPGPU_FlushDataCache(mvd_in, len);
    mark_buf(pb);
    u64 t0 = svcGetSystemTick();
    bool hd_mid = false;
    Result r = mvd_process(len, NULL, &hd_mid);
    if (R_FAILED(r)) { video_fault(r, "HD"); return true; }          // never feed an erroring decoder again
    if (vcl && seg_first_au) { seg_first_au = false; r = mvd_process(len, NULL, &hd_mid); if (R_FAILED(r)) { video_fault(r, "HD"); return true; } }
    if (!MVD_CHECKNALUPROC_SUCCESS(r)) log_printf("mvd: HD process returned %08lX", (unsigned long)r);
    bool got = buf_written(pb);
    if (!got && vcl) { mvd_render(); got = buf_written(pb); }
    mvd_ticks += svcGetSystemTick() - t0;
    mvd_calls++;
    if (!vcl) return true;

    if (hd == HD_PROBE) {
        bool full_write = shrinking && (marker_changed(pb, full_end) || marker_changed(pb, beyond));
        if (shrinking && got && !full_write) {
            // The decoder shrank it: from now on decode every frame at half size into slots.
            hd = HD_SCALE;
            slot_w = dec_w; slot_h = dec_h;
            pic_w /= 2; pic_h /= 2;
            GSPGPU_InvalidateDataCache(pb, (u32)dec_w * dec_h * 2);
            memcpy(slots[slot].buf, pb, (size_t)dec_w * dec_h * 2);
            GSPGPU_FlushDataCache(slots[slot].buf, (u32)dec_w * dec_h * 2);
            free_probe();
            log_printf("video: HD shrink works - decoding %ux%u as %ux%u", vw, vh, dec_w, dec_h);
            dts_push(cur_pts); feed_count = 1;
            deliver_frame(slot);
            return true;
        }
        if (sd_fast && (got || full_write)) {                   // SD tape that won't shrink: just play it normally
            sd_fast = false; hd = HD_OFF; free_probe();
            dec_w = slot_w = vw; dec_h = slot_h = vh;
            log_printf("video: half-size frames unavailable - playing at full size");
            return true;
        }
        if ((got || full_write) && !hd_slides_ok) {             // Settings: no slideshow - sound only
            hd = HD_NONE; free_probe(); hide_video();
            log_printf("video: HD shrink unavailable and the HD slideshow is off in Settings - sound only");
            set_message("HD tape - sound only (HD slideshow is off in Settings).");
            return true;
        }
        if (got || full_write) {
            // Full-size frames only: keyframe slideshow, halved on the CPU.
            hd = HD_SLIDE;
            dec_w = vw; dec_h = vh;
            slot_w = vw / 2; slot_h = vh / 2;
            pic_w /= 2; pic_h /= 2;
            log_printf("video: HD shrink %s - keyframe slideshow at %ux%u", full_write ? "ignored" : "unavailable", slot_w, slot_h);
            set_message("HD tape: a new picture every few seconds");
        } else {
            if (++probe_tries < 6) return true;              // the first picture may take a few units
            if (sd_fast) {                                    // no picture from the half-size request: back to normal
                sd_fast = false; hd = HD_OFF; free_probe();
                dec_w = slot_w = vw; dec_h = slot_h = vh;
                log_printf("video: half-size frames gave no picture - playing at full size");
                return true;
            }
            if (!probe_full) {
                probe_full = true; probe_tries = 0;
                dec_w = vw; dec_h = vh;
                log_printf("video: HD shrink gave no picture - trying full size");
                return true;
            }
            hd = HD_NONE;
            free_probe();
            hide_video();
            log_printf("video: decoder can't handle %ux%u - audio only", vw, vh);
            set_message("This HD tape is too big for the 3DS - audio only.");
            return true;
        }
    }
    if (hd == HD_SLIDE && got) {
        // Halve the full frame into a slot, shown from this keyframe's time until the next.
        u16* dst = slots[slot].buf;
        GSPGPU_InvalidateDataCache(pb, (u32)vw * vh * 2);
        for (u32 y = 0; y < slot_h; y++) {
            const u16* src = probe + (size_t)(y * 2) * vw;
            u16* d = dst + (size_t)y * slot_w;
            for (u32 x = 0; x < slot_w; x++) d[x] = src[x * 2];
        }
        GSPGPU_FlushDataCache(dst, (u32)slot_w * slot_h * 2);
        frames_decoded++;
        double t = cur_pts < seg_show ? seg_show : cur_pts;
        if (t >= seg_until) return true;
        slots[slot].t = t;
        slots[slot].used = true;
        slots[slot].shown = false;
        slots[slot].pending = false;
        seg_video_ready = true;                       // (a stall's restart needn't wait for a picture)
    }
    return true;
}

// Decodes one unit. 'U' packets are Annex-B access units (direct mode);
// 'V' packets are single raw NALs (companion server). Returns false if it
// couldn't be fed yet (all frame slots waiting for display).
static bool decode_unit(const Packet* p) {
    if (!mvd_ok || p->len < 5 || p->len + 3 > MVD_INBUF_SIZE) return true;
    u32 len;
    if (p->type == 'U') { memcpy(mvd_in, p->data, p->len); len = p->len; }
    else { mvd_in[0] = 0; mvd_in[1] = 0; mvd_in[2] = 1; memcpy(mvd_in + 3, p->data, p->len); len = p->len + 3; }
    bool vcl = unit_has_vcl(mvd_in, len);
    if (big_fallback) {                                                   // the bigger decoder refused: stills, as before
        big_fallback = false;
        if (hd == HD_SCALE) { pic_w *= 2; pic_h *= 2; }                  // (undo the half-size picture)
        if (mvd_ok) { mvdstdExit(); mvd_ok = false; }
        mvd_init_once();                                                  // (15 MB first, then the picture buffer)
        if (!hd_slides_ok || !sl_sps_st_n || !sl_pps_n || !probe_get((u32)vw * vh * 2 + 4096)) {
            hd = HD_NONE; free_probe(); hide_video(); video_dead = true;
            log_printf("video: no stills for this HD tape - sound only");
            set_message(hd_slides_ok ? "This HD tape is too big for the 3DS - sound only." : "HD tape - sound only (HD slideshow is off in Settings).");
            return true;
        }
        memcpy(sl_sps, sl_sps_st, sl_sps_st_n); sl_sps_n = sl_sps_st_n;
        static u8 pps_st[512];
        u32 m = pps_patch_stills(sl_pps, sl_pps_n, pps_st, sizeof(pps_st));
        if (m && m <= sizeof(sl_pps)) { memcpy(sl_pps, pps_st, m); sl_pps_n = m; }
        hd = HD_PROBE; probe_full = true; probe_tries = 0; dec_w = vw; dec_h = vh;
        hd_stills = true; stills_fails = 0; video_dead = false;
        log_printf("video: HD stills (keyframes only) at %ux%u", vw, vh);
        set_message("HD tape: a new picture every few seconds");
    }
    if (vcl && sl_sps_n && sl_pps_n) {                                    // keep the patched SPS / PPS in charge
        u32 m = strip_param_sets(mvd_in, len);
        static bool ps_logged = false;
        if (m != len && !ps_logged) { log_printf("video: this tape repeats its SPS / PPS in keyframes - using the patched ones"); ps_logged = true; }
        len = m;
    }
    cur_pts = p->pts;
    if (hd == HD_NONE) return true;                                       // audio only: drop video
    if (video_dead) return true;                                          // decoder errored: wait for the next segment
    if (hd == HD_SLIDE && vcl && !unit_is_intra(mvd_in, len)) return true; // slideshow: keyframes only
    // An SPS without a "bitstream restriction" makes the decoder hold back its whole picture
    // buffer (16 frames on CH 204's Oakley Tapes, 14 on CH 34's Nicktoons, vs 3-4 on most
    // tapes), and the frames still held at each keyframe never came out: ~14 of every 60
    // went missing (stutter). Tell it the stream's real buffer size instead (sps_patch.h).
    if (!vcl && len > 4 && (mvd_in[mvd_in[2] == 1 ? 3 : 4] & 0x1f) == 7) {
        static u8 sps_new[1600];
        SpsPatchInfo si;
        u32 n = sps_patch(mvd_in, len, sps_new, sizeof(sps_new), &si);
        // HD: the decoder keeps the stream's reference frames plus the one it's making in
        // its work memory. Bob Ross on CH 12 (1080p, 4 references: 5 x 3.1 MB) doesn't fit
        // in 15 MB and the decoder refused the first frame (D86170CC); Between the Lions
        // (3 references: 4 x 3.1 MB) fits. When it won't fit, show the keyframes as stills:
        // a keyframe needs no other frame, so the SPS can ask for a 1-frame buffer.
        bool stills_now = false;
        if (hd != HD_OFF && hd != HD_NONE && si.parsed) {
            u32 frames = si.num_ref;
            if (si.had_restriction && si.old_dpb > frames) frames = si.old_dpb;
            if (si.new_dpb > frames) frames = si.new_dpb;
            frames += 1;                                                  // + the picture being made
            u64 need = (u64)frames * vw * vh * 3 / 2, have = (u64)mvd_mb * 1000000;
            bool big = false;
            if (!hd_stills && need + 1000000 > have && !big_refused) {
                // More decoder memory first (full video); keep the stills SPS in case it refuses.
                int want = (int)((need + 2000000 + 999999) / 1000000);
                SpsPatchInfo s3;
                sl_sps_st_n = sps_patch_ex(mvd_in, len, sl_sps_st, sizeof(sl_sps_st), &s3, 1);
                if (want <= 22 && sl_sps_st_n) big = try_big_decoder(want);
                if (big) log_printf("video: this HD tape needs %u frames of decoder memory (%llu KB) - trying full video with the bigger decoder",
                                    (unsigned)frames, (unsigned long long)(need / 1024));
            }
            if (!big && !hd_stills && need + 1000000 > (u64)mvd_mb * 1000000 && !hd_slides_ok) {
                hd = HD_NONE; free_probe(); hide_video();
                log_printf("video: this HD tape would be stills and the HD slideshow is off in Settings - sound only");
                set_message("HD tape - sound only (HD slideshow is off in Settings).");
            } else if (!big && (hd_stills || need + 1000000 > (u64)mvd_mb * 1000000)) {
                SpsPatchInfo s2;
                u32 m = sps_patch_ex(mvd_in, len, sps_new, sizeof(sps_new), &s2, 1);
                if (m) {
                    if (!hd_stills) {
                        log_printf("video: this HD tape needs %u frames of decoder memory (%llu KB; the decoder has %d MB) - showing its keyframes as stills",
                                   (unsigned)frames, (unsigned long long)(need / 1024), mvd_mb);
                        set_message("HD tape: a new picture every few seconds");
                    }
                    if (!hd_stills) { probe_full = true; probe_tries = 0; dec_w = vw; dec_h = vh; }   // stills: straight to full size (the shrink never gave a picture on a lone keyframe)
                    hd_stills = true; stills_now = true; n = m;
                }
            }
        }
        if (n && n + 3 <= MVD_INBUF_SIZE) {
            memcpy(mvd_in, sps_new, n);
            if (!stills_now) log_printf("video: SPS %s - decoder buffer set to %u frames (%u references, reorder %u)",
                       !si.had_vui ? "had no VUI" : !si.had_restriction ? "had no buffer size" : "asked for a large buffer",
                       (unsigned)si.new_dpb, (unsigned)si.num_ref, (unsigned)si.new_reorder);
            len = n;
        }
    }
    if (hd_stills && !vcl && len > 4 && (mvd_in[mvd_in[2] == 1 ? 3 : 4] & 0x1f) == 8) {
        // Stills: a PPS with no weighted prediction and 1 default reference (sps_patch.h).
        static u8 pps_new[1600];
        u32 n = pps_patch_stills(mvd_in, len, pps_new, sizeof(pps_new));
        if (n && n + 3 <= MVD_INBUF_SIZE) { memcpy(mvd_in, pps_new, n); len = n; }
    }
    if (!vcl && len > 4) {                                                // keep the stream's SPS / PPS
        u32 h = mvd_in[2] == 1 ? 3 : 4;
        u8 t = mvd_in[h] & 0x1f;
        if (t == 7 && len <= sizeof(sl_sps)) { memcpy(sl_sps, mvd_in, len); sl_sps_n = len; }
        if (t == 8 && len <= sizeof(sl_pps)) { memcpy(sl_pps, mvd_in, len); sl_pps_n = len; }
    }
    if ((net_slideshow || hd_stills) && vcl) {
        // Slow-server slideshow: keyframes only, each on a fresh decoder and
        // treated like the start of a segment - the normal path reliably gets a
        // segment's first picture out, even on tapes whose decoder holds back
        // 16 frames (a keyframes-only stream otherwise never releases one).
        if (!unit_is_intra(mvd_in, len)) return true;
        if (!sl_sps_n || !sl_pps_n) return true;
        // Restart the decoder only when the last keyframe gave no picture (a decoder
        // holding frames back). Restarting for every keyframe meant dozens of
        // restarts a session, which the decoder service didn't take well.
        static u32 sl_mark = 0xFFFFFFFF;
        bool need = true;                            // fresh decoder each keyframe (what worked on CH 34); errors are guarded
        (void)sl_mark;
        sl_mark = frames_decoded;
        sl_started = true;
        if (need) {
            if (mvd_ok) { mvdstdExit(); mvd_ok = false; }
            if (!mvd_init_once()) return true;
            memcpy(mvd_in, sl_sps, sl_sps_n); GSPGPU_FlushDataCache(mvd_in, sl_sps_n);
            if (R_FAILED(mvdstdProcessVideoFrame(mvd_in, sl_sps_n, 0, NULL))) { video_fault(-1, "slideshow"); return true; }
            memcpy(mvd_in, sl_pps, sl_pps_n); GSPGPU_FlushDataCache(mvd_in, sl_pps_n);
            if (R_FAILED(mvdstdProcessVideoFrame(mvd_in, sl_pps_n, 0, NULL))) { video_fault(-1, "slideshow"); return true; }
        }
        memcpy(mvd_in, p->data, p->len); len = p->len;                    // (Annex-B 'U' unit, as above)
        if (p->type == 'U') len = strip_param_sets(mvd_in, len);         // (the patched SPS / PPS just went in)
        drain_pending = false;
        dts_n = 0; feed_count = 0; out_delay = 0xFFFFFFFF;
        memset(&hpar, 0, sizeof(hpar));
        memset(&hpoc, 0, sizeof(hpoc));
        gop_id = 0; arrive_seq = 0; max_released_seq = 0;
        seg_first_au = true;
        seg_discard_first = true;
    }
    if (hd == HD_PROBE || hd == HD_SLIDE) return decode_hd(len, vcl);
    // Running behind (50/60 fps tapes): skip frames nothing else depends on, so sync holds.
    if (timed && vcl && !seg_first_au && cur_pts - (s32)audio_clock_peek() < -120 && unit_is_disposable(mvd_in, len)) {
        frames_dropped_late++;
        return true;
    }
    // 50/60 fps tapes: the decoder makes only ~46 of 62.5 frames a second (CH 204 Oakley
    // Tapes) and the screen shows ~30, so the shown frames came out unevenly (jitter). Skip
    // frames nothing depends on until ~28 ms after the last one fed: the decoder keeps up
    // and the frames it makes are evenly spaced.
    // HD tapes shrunk by the decoder: it takes ~35 ms a frame, so it can't make 30 a second and
    // the frames it dropped late came out unevenly (choppy on CH 400's 1426x1074 cartoons).
    // Skip frames nothing depends on until ~45 ms after the last one: fewer, but even.
    bool hd_thin = hd == HD_SCALE && !hd_stills && !net_slideshow;
    if (timed && vcl && !seg_first_au && ((seg_frame_ms > 0 && seg_frame_ms < 25.0) || hd_thin) && !net_slideshow) {
        bool soon = cur_pts >= thin_last_pts && cur_pts - thin_last_pts < (hd_thin ? 45 : 28);
        if (soon && unit_is_disposable(mvd_in, len)) { frames_thinned++; return true; }
        thin_last_pts = cur_pts;
    }
    // Drain a frame the decoder is holding before feeding new data.
    if (drain_pending) {
        int ds = free_slot();
        if (ds < 0) return false;
        mark_slot(ds);
        mvd_render();
        if (slot_written(ds)) { deliver_frame(ds); return false; }   // got one: come back for more (unit not consumed)
        drain_pending = false;
    }
    // Track SPS/PPS and the picture order count of this unit's first slice.
    cur_poc_ok = false;
    for (u32 i = 0; i + 3 < len; i++) {
        if (mvd_in[i] || mvd_in[i + 1] || mvd_in[i + 2] != 1) continue;
        const u8* nal = mvd_in + i + 3;
        u32 nlen = len - (i + 3);
        u8 t = nal[0] & 0x1f;
        if (t == 7) h264_params_sps(&hpar, nal, nlen);
        else if (t == 8) h264_params_pps(&hpar, nal, nlen);
        else if ((t == 1 || t == 5) && !cur_poc_ok) {
            int idr = 0;
            cur_poc_ok = h264_slice_poc(&hpar, &hpoc, nal, nlen, &cur_poc, &idr) == 0;
            cur_idr = idr;
        }
        i += 2;
    }
    int slot = free_slot();
    if (slot < 0) {
        // Safety valve: if every buffer holds a frame that's long overdue but
        // wasn't retired, drop the oldest rather than freeze the picture.
        s32 now = (s32)audio_clock_peek();
        int oldest = -1;
        for (int i = 0; i < NSLOTS; i++)
            if (slots[i].used && !slots[i].pending && slots[i].t < now - 500 && (oldest < 0 || slots[i].t < slots[oldest].t)) oldest = i;
        if (oldest < 0) return false;
        slots[oldest].used = false;
        if (oldest == shown_slot) shown_slot = -1;
        slot = oldest;
    }

    GSPGPU_FlushDataCache(mvd_in, len);
    mark_slot(slot);
    if (vcl && timed) { dts_push(cur_pts); feed_count++; }
    u64 t0 = svcGetSystemTick();
    bool mid = false;                                // a frame came out between two pictures of this unit
    Result r = mvd_process(len, &slot, &mid);
    if (R_FAILED(r)) { video_fault(r, ""); return true; }            // never feed an erroring decoder again
    if (vcl && seg_first_au) {                       // known MVD quirk: first frame twice
        seg_first_au = false;
        r = mvd_process(len, &slot, &mid);
        if (R_FAILED(r)) { video_fault(r, ""); return true; }
    }
    if (!MVD_CHECKNALUPROC_SUCCESS(r)) log_printf("mvd: process returned %08lX", (unsigned long)r);
    if (mid) drain_pending = true;                   // (more may be waiting, as below)
    if (slot_written(slot)) {                        // frame came out while processing
        drain_pending = true;                        // there may be another one waiting
        deliver_frame(slot);
    } else if (vcl) {
        mvd_render();                                // ask for a frame explicitly
        if (slot_written(slot)) { drain_pending = true; deliver_frame(slot); }   // more may be waiting: drain next
    }
    mvd_ticks += svcGetSystemTick() - t0;
    mvd_calls++;
    return true;
}

static void segment_start(const Packet* p) {
    unsigned w = 0, h = 0, dw = 0, dh = 0;
    double fps = 29.97;
    if (sscanf((const char*)p->data, "%u\t%u\t%lf\t%lf\t%lf\t%lf\t%u\t%u", &w, &h, &fps, &seg_first, &seg_show, &seg_until, &dw, &dh) < 6) return;

    if (fps < 1) fps = 29.97;
    fields_logged = false; split_diag = 0;
    seg_frame_ms = 1000.0 / fps;
    seg_frame_n = 0;
        thin_last_pts = -100000; keep_last_t = -1e9;
    timed = true;
    clear_slots();
    set_video_size((u16)w, (u16)h);
    disp_w = dw ? (u16)dw : (u16)w;
    disp_h = dh ? (u16)dh : (u16)h;
    // The decoder keeps the previous stream's frames (seen as old pictures over
    // new audio), so restart it on a new channel or when the frame size changes.
    u16 old_vw = mvd_vw, old_vh = mvd_vh;
    mvd_vw = vw; mvd_vh = vh;
    // Fresh decoder only when it matters: new channel, new frame size, after a
    // dropped connection, or after HOME. Restarting at every program made video
    // start late and then race to catch up.
    if (mvd_ok && (mvd_restart || vw != old_vw || vh != old_vh)) { mvdstdExit(); mvd_ok = false; }
    if (!mvd_ok) mvd_init_once();
    mvd_restart = false;
    seg_video_ready = false;
    hide_video();
    seg_waiting_video = true;                        // hold the sound until this segment's first picture
    hd = HD_OFF; probe_tries = 0; probe_full = false; hd_stills = false; stills_fails = 0;
    if (vw > MAX_VW || vh > MAX_VH) {
        if (vw <= HD_W && vh <= HD_H) {
            if (probe_get((u32)vw * vh * 2 + 4096)) {        // (this tape's frame size, plus a margin)
                hd = HD_PROBE;
                dec_w = vw / 2; dec_h = vh / 2;                  // ask the decoder to shrink by half
                log_printf("video: HD tape - asking the decoder to shrink %ux%u to %ux%u", vw, vh, dec_w, dec_h);
            } else { hd = HD_NONE; log_printf("video: no memory for HD - audio only"); }
        } else { hd = HD_NONE; log_printf("video: %ux%u is beyond 1080p - audio only", vw, vh); }
    } else if (0 && fps > 40 && vw > 400) {        // (half-size SD frames: removed - split-screen glitch on CH 204)
        // 50/60 fps SD: the decoder can't keep up at full size (~46 of 62.5 frames a
        // second came out on CH 204), and the screen only shows half of it anyway.
        // Ask the decoder for half-size frames: a quarter of the copying. Probed like
        // the HD shrink; if it doesn't shrink, carry on at full size as before.
        if (probe_get(HD_W * HD_H * 2)) {
            hd = HD_PROBE; sd_fast = true;
            dec_w = vw / 2; dec_h = vh / 2;
            log_printf("video: %.0f fps tape - asking the decoder for half-size frames (%ux%u)", fps, dec_w, dec_h);
        }
    } else free_probe();
    if (hd != HD_PROBE) sd_fast = false;
    video_dead = false;
    if (!want_slideshow) net_sound_only = false;     // a new tape (not the slideshow switch) is judged on its own
    net_slideshow = false;
    if (want_slideshow && hd != HD_OFF) {          // HD tape on a slow server: sound only, said plainly
        want_slideshow = false;
        hd = HD_NONE; free_probe(); hide_video();
        net_sound_only = true;                       // and tell the tuner: no more video downloads for this tape
        set_message("HD tape on a weak signal - sound only for now.");
        log_printf("video: slow server and an HD tape - sound only");
    }
    if (want_slideshow && hd == HD_OFF) {
        // Slow server: the tuner now sends keyframes only (plus all the sound).
        // Show each one as it comes, at half size like the HD slideshow.
        want_slideshow = false;
        net_slideshow = true;                          // normal display path, keyframes only (see decode_unit)
        sl_started = false;
        slide_since = osGetTime(); slide_frames0 = frames_decoded;
        log_printf("video: slideshow (slow server) - keyframes only, each on a fresh decoder");
    }
    drain_pending = false;
    dts_n = 0; feed_count = 0; out_delay = 0xFFFFFFFF;
    memset(&hpar, 0, sizeof(hpar));
    memset(&hpoc, 0, sizeof(hpoc));
    gop_id = 0; arrive_seq = 0; max_released_seq = 0;
    seg_first_au = true;
    seg_discard_first = true;
    log_printf("video: new segment %ux%u (decode %ux%u) %.2f fps", w, h, vw, vh, fps);
}

// Shows the newest decoded frame whose time has come; frees older ones.
static void present(u32 now) {
    int best = -1;
    for (int i = 0; i < NSLOTS; i++)
        if (slots[i].used && !slots[i].pending && slots[i].t <= now && (best < 0 || slots[i].t > slots[best].t)) best = i;

    if (best < 0) return;
    for (int i = 0; i < NSLOTS; i++)
        if (slots[i].used && !slots[i].pending && i != best && slots[i].t <= slots[best].t) {
            if (!slots[i].shown) frames_late++;          // skipped: its moment passed before it was displayed
            slots[i].used = false;
        }
    if (best != shown_slot) {
        // Display pacing: how evenly do new frames reach the screen?
        u64 t = osGetTime();
        // (A gap over 3 s is a tune, a pause or the console sleeping, not a stutter:
        // it made logs read "frame gap avg 531134.7 max 11153404 ms". Start over.)
        if (last_show_ms && t - last_show_ms < 3000) {
            u32 gap = (u32)(t - last_show_ms);
            show_gap_sum += gap; show_gap_n++;
            if (gap > show_gap_max) show_gap_max = gap;
            if (gap > seg_frame_ms * 1.6) show_hiccups++;
        }
        last_show_ms = t;
        upload(slots[best].buf);
        slots[best].shown = true;
        shown_slot = best;
    }
}

// ---------------------------------------------------------------- events

static void unescape(char* s) {
    char* w = s;
    for (char* r = s; *r; r++) {
        if (r[0] == '\\' && r[1] == 'n') { *w++ = '\n'; r++; }
        else *w++ = *r;
    }
    *w = 0;
}

static u32 parse_color(const char* hex) {
    unsigned v = 0x1C0A57;
    if (hex && hex[0] == '#') sscanf(hex + 1, "%6x", &v);
    return C2D_Color32((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF, 0xFF);
}

static int split_tabs(char* s, char** f, int max) {
    int n = 0;
    f[n++] = s;
    for (char* c = s; *c && n < max; c++) if (*c == '\t') { *c = 0; f[n++] = c + 1; }
    return n;
}

static void apply_event(Packet* p) {
    char* s = (char*)p->data;
    if (p->type == 'P') {
        char* f[13] = { 0 };
        int nf = split_tabs(s, f, 13);
        if (nf < 7) return;
        unescape(f[0]); unescape(f[5]);
        snprintf(program.title, sizeof(program.title), "%s", f[0]);
        snprintf(program.year, sizeof(program.year), "%s", f[1]);
        snprintf(program.type, sizeof(program.type), "%s", f[2]);
        program.dur_ms = strtoul(f[3], NULL, 10);
        snprintf(program.dial, sizeof(program.dial), "%s", f[4]);
        snprintf(program.channel, sizeof(program.channel), "%s", f[5]);
        program.color = parse_color(f[6]);
        snprintf(program.archive_id, sizeof(program.archive_id), "%s", nf > 7 ? f[7] : "");
        program.seek_start = nf > 8 ? atof(f[8]) : 0;
        snprintf(program.video_key, sizeof(program.video_key), "%s", nf > 9 ? f[9] : "");
        program.sched_ms = nf > 10 ? atof(f[10]) : 0;
        snprintf(program.tape_url, sizeof(program.tape_url), "%s", nf > 11 ? f[11] : "");
        program.into_ms = nf > 12 ? strtoul(f[12], NULL, 10) : 0;
        program.start_pts = p->pts < 0 ? 0 : (u32)p->pts;
        have_program = true;
        cards.active = false;
        if (timed && strcmp(program.type, "video") && strcmp(program.type, "ad")) hide_video();   // no picture in breaks
    } else if (p->type == 'C') {
        memset(&cards, 0, sizeof(cards));
        cards.active = true;
        cards.start_pts = p->pts < 0 ? 0 : (u32)p->pts;
        char* save = NULL;
        char* line = strtok_r(s, "\n", &save);
        if (line) cards.offset_ms = strtoul(line, NULL, 10);
        while ((line = strtok_r(NULL, "\n", &save)) && cards.count < MAX_CARDS) {
            char* f[3] = { 0 };
            if (split_tabs(line, f, 3) < 3) continue;
            Card* c = &cards.cards[cards.count++];
            c->start_ms = strtoul(f[0], NULL, 10);
            c->end_ms = strtoul(f[1], NULL, 10);
            snprintf(c->text, sizeof(c->text), "%s", f[2]);
            unescape(c->text);
        }
    } else if (p->type == 'E') {
        set_message(s);
    }
}

// ---------------------------------------------------------------- public API

bool player_init(void) {
    LightLock_Init(&qlock);
    build_swizzle_tables();
    for (int i = 0; i < NUM_WAVBUFS; i++) if (!(wdata[i] = linearAlloc(WAVBUF_BYTES))) return false;
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    audio_reset();
    mvd_in = linearAlloc(MVD_INBUF_SIZE);
    for (int i = 0; i < NSLOTS; i++) if (!(slots[i].buf = linearAlloc(SLOT_BYTES))) return false;
    if (!mvd_in) return false;
    LightLock_Init(&tlock);
    LightLock_Init(&vlock);
    for (int i = 0; i < NTEX; i++) {
        if (!C3D_TexInit(&texs[i], TEX_W, TEX_H, GPU_RGB565)) return false;
        C3D_TexSetFilter(&texs[i], GPU_LINEAR, GPU_LINEAR);
        memset(texs[i].data, 0, texs[i].size);
        C3D_TexFlush(&texs[i]);
        subs[i] = (Tex3DS_SubTexture){ OUT_W, OUT_H, 0.0f, 1.0f, OUT_W / (float)TEX_W, 1.0f - OUT_H / (float)TEX_H };
    }
    log_printf("player: linear memory free %lu KB", (unsigned long)(linearSpaceFree() / 1024));

    bool is_new = false;
    APT_CheckNew3DS(&is_new);
    if (!(is_new && (defer_mvd || mvd_init_once()))) return false;   // diagnostic launch: decoder starts only when video plays
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    v_quit = 0;
    // Video decode + upload gets its own core, away from the UI (Video player for
    // 3DS does the same): New 3DS core 2 first, else core 1, else ours.
    // Core 1 is left to the system: its video-decoder and audio (DSP) services run
    // there, and our busy download thread on core 1 slowed both (decoder calls 2-3x
    // slower, waiting music cutting out).
    v_thread = threadCreate(video_main, NULL, 32 * 1024, prio > 0x1A ? prio - 2 : prio, 2, false);
    if (!v_thread) v_thread = threadCreate(video_main, NULL, 32 * 1024, prio > 0x1A ? prio - 2 : prio, -2, false);
    return v_thread != NULL;
}

// Background writer: index cache files (and screenshots) are written here, never on
// the tuner's way to a picture. Writes made below the screen thread crawled at
// 33-42 KB/s whenever a channel was playing (fast, 2+ MB/s, while tuning), so it
// now runs just above the screen thread like the log thread: it spends nearly all
// its time waiting on the card, so it only takes the CPU in short bursts.
#define WJOBS 8
static struct { void (*fn)(void*); void* arg; } wjobs[WJOBS];
static int wj_head, wj_n;
static LightLock wj_lock;
static Thread wj_thread;
static volatile bool wj_quit;
static void writer_main(void* a) {
    (void)a;
    for (;;) {
        void (*fn)(void*) = NULL; void* arg = NULL;
        LightLock_Lock(&wj_lock);
        if (wj_n) { fn = wjobs[wj_head].fn; arg = wjobs[wj_head].arg; wj_head = (wj_head + 1) % WJOBS; wj_n--; }
        LightLock_Unlock(&wj_lock);
        if (fn) { fn(arg); continue; }
        if (wj_quit) break;
        svcSleepThread(100 * 1000000LL);
    }
}
int player_run_later(void (*fn)(void*), void* arg) { return wj_thread ? run_later_cb(fn, arg) : 0; }
static int run_later_cb(void (*fn)(void*), void* arg) {
    LightLock_Lock(&wj_lock);
    int ok = !wj_quit && wj_n < WJOBS;
    if (ok) { int i = (wj_head + wj_n) % WJOBS; wjobs[i].fn = fn; wjobs[i].arg = arg; wj_n++; }
    LightLock_Unlock(&wj_lock);
    return ok;
}
static void writer_start(void) {
    if (wj_thread) return;
    LightLock_Init(&wj_lock);
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    wj_thread = threadCreate(writer_main, NULL, 32 * 1024, prio - 1, -2, false);
    log_printf("cache writer: %s", wj_thread ? "started" : "couldn't start - writing on the tuner thread");
}

void player_set_direct(const char* engine_js, const char* glue_js, const char* ca_path, const char* cache_dir) {
    free(d_engine_js); free(d_glue_js);
    d_engine_js = strdup(engine_js ? engine_js : "");
    d_glue_js = strdup(glue_js ? glue_js : "");
    snprintf(d_ca, sizeof(d_ca), "%s", ca_path ? ca_path : "");
    snprintf(d_cache, sizeof(d_cache), "%s", cache_dir ? cache_dir : "");
    d_idx[0] = 0;
    if (d_cache[0]) {                                // tape indexes kept on the card (core/idxcache.h)
        snprintf(d_idx, sizeof(d_idx), "%s/idx", d_cache);
        mkdir(d_idx, 0777);
        writer_start();
    }
}

static void stop_cleanup(void);
void player_stop(void) {
    src_retiring = false;                           // (a channel waiting to start: cancelled)
    pending_chan[0] = 0;
    if (src_thread) {
        src_quit = true;
        threadJoin(src_thread, U64_MAX);
        threadFree(src_thread);
        src_thread = NULL;
    }
    stop_cleanup();
}
static void stop_cleanup(void) {
    state = PLAYER_IDLE;                            // video thread goes idle after its current pass
    LightLock_Lock(&vlock);
    LightLock_Lock(&qlock);
    q_clear(&vq); q_clear(&aq); q_clear(&eq);
    LightLock_Unlock(&qlock);
    audio_reset();
    clear_slots();
    timed = false;
    hd = HD_OFF; hd_stills = false;
    free_probe();
    LightLock_Unlock(&vlock);
    hide_video();
    cards.active = false;
    have_program = false;
    state = PLAYER_IDLE;
}

static void start_thread(ThreadFunc fn, size_t stack, bool prefer_core2) {
    src_quit = false;
    state = PLAYER_CONNECTING;
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    (void)prefer_core2;
    // Core 2, below the video thread: it's idle while a channel tunes, so the
    // scheduler and downloads get it to themselves (on core 0 they waited behind
    // the UI and tunes got ~2 s slower). Core 0 if core 2 isn't available.
    src_thread = threadCreate(fn, NULL, stack, prio + 1, 2, false);
    if (!src_thread) src_thread = threadCreate(fn, NULL, stack, prio + 1, -2, false);
    if (!src_thread) { set_message("Couldn't start the stream thread."); state = PLAYER_ERROR; }
}

void player_tune(const char* host, int port, const char* channel_id) {
    player_stop();
    snprintf(s_host, sizeof(s_host), "%s", host);
    s_port = port;
    snprintf(s_chan, sizeof(s_chan), "%s", channel_id);
    memset(&program, 0, sizeof(program));
    set_message("Tuning...");
    a_rate = 22050; a_ch = 1;
    audio_reset();
    LightLock_Lock(&vlock);
    set_video_size(OUT_W, OUT_H);
    seg_first_au = true;
    seg_discard_first = true;
    LightLock_Unlock(&vlock);
    start_thread(server_main, 32 * 1024, false);
}

static void start_direct(const char* channel_id);
void player_tune_direct(const char* channel_id) {
    char ch[64];
    snprintf(ch, sizeof(ch), "%s", channel_id);
    if (src_thread && threadJoin(src_thread, 0) != 0) {   // still running: tell it to stop, don't wait for it
        snprintf(pending_chan, sizeof(pending_chan), "%s", ch);
        if (!src_retiring) { src_retiring = true; retire_t0 = osGetTime(); }
        src_quit = true;
        stop_cleanup();                              // its sound and pictures go now (its later output is dropped)
        set_message("Tuning...");
        state = PLAYER_CONNECTING;
        return;                                      // player_update starts pending_chan once it has finished
    }
    player_stop();
    start_direct(ch);
}
static void start_direct(const char* channel_id) {
    snprintf(s_chan, sizeof(s_chan), "%s", channel_id);
    memset(&program, 0, sizeof(program));
    set_message("Tuning...");
    a_rate = AUDIO_OUT_RATE; a_ch = AUDIO_OUT_CH;
    audio_reset();
    paused = false;
    vol_reset = true;
    slow_tape = false; last_stall_at = 0;          // judge each channel fresh
    seg_waiting_video = false; seg_video_ready = false;   // set again when a video segment starts
    notice_until = 0; net_slideshow = false; want_slideshow = false;   // nothing carries over to the new channel
    net_sound_only = false;
    holdback_known = 0;
    ndspChnSetPaused(AUDIO_CH_ID, false);
    LightLock_Lock(&vlock);
    mvd_restart = true;
    LightLock_Unlock(&vlock);
    had_stall = false;
    st_kbs = 0; st_w = st_h = 0; st_video_ok = 1;
    // QuickJS + curl + audio decoders need a roomy stack.
    start_thread(direct_main, 1024 * 1024, true);
}

void player_update(void) {
    if (src_retiring && src_thread && threadJoin(src_thread, 0) == 0) {   // the old channel's thread has finished
        threadFree(src_thread);
        src_thread = NULL;
        src_retiring = false;
        u64 waited = osGetTime() - retire_t0;
        if (waited > 300) log_printf("player: previous channel took %llu ms to stop (the screen didn't wait)", (unsigned long long)waited);
        stop_cleanup();
        char ch[64];
        snprintf(ch, sizeof(ch), "%s", pending_chan);
        pending_chan[0] = 0;
        if (ch[0]) start_direct(ch);
    }
    // Slideshow watchdog: no picture 9 s after it started -> sound only (the tuner
    // stops downloading video), so it's never the tuning image with sound.
    if (net_slideshow && !net_sound_only && slide_since && osGetTime() - slide_since > 9000 && frames_decoded == slide_frames0) {
        net_sound_only = true;
        log_printf("video: slideshow gave no picture in 9 s - sound only");
    }
    if (state == PLAYER_IDLE || state == PLAYER_ERROR) return;
    audio_reclaim();
    if (state == PLAYER_BUFFERING) {
        u32 q = queued_audio_ms();
        // Adaptive: a tape that keeps stalling (server slower than its bitrate)
        // gets a deeper refill - fewer, longer pauses instead of constant hiccups.
        u32 target = had_stall ? (slow_tape ? SLOW_REBUFFER_MS : REBUFFER_MS) : START_BUFFER_MS;
        if (!buffering_since) buffering_since = osGetTime();
        bool waited_long = osGetTime() - buffering_since > (slow_tape ? 3 * MAX_WAIT_MS : MAX_WAIT_MS) && q >= START_BUFFER_MS;
        bool picture_ready = !seg_waiting_video || seg_video_ready || hd == HD_NONE ||
                             osGetTime() - buffering_since > 4000;     // never wait forever on a picture
        if ((q >= target || waited_long) && picture_ready) {
            state = PLAYER_PLAYING;
            set_message("");
            log_printf("player: playing (%u ms buffered after %llu ms)", q, (unsigned long long)(osGetTime() - buffering_since));
            u32 took = (u32)(osGetTime() - buffering_since);
            // Remember how long tunes take here (for the live head start). Not one that sat
            // waiting for Wi-Fi or retrying (39 s, even 260 s, were seen): one of those pushed
            // the head start from 8.5 s to 20 s for every tune after it.
            if (!had_stall && took <= 30000) {
                if (tune_was_cached) tune_ms_hist_c[tune_ms_n_c++ % 5] = took;   // remembered: its own average
                else tune_ms_hist[tune_ms_n++ % 5] = took;
            }
            buffering_since = 0;
        }
    }
    if (state == PLAYER_PLAYING) {
        audio_feed();
        if (audio_active() == 0 && queued_audio_ms() == 0) {
            state = PLAYER_BUFFERING;
            had_stall = true;
            buffering_since = osGetTime();
            u64 tnow = osGetTime();
            if (last_stall_at && tnow - last_stall_at < 120000 && !slow_tape) {
                slow_tape = true;                         // second stall within 2 minutes
                log_printf("player: this tape is slower than the Wi-Fi can carry - buffering deeper");
            }
            last_stall_at = tnow;
            set_message(slow_tape ? "Slow tape - buffering a little longer..." : "Buffering...");
            log_printf("player: stalled - Wi-Fi slower than the tape (%.0f KB/s)", st_kbs);
        }
    }
    u32 now = audio_clock();
    {   // Is the audio clock (which video follows) smooth? And is the main loop on time?
        u64 w = osGetTime();
        if (last_update_ms && w >= last_update_ms) {      // (the clock can step back: that's no slow loop)
            u32 dt = (u32)(w - last_update_ms);
            if (dt > loop_max) loop_max = dt;
            if (dt > 25) slow_loops++;
        }
        last_update_ms = w;
        if (state == PLAYER_PLAYING && last_clock_wall) {
            s32 dclk = (s32)(now - last_clock_seen), dwall = (s32)(w - last_clock_wall);
            if (dclk - dwall > 40) clock_jumps++;          // clock leapt ahead
            if (dclk == 0 && dwall > 40) clock_freezes++;  // clock stood still
        }
        last_clock_seen = now; last_clock_wall = w;
    }

    for (;;) {                                   // events due now (first program applies immediately)
        LightLock_Lock(&qlock);
        Packet* p = eq.head;
        bool due = p && (p->type == 'E' || p->pts <= (s32)now || !have_program);
        if (due) q_pop(&eq);
        LightLock_Unlock(&qlock);
        if (!due) break;
        apply_event(p);
        free(p);
    }

    u64 nowt = osGetTime();                        // decoder stats every 5 s (log + NOW tab)
    if (!vstat_t0) vstat_t0 = nowt;
    if (nowt - vstat_t0 >= 5000) {
        float secs = (nowt - vstat_t0) / 1000.0f;
        vs_dec_fps = (frames_decoded - vs_dec0) / secs;
        vs_show_fps = (frames_shown - vs_show0) / secs;
        vs_late = frames_late - vs_late0;
        vs_mvd_ms = mvd_calls ? (float)(mvd_ticks / (double)mvd_calls / (SYSCLOCK_ARM11 / 1000.0)) : 0;
        vs_gap_avg = show_gap_n ? (float)show_gap_sum / show_gap_n : 0;
        vs_gap_max = show_gap_max; vs_hiccups = show_hiccups;
        vs_jumps = clock_jumps; vs_freezes = clock_freezes;
        vs_loop_max = loop_max; vs_slow_loops = slow_loops;
        if (state == PLAYER_PLAYING && timed) {
            static const char* hd_names[] = { "direct", "HD probe", "HD shrink", "HD slideshow", "audio only" };
            log_printf("video: decoded %.1f/s (%.1f/s fed), shown %.1f/s, %u skipped, decoder %.1f ms, %ux%u -> %ux%u (%s), %u repeats dropped, %u late + %u thinned frames not decoded, hold-back %u | %u came out late, ring full %u, field stops %u, refed %u, times dropped %u (queue %d)",
                       vs_dec_fps, mvd_calls / secs, vs_show_fps, (unsigned)vs_late, vs_mvd_ms, vw, vh, dec_w, dec_h, hd_names[hd],
                       (unsigned)frames_dup, (unsigned)frames_dropped_late, (unsigned)frames_thinned, out_delay == 0xFFFFFFFF ? 0u : (unsigned)out_delay,
                       (unsigned)frames_out_late, (unsigned)ring_full_n, (unsigned)field_stops, (unsigned)units_refed, (unsigned)dts_trimmed, dts_n);
            frames_dup = 0; frames_dropped_late = 0; frames_thinned = 0;
            frames_out_late = 0; ring_full_n = 0; field_stops = 0; units_refed = 0; dts_trimmed = 0;
            log_printf("audio: level rms %.0f peak %d - auto x%.1f, limiter allows x%.1f, applied x%.1f (volume x%.1f)",
                       vol_dbg_rms, vol_dbg_peak, vol_dbg_auto, vol_dbg_limit, vol_dbg_gain, vol_q8 / 256.0f);
            vs_resorted = frames_resorted - vs_resorted0;
            vs_resorted0 = frames_resorted;
            log_printf("pace: frame gap avg %.1f max %u ms (expect %.1f), %u hiccups | clock %u jumps %u freezes | loop max %u ms, %u slow",
                       vs_gap_avg, (unsigned)vs_gap_max, seg_frame_ms, (unsigned)vs_hiccups, (unsigned)vs_jumps, (unsigned)vs_freezes,
                       (unsigned)vs_loop_max, (unsigned)vs_slow_loops);
        }
        show_gap_sum = show_gap_n = show_gap_max = show_hiccups = 0;
        clock_jumps = clock_freezes = 0; loop_max = slow_loops = 0;
        vs_dec0 = frames_decoded; vs_show0 = frames_shown; vs_late0 = frames_late;
        mvd_ticks = 0; mvd_calls = 0; vstat_t0 = nowt;
    }
    // Swap in the newest finished frame. The texture drawn last frame is
    // "retired" for one frame (the GPU may still be reading it), then freed.
    LightLock_Lock(&tlock);
    tex_retired = -1;
    if (tex_ready >= 0) { tex_retired = tex_front; tex_front = tex_ready; tex_ready = -1; }
    LightLock_Unlock(&tlock);
}

// Video thread: decodes units as they come due and uploads frames at their
// display time, independent of the drawing loop.
static void video_main(void* arg) {
    log_printf("video: thread on core %d", (int)svcGetProcessorID());
    (void)arg;
    while (!v_quit) {
        if (v_hold) { v_parked = true; svcSleepThread(20 * 1000000LL); continue; }   // HOME / sleep
        v_parked = false;
        if (state != PLAYER_PLAYING) { svcSleepThread(5 * 1000000LL); continue; }
        LightLock_Lock(&vlock);
        u32 now = audio_clock_peek();
        // The hardware decoder releases each picture only after N more frames have
        // gone in (its hold-back, 0-13 frames on these tapes). Feed it that much
        // earlier, so pictures come out on time rather than N frames late.
        u32 hb = out_delay != 0xFFFFFFFF ? out_delay : holdback_known;
        u32 holdback_ms = (timed && seg_frame_ms > 0) ? (u32)(hb * seg_frame_ms) : 0;
        if (holdback_ms > 600) holdback_ms = 600;
        u32 lead = timed ? VIDEO_LEAD_MS + holdback_ms : 15;
        // Waiting for a segment's first picture (sound held back): feed further ahead,
        // or the decoder never gets the frames it needs before releasing one and
        // the start waits for the 4 s safety timeout.
        if (timed && seg_waiting_video && !seg_video_ready && lead < 1500) lead = 1500;
        for (int budget = 60; budget > 0 && !v_quit; budget--) {
            LightLock_Lock(&qlock);
            Packet* p = vq.head;
            bool due = p && p->pts <= (s32)(now + lead);
            LightLock_Unlock(&qlock);
            if (!due) break;
            if (timed) present(audio_clock_peek() + VIDEO_EARLY_MS + av_offset_ms);   // never let a due frame wait on a batch
            if (p->type == 'S') segment_start(p);
            else if (!decode_unit(p)) {
                if (drain_pending && free_slot() >= 0) continue;   // drained a frame: keep going
                ring_full_n++;
                break;                                             // frame ring full: wait for display
            }
            LightLock_Lock(&qlock);
            q_pop(&vq);
            LightLock_Unlock(&qlock);
            free(p);
        }
        if (timed) present(audio_clock_peek() + VIDEO_EARLY_MS + av_offset_ms);
        LightLock_Unlock(&vlock);
        svcSleepThread(3 * 1000000LL);            // ~3 ms granularity on frame timing
    }
}

void player_exit(void) {
    player_stop();
    if (wj_thread) {                                 // finish the write in progress; drop any still waiting (exiting)
        LightLock_Lock(&wj_lock);
        if (wj_n) log_printf("cache writer: %d save%s dropped at exit", wj_n, wj_n > 1 ? "s" : "");
        wj_n = 0; wj_quit = true; wj_cancel = 1;     // (the write in progress stops after its current 64 KB)
        LightLock_Unlock(&wj_lock);
        threadJoin(wj_thread, U64_MAX); threadFree(wj_thread); wj_thread = NULL;
    }
    if (v_thread) { v_quit = 1; threadJoin(v_thread, U64_MAX); threadFree(v_thread); v_thread = NULL; }
    if (d_http) { http_free(d_http); d_http = NULL; }
    if (d_http2) { http_free(d_http2); d_http2 = NULL; }
    if (d_http3) { http_free(d_http3); d_http3 = NULL; }
    if (mvd_ok) { mvdstdExit(); mvd_ok = false; }
    for (int i = 0; i < NTEX; i++) C3D_TexDelete(&texs[i]);
    if (mvd_in) linearFree(mvd_in);
    for (int i = 0; i < NSLOTS; i++) if (slots[i].buf) linearFree(slots[i].buf);
    for (int i = 0; i < NUM_WAVBUFS; i++) if (wdata[i]) linearFree(wdata[i]);
    ndspChnReset(AUDIO_CH_ID);
    free(d_engine_js); free(d_glue_js);
}

PlayerState player_state(void) { return state; }
const char* player_message(void) { return message; }
u32 player_clock_ms(void) { return clock_ms; }
bool player_has_video(void) {
    if (net_sound_only || video_dead) return false;      // no stale frame under the sound-only card
    return tex_front >= 0 && !(cards.active && strcmp(program.type, "video") != 0 && strcmp(program.type, "ad") != 0);
}
C2D_Image player_frame(void) {
    int i = tex_front >= 0 ? tex_front : 0;
    return (C2D_Image){ &texs[i], &subs[i] };
}
void player_frame_geom(float* x, float* y, float* sx, float* sy) {
    // Fit the display shape (not the coded shape) inside 400x240.
    const Tex3DS_SubTexture* st = &subs[tex_front >= 0 ? tex_front : 0];
    float aw = disp_w ? disp_w : st->width, ah = disp_h ? disp_h : st->height;
    float k = OUT_W / aw < OUT_H / ah ? OUT_W / aw : OUT_H / ah;
    float w = aw * k, h = ah * k;
    *sx = w / st->width;
    *sy = h / st->height;
    *x = (OUT_W - w) / 2.0f;
    *y = (OUT_H - h) / 2.0f;
}

bool player_busy(void) { return state == PLAYER_CONNECTING || state == PLAYER_BUFFERING; }

// The 3DS funnels every socket call through one channel to the network
// service, so a second downloader stalls the tape's downloads. Background
// work may use the network only when nothing is playing or plenty is buffered.
bool player_network_free(void) {
    if (state == PLAYER_IDLE || state == PLAYER_ERROR) return true;
    return state == PLAYER_PLAYING && queued_audio_ms() > 20000;
}

void player_set_sorting(bool on) { reorder_on = on; log_printf("video: frame sorting %s", on ? "on" : "off"); }
bool player_sorting(u32* resorted_last_5s) { *resorted_last_5s = vs_resorted; return reorder_on; }

void player_set_volume(float gain) {
    if (gain < 0.0f) gain = 0.0f;                    // 0 = silent (mute, sleep-timer fade)
    if (gain > 4.0f) gain = 4.0f;
    vol_q8 = (int)(gain * 256);
}
float player_volume(void) { return vol_q8 / 256.0f; }
void player_set_auto_volume(bool on) { auto_volume = on; audio_set_auto_level(on); }
void player_set_two_connections(int extra) { two_connections = extra < 0 ? 0 : extra > 2 ? 2 : extra; }

// Called from the HOME/sleep hook: the video thread finishes its current step
// and waits, so nothing touches the hardware decoder or the GPU while the
// system has them. Waits briefly for that to happen.
// Shut the hardware decoder down completely (before handing the console to
// the HOME Menu). It comes back on the next segment.
void player_defer_decoder(void) { defer_mvd = true; }
bool player_decoder_used(void) { return mvd_ever; }

void player_decoder_off(void) {
    LightLock_Lock(&vlock);
    if (mvd_ok) { mvdstdExit(); mvd_ok = false; log_printf("mvd: shut down"); }
    mvd_restart = true;
    LightLock_Unlock(&vlock);
}

void player_hold(bool hold) {
    v_hold = hold;
    if (hold) for (int i = 0; i < 30 && !v_parked && v_thread; i++) svcSleepThread(10 * 1000000LL);
}
void player_set_paused(bool p) {
    if (state == PLAYER_IDLE || state == PLAYER_ERROR) p = false;
    paused = p;
    ndspChnSetPaused(AUDIO_CH_ID, p);              // the audio clock stops, so the picture holds too
}
bool player_paused(void) { return paused; }
bool player_rebuffering(void) { return state == PLAYER_BUFFERING && had_stall; }
u32 player_buffering_ms(void) { return state == PLAYER_BUFFERING && buffering_since ? (u32)(osGetTime() - buffering_since) : 0; }
// How far behind spelunkr's live position we are (ms), given the real time now.
s64 player_live_lag_ms(double now_unix_ms) {
    if (!have_program || program.sched_ms <= 0) return 0;
    double at = program.sched_ms + ((double)clock_ms - program.start_pts);
    return (s64)(now_unix_ms - at);
}
void player_set_hd_slideshow(bool on) { hd_slides_ok = on; log_printf("settings: HD slideshow %s", on ? "on" : "off"); }
void player_set_av_offset(int ms) { av_offset_ms = ms < -300 ? -300 : ms > 300 ? 300 : ms; }
int player_av_offset(void) { return av_offset_ms; }

void player_video_stats(float* decoded_fps, float* shown_fps, u32* late, float* decoder_ms) {
    *decoded_fps = vs_dec_fps; *shown_fps = vs_show_fps; *late = vs_late; *decoder_ms = vs_mvd_ms;
}
void player_pace_stats(u32* gap_max, u32* hiccups, u32* clock_jumps_out, u32* clock_freezes_out, u32* loop_max_out) {
    *gap_max = vs_gap_max; *hiccups = vs_hiccups; *clock_jumps_out = vs_jumps; *clock_freezes_out = vs_freezes; *loop_max_out = vs_loop_max;
}

void player_stats(double* kbs, u16* w, u16* h, bool* video_ok, u32* buffered_ms) {
    *kbs = st_kbs; *w = st_w; *h = st_h; *video_ok = st_video_ok; *buffered_ms = queued_audio_ms();
}
const ProgramInfo* player_program(void) { return have_program ? &program : NULL; }
const CardSet* player_cards(void) { return &cards; }

// Why there's sound but no picture right now (NULL if there is a picture, or nothing plays).
const char* player_sound_only(void) {
    if (state != PLAYER_PLAYING) return NULL;
    static char why[120];
    if (hd == HD_NONE || (st_w && !st_video_ok)) {               // 1080p and up: say so plainly
        u16 w = st_w ? st_w : vw, h = st_h ? st_h : vh;
        if (w >= 1280) snprintf(why, sizeof(why), "This tape is %ux%u HD - more picture than the 3DS can show, so it's sound only.", w, h);
        else snprintf(why, sizeof(why), "This tape's picture is more than the 3DS can show, so it's sound only.");
        return why;
    }
    if (video_dead && vw >= 1280) {                               // an HD tape the decoder couldn't play
        u16 dw = disp_w > 16 ? disp_w : vw, dh = disp_h > 16 ? disp_h : vh;   // the size it's shown at (1440x1080, not the stored 1920x1088)
        snprintf(why, sizeof(why), "This tape is %ux%u HD - the 3DS decoder couldn't play it, so it's sound only.", dw, dh);
        return why;
    }
    if (net_sound_only) return "Weak signal - the picture is paused so the sound keeps going.";
    if (video_dead) return "The picture had a problem - it'll be back with the next show.";
    return NULL;
}

float player_audio_level(void) { return vol_dbg_rms; }    // the sound's level right now (silent tapes)
