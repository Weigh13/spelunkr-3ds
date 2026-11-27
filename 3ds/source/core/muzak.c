// Waiting-room music: a tiny procedural synth (no recordings, nothing to
// license) in three styles, mixed with a soft TV-static layer whose level
// drifts against the music. Mono 22050 Hz.
#include "muzak.h"
#include <math.h>
#include <string.h>
#include <stdbool.h>

#define SR 22050.0f
#define TAU 6.28318530718f
#define MAXV 18

static float sine_tab[1024];
static int   tab_ready;

static inline float fsin(float cycles) {
    float p = cycles - (float)(int)cycles;
    if (p < 0) p += 1.0f;
    float x = p * 1024.0f;
    int i = (int)x;
    float f = x - i;
    return sine_tab[i & 1023] + (sine_tab[(i + 1) & 1023] - sine_tab[i & 1023]) * f;
}
static inline float fpulse(float cycles, float duty) { float p = cycles - (float)(int)cycles; return p < duty ? 1.0f : -1.0f; }
static inline float ftri(float cycles) { float p = cycles - (float)(int)cycles; return p < 0.5f ? 4 * p - 1 : 3 - 4 * p; }

enum { K_EPIANO, K_BASS, K_VIBES, K_PULSE, K_TRIBASS, K_ORGAN, K_FLUTE, K_BELL };
typedef struct { int kind, on; float freq, phase, t, amp, decay, hold, env, mult; } Voice;

static Voice v[MAXV];
static unsigned rng = 0x1234567;
static double sample_pos;
static int last_step = -1, style = MUZAK_JAZZ, next_style = MUZAK_JAZZ;
static float lp, perc_env, perc_lp, perc_bright = 0.35f, master = 0.5f;
static float st_hp, st_lp1, st_lp2, st_amount = 1.0f;
static float music_target = 1.0f, music_gain = 1.0f;
static float crush_hold; static int crush_n;
static float sp_hp, sp_lp; static int sp_drop;   // elevator: broken-speaker state
static float fx_t = -1;       // radio-tuning sweep in progress (seconds), -1 = none
static int fx_style;
static float fx_phase;


static unsigned rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static float frand(void) { return (rnd() & 0xFFFF) / 65535.0f; }
static float mtof(int n) { return 440.0f * powf(2.0f, (n - 69) / 12.0f); }

static void play(int kind, int note, float amp, float decay, float hold) {
    int slot = 0;
    float quietest = 1e9f;
    for (int i = 0; i < MAXV; i++) {
        if (!v[i].on) { slot = i; break; }
        float level = v[i].amp * v[i].env;
        if (level < quietest) { quietest = level; slot = i; }
    }
    Voice* x = &v[slot];
    x->kind = kind; x->freq = mtof(note); x->phase = frand(); x->t = 0;
    x->amp = amp; x->decay = decay; x->hold = hold; x->on = 1;
    x->env = 1.0f; x->mult = expf(-1.0f / (SR * decay));   // decay per sample, applied after the hold
}

// ---- style 0: smooth jazz (8 bars, 2 chords per bar) ----
static const int jazz[16][5] = {
    { 38, 53, 57, 60, 64 }, { 38, 53, 57, 60, 64 }, { 43, 53, 57, 59, 64 }, { 43, 53, 57, 59, 64 },
    { 36, 52, 55, 59, 62 }, { 36, 52, 55, 59, 62 }, { 36, 52, 55, 59, 62 }, { 45, 55, 58, 61, 64 },
    { 41, 52, 57, 60, 64 }, { 41, 52, 57, 60, 64 }, { 40, 50, 55, 59, 62 }, { 45, 49, 55, 58, 64 },
    { 38, 53, 57, 60, 64 }, { 38, 53, 57, 60, 64 }, { 43, 53, 55, 60, 62 }, { 43, 53, 57, 59, 65 },
};
// ---- style 1: chill chiptune (Fmaj7 Em7 Dm7 Cmaj7, one chord per bar) ----
static const int chip[2][4][5] = {
    { { 41, 65, 69, 72, 76 }, { 40, 64, 67, 71, 74 }, { 38, 62, 65, 69, 72 }, { 36, 60, 64, 67, 71 } },   // Fmaj7 Em7 Dm7 Cmaj7
    { { 45, 64, 69, 72, 76 }, { 41, 65, 69, 72, 77 }, { 36, 64, 67, 72, 76 }, { 43, 62, 67, 71, 74 } },   // Am7 Fmaj7 C G
};
static const int arps[3][8] = { { 1, 2, 3, 4, 3, 2, 1, 2 }, { 1, 3, 2, 4, 1, 3, 2, 4 }, { 4, 3, 2, 1, 2, 3, 4, 3 } };
static int chip_set, chip_arp;
// ---- style 2: cute elevator music (C Am F G, one per bar) ----
static const int elev[4][4] = { { 36, 60, 64, 67 }, { 45, 57, 60, 64 }, { 41, 57, 60, 65 }, { 43, 59, 62, 67 } };
// A composed, singable music-box tune (8th notes, -1 = rest); the alternate
// last bar resolves home on every other pass.
static const int tune[4][8] = {
    { 76, 79, 84, 79, 76, -1, 74, 76 },
    { 72, 76, 81, 79, 76, -1, 72, -1 },
    { 77, 81, 84, 81, 79, 77, 76, 74 },
    { 74, 79, 83, 81, 79, -1, -1, -1 },
};
static const int tune_end[8] = { 74, 77, 76, 74, 72, -1, -1, -1 };
// B section: F G Em Am | Dm G C C, with its own little tune (played AABA)
static const int elevB[4][4] = { { 41, 57, 60, 65 }, { 43, 59, 62, 67 }, { 40, 55, 59, 64 }, { 45, 57, 60, 64 } };
static const int tuneB[4][8] = {
    { 77, -1, 76, 77, 81, -1, 79, -1 },
    { 79, 77, 74, 77, 79, -1, -1, 83 },
    { 76, 79, 83, 79, 76, -1, 74, 76 },
    { 72, 74, 76, 79, 81, 79, 76, 72 },
};

static float bpm_for(int s) { return s == MUZAK_JAZZ ? 76.0f : s == MUZAK_CHIPTUNE ? 84.0f : 104.0f; }

static void on_step(int step) {                        // 8th notes (swung for jazz)
    if (step % 16 == 0) style = next_style;            // switch styles on a bar line
    if (style == MUZAK_JAZZ) {
        int half = (step / 4) % 16, in_half = step % 4;
        const int* ch = jazz[half];
        if (in_half == 0 && (step % 8 == 0 || frand() < 0.55f))
            for (int k = 1; k < 5; k++) play(K_EPIANO, ch[k], 0.10f + 0.02f * frand(), 1.6f, 0);
        if (in_half == 3 && frand() < 0.25f) for (int k = 1; k < 5; k++) play(K_EPIANO, ch[k], 0.06f, 0.9f, 0);
        if (in_half % 2 == 0) {
            int nr = jazz[(half + 1) % 16][0];
            int n = in_half == 0 ? ch[0] : (frand() < 0.5f ? ch[0] + 7 : nr + (frand() < 0.5f ? -1 : 2));
            play(K_BASS, n, 0.22f, 0.45f, 0);
        }
        if (step % 4 == 2) { perc_env = 0.10f; perc_bright = 0.35f; }
        else if (step % 2 == 1 && frand() < 0.6f) { perc_env = 0.035f; perc_bright = 0.35f; }
        if (frand() < 0.12f) play(K_VIBES, ch[1 + rnd() % 4] + 12, 0.07f, 1.1f, 0);
    } else if (style == MUZAK_CHIPTUNE) {
        if (step % 32 == 0) { chip_set = frand() < 0.5f ? 0 : 1; }          // new progression every 4 bars
        if (step % 8 == 0) chip_arp = (int)(rnd() % 3);                      // new arpeggio pattern each bar
        const int* ch = chip[chip_set][(step / 8) % 4];
        int note = ch[arps[chip_arp][step % 8]] + ((step % 16 >= 12 && frand() < 0.3f) ? 12 : 0);
        play(K_PULSE, note, 0.14f, 0.20f, 0.09f);
        if (step % 8 == 0 || step % 8 == 5) play(K_TRIBASS, ch[0], 0.40f, 0.9f, 0.25f);
        if (step % 8 == 3 && frand() < 0.6f) play(K_TRIBASS, ch[0] + 7, 0.28f, 0.5f, 0.1f);
        if (step % 2 == 1) { perc_env = 0.035f; perc_bright = 0.9f; }          // closed hat
        if (step % 32 >= 28) { perc_env = 0.05f; perc_bright = 0.95f; }        // little hat roll into the next phrase
        if ((step % 16 == 12 || step % 16 == 4) && frand() < 0.5f) play(K_PULSE, ch[4] + 12, 0.09f, 0.7f, 0.25f);   // sparkle
        if (step % 32 >= 16 && step % 4 == 0 && frand() < 0.45f) play(K_PULSE, ch[1 + rnd() % 4] + 12, 0.07f, 0.35f, 0.15f);   // lead blips
    } else {
        int bar = (step / 8) % 4, pos = step % 8, section = (step / 32) % 4, pass = (step / 32) % 2;
        bool B = section == 2;                                                  // AABA
        const int* ch = B ? elevB[bar] : elev[bar];
        if (pos == 0) for (int k = 1; k < 4; k++) play(K_ORGAN, ch[k], 0.036f, 0.7f, 1.3f);      // soft organ pad
        if (pos == 0) play(K_BASS, ch[0], 0.24f, 0.45f, 0);                                      // bouncy bass
        if (pos == 4) play(K_BASS, ch[0] + 7, 0.2f, 0.4f, 0);
        if (pos == 7) play(K_BASS, ch[0] + 12, 0.12f, 0.25f, 0);
        perc_env = pos % 2 ? 0.018f : 0.03f; perc_bright = 0.95f;                                 // gentle shaker
        int n = B ? tuneB[bar][pos] : (bar == 3 && pass) ? tune_end[pos] : tune[bar][pos];
        if (n > 0 && section == 3 && frand() < 0.25f) n += 12;                 // a little sparkle on the last A
        if (n > 0) play(K_BELL, n, 0.12f, 0.55f, 0.02f);                                        // music box
        if (n > 0 && section == 3 && pos % 4 == 0) play(K_VIBES, n - 12, 0.05f, 0.8f, 0);        // vibes double the tune
    }
}

void muzak_reset(unsigned seed) {
    if (fx_t >= 0) next_style = fx_style;      // a style chosen before a reset applies at once (no sweep)
    fx_t = -1;
    if (!tab_ready) { for (int i = 0; i < 1024; i++) sine_tab[i] = sinf(TAU * i / 1024.0f); tab_ready = 1; }
    memset(v, 0, sizeof(v));
    rng = seed ? seed : 0x1234567;
    sample_pos = 0; last_step = -1; lp = 0; perc_env = 0; perc_lp = 0;
    style = next_style;
}
void muzak_set_level(float level) { master = level; }
void muzak_set_style(int s) {
    if (s < 0 || s >= MUZAK_STYLES || s == next_style) return;
    fx_style = s; fx_t = 0;        // play the dial sweep; the new station comes in halfway through
}
void muzak_set_static(float amount) { st_amount = amount; }
void muzak_set_music(float amount) { music_target = amount; }
const char* muzak_style_name(int s) { return s == MUZAK_CHIPTUNE ? "Chill chiptune" : s == MUZAK_ELEVATOR ? "Elevator muzak" : "Smooth jazz"; }

void muzak_render(int16_t* out, int n) {
    if (!tab_ready) muzak_reset(0);
    for (int i = 0; i < n; i++, sample_pos += 1.0) {
        double beat = SR * 60.0 / bpm_for(style);
        double b = sample_pos / beat;
        int whole = (int)b;
        double frac = b - whole;
        double swing = style == MUZAK_JAZZ ? 0.6667 : 0.5;
        int step = whole * 2 + (frac >= swing ? 1 : 0);
        if (step != last_step) { last_step = step; on_step(step); }
        if (fx_t >= 0.45f && next_style != fx_style) {      // halfway through the sweep: new station
            next_style = style = fx_style;
            memset(v, 0, sizeof(v));
            last_step = -1; sample_pos = 0;
        }

        float s = 0;
        for (int k = 0; k < MAXV; k++) {
            Voice* x = &v[k];
            if (!x->on) continue;
            if (x->t >= x->hold) x->env *= x->mult;
            float env = x->env * (x->t < 0.006f ? x->t / 0.006f : 1.0f);
            if (env < 0.0005f && x->t > 0.05f) { x->on = 0; continue; }
            float y;
            switch (x->kind) {
            case K_EPIANO: { float m = 0.9f * env * fsin(x->phase); y = fsin(x->phase + m) + 0.18f * fsin(x->phase * 2); break; }
            case K_BASS:   y = fsin(x->phase) + 0.25f * fsin(x->phase * 2); break;
            case K_VIBES:  y = fsin(x->phase) * (0.8f + 0.2f * fsin(x->t * 5.5f)); break;
            case K_PULSE:  y = 0.7f * fpulse(x->phase, 0.25f); break;
            case K_TRIBASS: y = ftri(x->phase); break;
            case K_ORGAN:  y = 0.6f * fsin(x->phase) + 0.3f * fsin(x->phase * 2) + 0.15f * fsin(x->phase * 3) + 0.08f * fsin(x->phase * 4); break;
            case K_FLUTE:  y = fsin(x->phase * (1.0f + 0.004f * fsin(x->t * 5.0f))) + 0.06f * (frand() - 0.5f) * env; break;   // flute: vibrato + breath
            default:       y = fsin(x->phase) + 0.35f * fsin(x->phase * 3.0f) * expf(-x->t * 9.0f) + 0.15f * fsin(x->phase * 5.4f) * expf(-x->t * 14.0f); break;   // music box / glockenspiel
            }
            s += y * env * x->amp;
            x->phase += x->freq / SR;
            if (x->phase > 1024.0f) x->phase -= 1024.0f;
            x->t += 1.0f / SR;
        }
        // percussion: noise, brightness picks brush (dark) vs hat/rim (bright)
        float nz = frand() * 2.0f - 1.0f;
        perc_lp += (nz - perc_lp) * (1.0f - perc_bright * 0.9f);
        s += (perc_bright > 0.5f ? nz - perc_lp : nz - perc_lp) * perc_env;
        perc_env *= style == MUZAK_JAZZ ? 0.9993f : 0.996f;
        lp += (s - lp) * (style == MUZAK_ELEVATOR ? 0.45f : 0.28f);
        float music = lp;
        if (style == MUZAK_CHIPTUNE) {                     // crunch: third sample rate + 5-bit
            if (crush_n++ % 3 == 0) crush_hold = floorf(lp * 16.0f + 0.5f) / 16.0f;
            music = crush_hold * 1.0f;                    // (peaks a little lower than before)
        }
        if (style == MUZAK_ELEVATOR) {
            // Played through a cheap, half-broken speaker: tinny band-pass, overdrive,
            // a little buzz, and the odd moment where the speaker cuts out.
            sp_hp += (music - sp_hp) * 0.09f;              // drop the bass (~330 Hz high-pass)
            float x = music - sp_hp;
            sp_lp += (x - sp_lp) * 0.55f;                  // and the crisp top (~2.7 kHz)
            x = sp_lp * 3.2f;
            x = x / (1.0f + fabsf(x));                     // overdriven cone
            x += 0.07f * fabsf(x) * (frand() * 2.0f - 1.0f);   // rattle
            if (sp_drop > 0) { x *= 0.12f; sp_drop--; }    // loose connection
            else if ((rnd() & 0x7FFFF) == 0) sp_drop = (int)(SR * (0.04f + 0.08f * frand()));
            music = x * 0.7f;
        }
        music_gain += (music_target - music_gain) * 0.00003f;   // ~2 s ease between music / static-only

        // TV static: filtered noise, drifting against the music's swells
        float wn = frand() * 2.0f - 1.0f;
        st_hp += (wn - st_hp) * 0.02f;
        float hiss = wn - st_hp;
        st_lp1 += (hiss - st_lp1) * 0.45f;
        st_lp2 += (st_lp1 - st_lp2) * 0.45f;
        float tsec = (float)(sample_pos / SR);
        float swell = fsin(tsec / 23.0f), drift = fsin(tsec / 17.0f + 0.31f);
        float music_lvl = (0.80f + 0.20f * swell) * music_gain;
        float static_lvl = 0.30f - 0.16f * swell + 0.10f * drift;
        if (static_lvl < 0.03f) static_lvl = 0.03f;
        if (music_gain < 0.5f) static_lvl = 0.22f + 0.06f * drift;   // static-only: softer and steadier

        // Radio dial: music ducks out, a whistling heterodyne sweeps down through
        // crackly noise, then the new station fades in (about 0.9 s).
        float fx = 0;
        if (fx_t >= 0) {
            float k = fx_t / 0.9f;
            float duck = k < 0.5f ? 1 - k * 2 : (k - 0.5f) * 2;
            music_lvl *= duck;
            float shape = sinf(3.14159f * (k > 1 ? 1 : k));
            float f = 1800.0f - 1400.0f * k;
            fx_phase += f / SR;
            fx = shape * (0.35f * fsin(fx_phase) + 0.45f * (st_lp1 + ((rnd() & 63) == 0 ? frand() - 0.5f : 0)));
            fx_t += 1.0f / SR;
            if (fx_t > 0.9f) fx_t = -1;
        }

        float o = (music * music_lvl + st_lp2 * 0.55f * static_lvl * st_amount + fx * 0.6f) * master;
        o = o / (1.0f + fabsf(o));
        out[i] = (int16_t)(o * 30000.0f);
    }
}
