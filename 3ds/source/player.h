#pragma once
#include <3ds.h>
#include <citro2d.h>
#include <stdbool.h>

typedef enum {
    PLAYER_IDLE,
    PLAYER_CONNECTING,
    PLAYER_BUFFERING,
    PLAYER_PLAYING,
    PLAYER_ERROR,
} PlayerState;

#define MAX_CARDS 16

typedef struct {
    char title[200];
    char year[16];
    char type[32];        // "video", "ad", "channel-break", "up-next", ...
    u32  dur_ms;
    char dial[8];
    char channel[64];
    u32  color;           // ABGR for citro2d
    u32  start_pts;       // stream clock when this program began
    char archive_id[200]; // archive.org identifier of the tape (direct mode), for reactions
    double seek_start;    // seconds into the tape when this program began
    char video_key[220];  // spelunkr.tv's id for the tape (reactions)
    double sched_ms;      // spelunkr schedule time (Unix ms) at start_pts
    char tape_url[700];         // the tape's archive.org address (captions)
    u32  into_ms;         // how far into the program (ms) it already was at start_pts (0 = from its start)
} ProgramInfo;

typedef struct {
    u32  start_ms, end_ms; // relative to the start of the break
    char text[240];
} Card;

typedef struct {
    bool active;
    u32  start_pts;
    u32  offset_ms;        // how far into the break we tuned in
    int  count;
    Card cards[MAX_CARDS];
} CardSet;

// Once, after gfx/C3D/ndsp init. False if the hardware H.264 decoder is
// unavailable (i.e. not a New 3DS).
bool player_init(void);
void player_exit(void);

// Direct mode (no server): scheduler scripts, CA bundle and cache folder.
void player_set_direct(const char* engine_js, const char* glue_js, const char* ca_path, const char* cache_dir);

void player_tune(const char* host, int port, const char* channel_id);   // companion server
void player_tune_direct(const char* channel_id);                         // straight to Spelunkr + archive.org
void player_stop(void);
// Runs fn(arg) on the background writer thread (card writes). 0 if it can't (run it yourself).
int player_run_later(void (*fn)(void*), void* arg);

void player_update(void);              // once per frame

PlayerState player_state(void);
const char* player_message(void);
u32 player_clock_ms(void);
bool player_has_video(void);
C2D_Image player_frame(void);
// Where and how much to scale the frame so it fits the 400x240 top screen.
void player_frame_geom(float* x, float* y, float* sx, float* sy);
// True while tuning/buffering (background work should back off).
bool player_busy(void);
// True when background downloads won't hurt playback (idle, or >20 s buffered).
bool player_network_free(void);
// Display-order sorting of B-frame video (on by default; toggle to compare).
void player_set_sorting(bool on);
bool player_sorting(u32* resorted_last_5s);
// Software volume boost applied to decoded audio (0.5x - 4x, default 2x).
void player_set_volume(float gain);
float player_volume(void);
// Audio/video sync nudge in ms (+ shows video earlier), -300..300.
void player_set_av_offset(int ms);
void player_set_hd_slideshow(bool on);    // HD tapes that only fit as stills: false = sound only
void player_set_auto_volume(bool on);
void player_set_paused(bool paused);       // pause/resume what's playing (live: falls behind while paused)
bool player_paused(void);
bool player_rebuffering(void);             // stalled after playback had started (not the first tune)
u32  player_buffering_ms(void);            // how long the current buffering has lasted
s64  player_live_lag_ms(double now_unix_ms);
void player_set_two_connections(int extra); // extra download connections (0-2): tape reads split across them
void player_hold(bool hold);               // park video work during HOME / sleep
void player_decoder_off(void);             // fully stop the hardware decoder (before HOME)
void player_defer_decoder(void);           // call before player_init: decoder starts with the first video
const char* player_notice(void);           // a short notice for the viewer right now (slow server...), or NULL
bool player_slideshow(void);
void player_note_wake(void);
const char* player_sound_only(void);        // why it's sound only right now, or NULL
float player_audio_level(void);             // current sound level (for silent tapes)                // the console just woke up: next tune starts further ahead               // showing a keyframe slideshow because the server is too slow
bool player_decoder_used(void);            // has the decoder run this session?
int player_av_offset(void);
// Live stream stats for the NOW tab: download speed (KB/s), tape size, buffer.
void player_stats(double* kbs, u16* w, u16* h, bool* video_ok, u32* buffered_ms);
// Decoder health over the last 5 s: frames decoded/shown per second, frames
// decoded too late to show, and average time per frame in the hardware decoder.
void player_video_stats(float* decoded_fps, float* shown_fps, u32* late, float* decoder_ms);
// Smoothness over the last 5 s: longest gap between new frames on screen,
// uneven gaps, audio-clock jumps/freezes, and slowest main-loop frame.
void player_pace_stats(u32* gap_max, u32* hiccups, u32* clock_jumps, u32* clock_freezes, u32* loop_max);
const ProgramInfo* player_program(void);
const CardSet* player_cards(void);
