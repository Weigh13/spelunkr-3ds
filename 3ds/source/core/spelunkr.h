// Spelunkr data client: lineup, cached schedule files, and the site's scheduler.
#pragma once
#include <stdint.h>
#include "engine.h"
#include "http.h"

#define SPK_MAX_CHANNELS 64
#define SPK_MAX_CARDS    16

typedef struct {
    char id[48], dial[8], name[64], color[12], description[300];
} SpkChannel;

// What to play right now on a channel (parsed from the scheduler).
typedef struct {
    char   type[24];             // video, ad, channel-break, up-next, ...
    char   title[200], year[16], next_title[200];
    char   url[600];             // archive.org MP4 (video/ad), "" otherwise
    char   archive_id[200];      // set when url must be looked up via metadata
    char   video_key[220];       // spelunkr.tv's id for this tape (reactions, comments)
    int    needs_lookup;
    double seek;                 // seconds into the file
    double start_ms, end_ms, offset;   // schedule position (Unix ms / seconds)
    char   audio_url[600];       // bump music for breaks
    double audio_seek;
    double moov_bytes;           // the tape's index size from the timetable (0 = unknown)
    char   audio_fallback[3][600];   // backup songs if the bump song ends early or fails
    int    nfallbacks;
    int    ncards;
    struct { uint32_t start, end; char text[240]; } cards[SPK_MAX_CARDS];
    SpkChannel channel;
} SpkTune;

typedef struct {
    char   title[200], year[16], type[24], next_title[200];
    double end_ms, next_start_ms;
} SpkGuideRow;

typedef struct Spelunkr Spelunkr;

// data_base: "https://data.spelunkr.tv/"; fallback_base: "https://spelunkr.tv/broadcast/".
// cache_dir: where immutable schedule files are kept (e.g. "sdmc:/3ds/spelunkr3ds/cache"), or NULL.
// local_ms: monotonic-ish local clock in ms (osGetTime on 3DS).
Spelunkr* spk_new(Http* http, Engine* engine, const char* data_base, const char* fallback_base,
                  const char* cache_dir, int64_t (*local_ms)(void));
void spk_free(Spelunkr* s);

int  spk_refresh_lineup(Spelunkr* s);                    // 0 on success
// Like spk_refresh_lineup, but uses the cached copy if it is younger than
// max_age_ms (skips a download on every channel change).
int  spk_load_lineup(Spelunkr* s, double max_age_ms);
int  spk_channel_count(const Spelunkr* s);
const SpkChannel* spk_channel(const Spelunkr* s, int i);

int  spk_load_channel(Spelunkr* s, const char* id);      // fetch/cache schedule files, build playlist
int  spk_channel_cached(Spelunkr* s, const char* id);    // 1 if its schedule files are already on the SD card
void spk_unload_channel(Spelunkr* s, const char* id);
int  spk_tune(Spelunkr* s, const char* id, double at_ms, SpkTune* out);
int  spk_guide_row(Spelunkr* s, const char* id, double at_ms, SpkGuideRow* out);

// Picks a playable file for items without a direct MP4 (archive.org metadata lookup).
int  spk_lookup_file(Spelunkr* s, SpkTune* t);

// Same file on archive.org's other storage server (not avoid_host). 0 on success.
int  spk_mirror_url(Spelunkr* s, const char* archive_id, const char* tape_url, const char* avoid_host, char* out, size_t n);

// Sends an anonymous reaction (laugh, skull, shocked, fire, question, sad,
// heart) for video_id at t_s seconds, exactly as spelunkr.tv does without a
// sign-in. Returns 0 on success.
int spk_send_reaction(Spelunkr* s, const char* video_id, double t_s, const char* emoji);

// For a dedicated reaction sender: look up the site's reaction service once
// (needs the scheduler engine), then post with any Http client, no engine.
int  spk_prime_reactions(Spelunkr* s, int force);        // 0 when ready
int  spk_reactions_ready(void);
// Returns the HTTP status; on 429 sets *retry_ms from the server's hint.
int  spk_post_reaction(Http* h, const char* video_id, double t_s, const char* emoji, int* retry_ms);

// Real Unix time in ms, corrected by the HTTP Date header of Spelunkr's servers.
double spk_now_ms(const Spelunkr* s);
void   spk_set_time(Spelunkr* s, double unix_ms);        // tests / manual override

const char* spk_error(const Spelunkr* s);
