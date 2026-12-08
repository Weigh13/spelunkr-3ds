// 3DS side of the SPELUNKR link (protocol: core/spklink.h): finds SPELUNKR on a PC or
// Switch on the same Wi-Fi, pairs with a code shown on the TV, then sends channel,
// volume, mute, pause and GO LIVE and follows the TV's channel. Its own thread.
#pragma once
#include <stdbool.h>

typedef enum { LINK_OFF, LINK_SEARCHING, LINK_CONNECTING, LINK_NEED_CODE, LINK_LINKED } LinkState;

void link_start(const char* client_name, const char* token, const char* last_ip);   // once, at start-up
void link_exit(void);
void link_enable(bool on);                  // Settings > APP > TV remote
LinkState link_state(void);
bool link_active(void);                     // linked: the 3DS is a remote, it doesn't play
const char* link_host_name(void);           // "" until found
void link_status(char* out, int n);         // short text for Settings / the top screen

bool link_code_wanted(void);                // true once per pairing request (the UI asks for the code)
void link_send_code(const char* code4);     // the 4 digits shown on the TV ("" = cancel)
bool link_take_saved(char* token, int tn, char* ip, int in);   // a new token / host address to save

void link_tune(const char* channel_id);
void link_cmd(const char* cmd, const char* arg);   // VOL +1, MUTE 1, PAUSE 0, LIVE (arg NULL)
bool link_take_channel(char* out, int n);   // the TV changed channel (from either side)
bool link_host_muted(void);
bool link_host_paused(void);
int  link_host_volume(void);                // 0-100, -1 unknown

// What the TV is showing (NOW), its options (OPTS) and its sets / rooms (VIEWS).
typedef struct {
    char chan_id[64], chan_name[64], title[160], year[16], archive_id[128], kind[8];
    long long start_ms, end_ms;                 // spelunkr schedule times (Unix ms), 0 = unknown
    unsigned seq;                               // goes up whenever NOW changes
} LinkNow;
bool link_now(LinkNow* out);                // false until the host has sent NOW
bool link_opt_captions(void);
int  link_opt_zoom(void);                   // x100 (100 = 1.0x), -1 unknown
bool link_opt_can_react(void);              // false in a break (or before OPTS)
#define LINK_MAX_VIEWS 24
int  link_views(char names[][40], int max, int* current);   // count (0 until VIEWS)
