// The tuner turns "channel X, live" into one continuous stream for the player:
// H.264 NAL units and 32 kHz stereo PCM on a single timeline that starts at 0
// and never jumps, plus program/card events. It talks to Spelunkr, archive.org
// and the bump-music host directly (no companion server).
//
// Timeline rule: every program contributes exactly its scheduled duration of
// audio (real audio, padded or trimmed), so stream time maps 1:1 to schedule
// time and the player can use audio as the master clock.
#pragma once
#include <stdint.h>
#include "spelunkr.h"

// 1 if the tape being opened has a larger-than-average index (see tuner.c).
int tuner_index_large(void);

typedef struct {
    double    pts_ms;            // stream time when this program starts
    double    dur_ms;            // how long it plays
    SpkTune   info;              // titles, type, channel, cards (+ offset for joining mid-break)
} TunerProgram;

typedef struct {
    void* user;
    void (*program)(void* user, const TunerProgram* p);
    // A new video segment. Frames come out of the decoder in display order;
    // frame n is shown at first_frame_ms + n * 1000 / fps. Frames before
    // show_from_ms are decoded (pre-roll from the keyframe) but not shown.
    // width/height: real coded picture size (configure the decoder with this);
    // disp_w/disp_h: display size from the track header (use for aspect ratio).
    void (*video_start)(void* user, uint16_t width, uint16_t height, uint16_t disp_w, uint16_t disp_h, double fps,
                        double first_frame_ms, double show_from_ms, double until_ms);
    // One access unit (a whole frame, or the SPS / PPS on their own) in
    // Annex-B form: every NAL already starts with 00 00 01.
    void (*video_au)(void* user, double dts_ms, const uint8_t* annexb, uint32_t len);
    void (*audio)(void* user, double pts_ms, const int16_t* pcm, uint32_t frames);
    void (*message)(void* user, const char* text);
    int  (*stop)(void* user);          // nonzero = stop as soon as possible
    void (*wait_room)(void* user);     // blocks while the player has enough buffered
    // Optional: periodic download stats for the current tape (kbps = kilobytes/s).
    void (*stats)(void* user, double kbytes_per_s, uint16_t width, uint16_t height, int video_ok);
    // Optional: the connection dropped and the stream is about to resume from a
    // new keyframe - restart the video decoder cleanly for it.
    void (*reset_video)(void* user);
    // Optional: a short notice for the viewer (slow server, slideshow) - shown
    // over the picture for a few seconds, not as an error.
    void (*notice)(void* user, const char* text);
    // Optional: the next video_start begins a keyframes-only slideshow
    // (the server can't keep up with the full picture; the sound stays whole).
    void (*slideshow)(void* user);
    // Optional: 0 = the player gave up on the picture (e.g. the slideshow showed
    // nothing) - stop downloading video for this tape, keep the sound.
    int (*video_wanted)(void* user);
} TunerSink;

typedef struct {
    const char* rewrite_from[4];       // URL prefix rewrites (tests / mirrors)
    const char* rewrite_to[4];
    uint16_t    max_width, max_height; // larger video plays audio-only
    int64_t   (*now_ms)(void);         // optional wall clock for throughput stats
    double      head_start_ms;         // live: start this far ahead (covers tuning time)
    double      head_start_cached_ms;  // ...when the program is remembered (no schedule calculation: loads faster)
    volatile int* was_cached;          // set to 1 if the first program came from the schedule memory
    Http*       http2;                 // optional second connection: tape reads split across both
    Http*       http3;                 // optional third connection (each 3DS connection carries ~48 KB in flight)
    void      (*sleep_ms)(int ms);     // optional real wait (retries while Wi-Fi comes back)
    int         slideshow_ok;          // may switch a too-slow tape to a keyframe slideshow
    int         force_slideshow;       // tests: slideshow from the first keyframe
    int         progressive_only;      // interlaced H.264 plays sound only (the 3DS decoder shows it green)
    const char* index_cache_dir;       // optional: keep tape indexes here (an existing folder) so reopening a tape skips most round trips
    // Optional: run job(arg) later on a background thread (index cache writes, so a slow
    // card never delays a tune). Return 0 if it can't take the job (it's then dropped).
    // NULL = write right away on the tuner thread.
    int       (*run_later)(void (*job)(void* arg), void* arg);
    volatile int* write_cancel;        // optional: set nonzero (app exiting) to cut a background index write short
    // Optional: pictures bigger than this play, but archive.org is asked first for a smaller
    // copy of the same tape (its own derivatives: .ia.mp4, _512kb.mp4...) that fits. 0 = only
    // look when a tape is over max_width/max_height (then it would have played sound only).
    uint16_t    soft_width, soft_height;
    // Optional (backlog 15): lock(key, 1) before an index cache save and lock(key, 0) after it, where
    // key is the tape's file name hash (fnv64 of its URL). Lets an app whose tunes overlap (PC/Switch:
    // the old tune finishes in the background while the new one opens) keep two saves of the same
    // tape from writing the same file at once. NULL = no lock (the 3DS: one writer thread already).
    void      (*cache_lock)(uint64_t key, int on);
} TunerConfig;

// Plays `channel_id` from schedule time start_ms (0 = now) until stop().
// Returns 0 when stopped, -1 on a fatal error (message already sent).
int tuner_run(Spelunkr* spk, Http* http, const TunerConfig* cfg, const char* channel_id,
              double start_ms, TunerSink* sink);
