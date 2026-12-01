#include <math.h>
#include "log.h"
#include "audio.h"
#include <neaacdec.h>
#include <stdlib.h>
#include <string.h>

#define MINIMP3_IMPLEMENTATION
#define MINIMP3_NO_SIMD
#include "../third_party/minimp3.h"

// ---------------------------------------------------------------- resampler

void resampler_reset(Resampler* r, uint32_t in_rate) {
    memset(r, 0, sizeof(*r));
    r->in_rate = in_rate ? in_rate : AUDIO_OUT_RATE;
}

void resample_push(Resampler* r, const int16_t* in, uint32_t frames, int in_ch, audio_out_fn out, void* user) {
    enum { CHUNK = 1024 };
    int16_t buf[CHUNK * 2];
    uint32_t n = 0;
    double step = (double)r->in_rate / AUDIO_OUT_RATE;
    if (!frames) return;
    // Input frame i: i = -1 refers to the previous call's last frame.
    #define SAMPLE(i, c) ((i) < 0 ? r->prev[c] : in[(i) * in_ch + ((c) < in_ch ? (c) : 0)])
    if (!r->primed) { r->prev[0] = SAMPLE(0, 0); r->prev[1] = SAMPLE(0, 1); r->primed = 1; r->pos = 0; }
    double pos = r->pos;          // position relative to prev (= index -1)
    while (pos < frames) {
        int i0 = (int)pos - 1;
        double f = pos - (int)pos;
        for (int c = 0; c < 2; c++) {
            int a = SAMPLE(i0, c), b = SAMPLE(i0 + 1, c);
            buf[n * 2 + c] = (int16_t)(a + (b - a) * f);
        }
        if (++n == CHUNK) { out(user, buf, n); n = 0; }
        pos += step;
    }
    if (n) out(user, buf, n);
    r->prev[0] = SAMPLE((int)frames - 1, 0);
    r->prev[1] = SAMPLE((int)frames - 1, 1);
    r->pos = pos - frames;
    #undef SAMPLE
}

// ---------------------------------------------------------------- AAC

struct AacDec {
    NeAACDecHandle h;
    Resampler rs;
    float loud;        // running loudness (RMS, 0..1) for the automatic level
    float lvl_l, lvl_r;   // running per-channel loudness (one-sided tapes)
    float dc_x[2], dc_y[2];  // DC blocker state per channel
    int   mono_side;      // 0 normal, 1 = only left has sound, 2 = only right
    float gain;        // current automatic gain
    int16_t* tmp;      // converted block
    size_t tmp_n;
};

// Automatic level, applied to the decoder's floating-point output BEFORE it's
// rounded to 16 bits: a near-silent tape (some VHS rips sit ~50 dB down) gets
// lifted without turning the rounding steps into audible distortion.
static volatile int auto_level = 1;
void audio_set_auto_level(int on) { auto_level = on; }

AacDec* aac_open(const uint8_t* asc, uint32_t asc_len) {
    AacDec* d = calloc(1, sizeof(AacDec));
    if (!d) return NULL;
    d->h = NeAACDecOpen();
    NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(d->h);
    cfg->outputFormat = FAAD_FMT_FLOAT;      // full resolution: the level is set before rounding
    cfg->downMatrix = 1;              // 5.1 tapes -> stereo
    NeAACDecSetConfiguration(d->h, cfg);
    unsigned long rate = 0; unsigned char ch = 0;
    if (NeAACDecInit2(d->h, (unsigned char*)asc, asc_len, &rate, &ch) < 0) { NeAACDecClose(d->h); free(d); return NULL; }
    resampler_reset(&d->rs, (uint32_t)rate);
    d->loud = 0.05f;
    d->gain = 1.0f;
    return d;
}

int aac_decode(AacDec* d, const uint8_t* frame, uint32_t len, audio_out_fn out, void* user) {
    NeAACDecFrameInfo info;
    float* f = NeAACDecDecode(d->h, &info, (unsigned char*)frame, len);
    if (info.error || !f || !info.channels || !info.samples) return -1;
    if (info.samplerate && info.samplerate != d->rs.in_rate) resampler_reset(&d->rs, (uint32_t)info.samplerate);
    size_t n = info.samples;
    if (d->tmp_n < n) { free(d->tmp); d->tmp = malloc(n * sizeof(int16_t)); d->tmp_n = d->tmp ? n : 0; if (!d->tmp) return -1; }
    // DC blocker: some tapes carry a constant offset (CH 9 sat at half scale with
    // no swing). It's inaudible, but it fooled the automatic level into thinking
    // the tape was loud and clipped when turned up. A gentle high-pass (~10 Hz)
    // removes it.
    {
        int ch = info.channels > 2 ? 2 : info.channels;
        for (size_t i = 0; i < n; i++) {
            int c = ch == 2 ? (int)(i & 1) : 0;
            float x = f[i];
            float y = x - d->dc_x[c] + 0.9985f * d->dc_y[c];
            d->dc_x[c] = x; d->dc_y[c] = y;
            f[i] = y;
        }
    }
    float peak = 0, sq = 0;
    for (size_t i = 0; i < n; i++) { float a = f[i] < 0 ? -f[i] : f[i]; if (a > peak) peak = a; sq += f[i] * f[i]; }
    float rms = sqrtf(sq / (float)n);
    float g = 1.0f;
    if (auto_level) {
        if (rms > 0.0003f) d->loud += (rms - d->loud) * 0.02f;          // ~2-3 s memory; silence doesn't count
        g = 0.09f / (d->loud > 0.0022f ? d->loud : 0.0022f);           // toward normal TV level (about -21 dB)
        if (g < 1.0f) g = 1.0f;                                         // never turn loud tapes down here
        if (g > 64.0f) g = 64.0f;                                       // up to +36 dB for near-silent tapes
        if (peak * g > 0.92f) g = 0.92f / peak;                         // this block would clip: hold it under
        g = g < d->gain ? g : d->gain + (g - d->gain) * 0.05f;          // fast down, gentle up
    }
    d->gain = g;
    // Some VHS captures have sound on one channel only: when one side stays
    // ~30 dB below the other, play the live side through both speakers.
    if (info.channels == 2) {
        float sl = 0, sr = 0;
        for (size_t i = 0; i + 1 < n; i += 2) { sl += f[i] * f[i]; sr += f[i + 1] * f[i + 1]; }
        sl = sqrtf(sl / (n / 2)); sr = sqrtf(sr / (n / 2));
        d->lvl_l += (sl - d->lvl_l) * 0.02f; d->lvl_r += (sr - d->lvl_r) * 0.02f;
        int side = 0;
        if (d->lvl_l > 0.002f && d->lvl_r < d->lvl_l * 0.03f) side = 1;
        else if (d->lvl_r > 0.002f && d->lvl_l < d->lvl_r * 0.03f) side = 2;
        if (side != d->mono_side) {
            d->mono_side = side;
            static int logged_side;                                     // (a new decoder per segment re-detects it: log it once)
            if (side && side != logged_side) log_printf("audio: sound only on the %s channel - playing it on both", side == 1 ? "left" : "right");
            if (side) logged_side = side;
        }
        if (d->mono_side == 1) for (size_t i = 0; i + 1 < n; i += 2) f[i + 1] = f[i];
        else if (d->mono_side == 2) for (size_t i = 0; i + 1 < n; i += 2) f[i] = f[i + 1];
    }
    for (size_t i = 0; i < n; i++) {
        float v = f[i] * g * 32767.0f;
        d->tmp[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : v);
    }
    resample_push(&d->rs, d->tmp, (uint32_t)(n / info.channels), info.channels, out, user);
    return 0;
}

float aac_level_gain(const AacDec* d) { return d ? d->gain : 1.0f; }

void aac_close(AacDec* d) {
    if (!d) return;
    free(d->tmp);
    NeAACDecClose(d->h);
    free(d);
}

// ---------------------------------------------------------------- MP3

struct Mp3Dec {
    mp3dec_t dec;
    uint8_t  buf[16384];
    uint32_t len;
    Resampler rs;
    double   skip;            // seconds still to drop
    double   decoded;         // seconds decoded so far (before skipping)
    mp3d_sample_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
};

Mp3Dec* mp3_open(void) {
    Mp3Dec* d = calloc(1, sizeof(Mp3Dec));
    if (!d) return NULL;
    mp3dec_init(&d->dec);
    return d;
}

void mp3_set_skip(Mp3Dec* d, double seconds) { d->skip = seconds > 0 ? seconds : 0; }
double mp3_decoded_seconds(const Mp3Dec* d) { return d->decoded; }

// Decodes frames while at least `min_keep` bytes are buffered. minimp3 wants a
// few frames of lookahead to stay in sync, so partial tails wait for more data.
static void mp3_drain(Mp3Dec* d, uint32_t min_keep, audio_out_fn out, void* user) {
    while (d->len > min_keep) {
        mp3dec_frame_info_t info;
        int samples = mp3dec_decode_frame(&d->dec, d->buf, (int)d->len, d->pcm, &info);
        if (!info.frame_bytes) { if (!min_keep) d->len = 0; return; }
        memmove(d->buf, d->buf + info.frame_bytes, d->len - info.frame_bytes);
        d->len -= (uint32_t)info.frame_bytes;
        if (samples <= 0) continue;
        if (d->rs.in_rate != (uint32_t)info.hz) resampler_reset(&d->rs, (uint32_t)info.hz);
        double secs = (double)samples / info.hz;
        d->decoded += secs;
        const int16_t* p = d->pcm;
        if (d->skip > 0) {
            if (d->skip >= secs) { d->skip -= secs; continue; }
            int drop = (int)(d->skip * info.hz);
            p += drop * info.channels; samples -= drop; d->skip = 0;
        }
        resample_push(&d->rs, p, (uint32_t)samples, info.channels, out, user);
    }
}

int mp3_feed(Mp3Dec* d, const uint8_t* data, uint32_t len, audio_out_fn out, void* user) {
    while (len) {
        uint32_t take = (uint32_t)sizeof(d->buf) - d->len;
        if (take > len) take = len;
        memcpy(d->buf + d->len, data, take);
        d->len += take; data += take; len -= take;
        mp3_drain(d, 8192, out, user);        // keep >= ~5 frames of lookahead
    }
    return 0;
}

void mp3_flush(Mp3Dec* d, audio_out_fn out, void* user) { mp3_drain(d, 0, out, user); }

void mp3_close(Mp3Dec* d) { free(d); }
