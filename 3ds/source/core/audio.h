// Audio decoding to one fixed output format: signed 16-bit stereo at 32 kHz.
// AAC (archive.org tapes) via faad2, MP3 (station-break music) via minimp3.
#pragma once
#include <stdint.h>

#ifndef AUDIO_OUT_RATE                // the PC/Switch build asks for 48 kHz (-D): the Switch
#define AUDIO_OUT_RATE 32000            // mixes at 48 kHz, and 44.1 kHz tapes interpolated down
#endif                                  // to 32 kHz alias (harsh hiss on bright tapes)
#define AUDIO_OUT_CH   2

// Receives converted audio: interleaved stereo frames.
typedef void (*audio_out_fn)(void* user, const int16_t* pcm, uint32_t frames);

typedef struct Resampler {
    uint32_t in_rate;
    double   pos;         // fractional read position carried between calls
    int16_t  prev[2];     // last input frame of the previous call
    int      primed;
} Resampler;

void resampler_reset(Resampler* r, uint32_t in_rate);
// in: interleaved, in_ch channels (1, 2, or more: first two are used).
void resample_push(Resampler* r, const int16_t* in, uint32_t frames, int in_ch, audio_out_fn out, void* user);

typedef struct AacDec AacDec;
AacDec* aac_open(const uint8_t* asc, uint32_t asc_len);
// Decodes one raw AAC frame and pushes converted audio to out. Returns 0, or -1 on a bad frame.
int aac_decode(AacDec* d, const uint8_t* frame, uint32_t len, audio_out_fn out, void* user);
void aac_close(AacDec* d);
void audio_set_auto_level(int on);          // automatic level for quiet tapes (before 16-bit rounding)
float aac_level_gain(const AacDec* d);      // current automatic gain (for the log)

typedef struct Mp3Dec Mp3Dec;
Mp3Dec* mp3_open(void);
// Feeds MP3 bytes (any amount); decodes complete frames. skip_seconds of
// output are dropped first (for joining a bump mid-way). Returns 0 or -1.
int mp3_feed(Mp3Dec* d, const uint8_t* data, uint32_t len, audio_out_fn out, void* user);
// Decodes whatever is still buffered (call once at end of stream).
void mp3_flush(Mp3Dec* d, audio_out_fn out, void* user);
void mp3_set_skip(Mp3Dec* d, double seconds);
double mp3_decoded_seconds(const Mp3Dec* d);
void mp3_close(Mp3Dec* d);
