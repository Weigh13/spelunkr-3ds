// SPELUNKR for New 3DS — cable TV, but weirder, in your pocket.
//
// Top screen: the live channel. Bottom screen: GUIDE / NOW / CHAT tabs.
// D-pad up/down surfs channels like a cable box.

#include <3ds.h>
#include <citro2d.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <math.h>
#include <unistd.h>   // gethostid (the console's IP; 0 = no network yet)
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <malloc.h>   // mallinfo (the heap figures in the log)
#include <3ds/allocator/mappable.h>

#include "net.h"
#include "player.h"
#include "core/spelunkr.h"
#include "core/log.h"
#include "core/http.h"
#include "core/muzak.h"
#include "core/update.h"
#include "screenshot.h"
#include "core/captions.h"
#include "link.h"
#include "react_atlas.h"

// ---- Memory split. libctru hands the "linear" heap - the memory the video decoder, its
// frame slots and the GPU use - at most 32 MB and gives everything else to malloc. In the
// New 3DS's 124 MB mode that left ~4 MB of linear memory free with ~88 MB of malloc heap
// mostly idle, so HD tapes had to shuffle frame slots aside to fit. In that mode linear
// now gets 40 MB (about 12 MB free) and malloc keeps the rest (~77 MB, still above the
// schedule engine's 64 MB cap). Any smaller mode (Old 3DS, or a New 3DS started in 64 MB
// mode) keeps libctru's own split, unchanged. This replaces libctru's weak
// __system_allocateHeaps (same steps, only the sizes differ).
#define BIG_MODE_MIN   (100u << 20)    // "124 MB mode": more than this is free at start
#define BIG_LINEAR     (40u << 20)
extern char* fake_heap_start;
extern char* fake_heap_end;
extern u32 __ctru_heap, __ctru_heap_size, __ctru_linear_heap, __ctru_linear_heap_size;
void __system_allocateHeaps(void) {
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
    s64 maxCommit = 0, currentCommit = 0;
    ResourceLimitType t = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &t, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &t, 1);
    svcCloseHandle(reslimit);
    u32 remaining = (u32)(maxCommit - currentCommit) & ~0xFFF;
    if (remaining > BIG_MODE_MIN) {
        __ctru_linear_heap_size = BIG_LINEAR;
        __ctru_heap_size = remaining - BIG_LINEAR;
    } else {                                           // libctru's own rule
        __ctru_linear_heap_size = (remaining / 2) & ~0xFFF;
        __ctru_heap_size = remaining - __ctru_linear_heap_size;
        if (__ctru_heap_size > (24u << 20)) {
            __ctru_heap_size = 24u << 20;
            __ctru_linear_heap_size = remaining - __ctru_heap_size;
            if (__ctru_linear_heap_size > (32u << 20)) {
                __ctru_linear_heap_size = 32u << 20;
                __ctru_heap_size = remaining - __ctru_linear_heap_size;
            }
        }
    }
    u32 area = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
    if (__ctru_heap_size > area) { __ctru_linear_heap_size += __ctru_heap_size - area; __ctru_heap_size = area; }
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE)))
        svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char*)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
static void log_mem(const char* when) {               // linear free + malloc heap in use, for the logs
    struct mallinfo mi = mallinfo();
    log_printf("mem: linear free %lu KB%s, heap %lu KB in use of %lu KB", (unsigned long)(linearSpaceFree() / 1024), when,
               (unsigned long)(mi.uordblks / 1024), (unsigned long)(__ctru_heap_size / 1024));
}

#ifndef BUILD_ID
#define BUILD_ID "dev"
#endif
#ifndef APP_VERSION
#define APP_VERSION "dev"     // from 3ds/VERSION (the Makefile stamps it)
#endif
#define CONFIG_DIR  "sdmc:/3ds/spelunkr3ds"
#define CACHE_DIR   CONFIG_DIR "/cache"
#define CA_PATH     "romfs:/cacert.pem"
#define DATA_BASE   "https://data.spelunkr.tv/"
#define SNAPSHOT_BASE "https://spelunkr.tv/broadcast/"
#define MAX_REACTIONS 5000   // per tape (400 was hit on 22% of tape loads - later reactions were dropped)
#define CONFIG_PATH CONFIG_DIR "/config.txt"
#define MAX_CHANNELS 64
#define MAX_CHAT 60
#define OSD_MS 4000

// Palette (spelunkr.tv's deep purple + amber)
#define COL_BG      C2D_Color32(0x1C, 0x0A, 0x57, 0xFF)
#define COL_PANEL   C2D_Color32(0x0B, 0x0F, 0x26, 0xFF)
#define COL_ROW     C2D_Color32(0x2A, 0x35, 0x80, 0xFF)
#define COL_ACCENT  C2D_Color32(0xFF, 0xD7, 0x40, 0xFF)
#define COL_TEXT    C2D_Color32(0xE8, 0xEA, 0xF0, 0xFF)
#define COL_DIM     C2D_Color32(0x88, 0x99, 0xCC, 0xFF)
#define COL_OSD     C2D_Color32(0x00, 0x00, 0x00, 0xB0)
#define COL_RED     C2D_Color32(0xD2, 0x50, 0x0C, 0xFF)

typedef struct {
    char id[48];
    char dial[8];
    char name[64];
    u32  color;
    char now[160];
    char year[16];
    u64  end_ms;
    char next[160];
    char desc[300];
    int  watching;        // live viewers (direct mode, from live.json)
    u64  next_at;         // when the next show starts (Unix ms, 0 = unknown)
} Channel;

typedef struct {
    u32  seq;
    char user[32];
    char text[300];
    char when[20];        // "9:41p" today, "Nov 20 9:41p" before (3DS local time)
} ChatMsg;

// ---------------------------------------------------------------------------
// Config

static char cfg_host[64] = "";
static int  cfg_port = 8080;
static char cfg_name[32] = "";
static char cfg_last[48] = "";
static float cfg_volume = 2.0f;     // software boost; many tapes are mastered quietly
static int   cfg_bottom = 0;        // bottom screen: 0 on, 1 dim, 2 auto-off (wakes on touch)
static int   cfg_top = 0;           // top brightness 1-5, 0 = leave the system setting
static int   cfg_autovol = 1;       // lift quiet tapes automatically
static int   cfg_muzak = 1;         // waiting-room music: 0 off, 1 jazz, 2 chiptune, 3 elevator
static int   cfg_static = 1;        // TV-static layer under the music
static int   cfg_mzvol = 5;         // music volume 1-10
static int   cfg_sfx = 1;           // button clicks, dial notches, channel-flip sound
static int   cfg_reacts = 1;        // show reactions floating over the picture
static int   cfg_vcrfont = 0;       // 1 = VCR-style fonts, 0 = the system font (the default)
static int   cfg_captions = 0;      // captions from the tape's archive.org subtitle file (when it has one)
static int   cfg_hdslides = 1;      // HD tapes that only fit as stills: show them (1) or sound only (0)
static int   cfg_leds = 1;          // status lights (power + Wi-Fi): 1 as normal, 0 off while SPELUNKR runs
// The top screen runs in its 800x240 mode (New 3DS / New 2DS XL): every top-screen
// drawing keeps its 400x240 layout, stretched 2x across by the view transform, so the
// GPU samples the tape at 800 points per line - twice the detail of a 640-wide tape
// squeezed into 400. (The 3D slider isn't used, which this mode needs.)
static bool top_wide;
// citro2d keeps the 400x240 projection on an 800-wide top target, so the layout
// needs no extra scaling: the GPU just rasterizes it at twice the horizontal detail.
static void scene_top(C3D_RenderTarget* t) { C2D_SceneBegin(t); C2D_ViewReset(); }
static void scene_bot(C3D_RenderTarget* t) { C2D_SceneBegin(t); C2D_ViewReset(); }
static int   cfg_link = 0;          // TV remote: this 3DS controls SPELUNKR on a PC / Switch (link.c)
static char  cfg_link_tok[48] = ""; // the host's pairing token (no code next time)
static char  cfg_link_ip[40] = "";  // ...and where it was
static int   cfg_dialtip = 0;       // the dial's "how groups work" tip has been seen
static char  cfg_favs[800] = ",";   // favorite channels ",id,id,"
static int   cfg_remote = 0;        // REMOTE tab look: 0 remote control, 1 rotary dial
static int   cfg_tips = 0;          // first-launch tips shown (version)
static int   cfg_bright = -1;       // top brightness: -1 system, 0..4 = backlight 5..1, 5..8 = backlight 1 + dim 1..4
static int   cfg_sleep_min = 0;     // sleep timer choice (not saved)
static u64   sleep_at;              // when the sleep timer ends (0 = off)
static char  prev_id[48];           // the channel before this one (B flips back)
static bool  sleep_ended;           // the sleep timer stopped playback
static bool  screens_dark;          // ...and turned both backlights off (any button or touch lights them again)
static int   guide_view;            // 0 = what's on now, 1 = what's next
static int   now_sel = -1;          // NOW tab: channel being previewed with Up/Down (-1 = the one playing)
static int   cfg_autoscroll = 0;    // guide rolls by on its own, like the old cable guide channel
static volatile int chat_prefetch;  // load the new channel's chat once its video is playing
static u8    batt_lvl = 5, batt_chg;
static bool  muted;
static int   cfg_stvol = 10;        // static volume 1-10 (when TV static is on)
static int   cfg_dual = 2;          // extra download connections: 0-2 (1-3 total). Each 3DS connection carries only
                                    // ~48 KB in flight, so speed adds up: 146 / 288 / 425 KB/s measured at 150 KB/s each

static u32   orig_bri_top, orig_bri_bot;
static bool  bottom_lit = true;
static u64   last_input;
static int   cfg_av_offset = 0;     // A/V sync nudge in ms (+ = video earlier)
static volatile u64 save_at;       // deferred config save - done by the worker (no SD writes on the screen thread)
// The log writes to the SD card from its own low-priority thread: writing each line
// from the screen thread froze the picture whenever the card was busy (~0.5-3 s).
static LightLock log_lk;
static void log_lock_fn(void) { LightLock_Lock(&log_lk); }
static void log_unlock_fn(void) { LightLock_Unlock(&log_lk); }
static Thread log_thread;
static volatile bool log_quit;
static void log_thread_main(void* arg) {
    (void)arg;
    while (!log_quit) { svcSleepThread(500 * 1000000LL); log_pump(); }
}
static int  cfg_mode = -1;          // 0 = direct (no server), 1 = companion server, -1 = not chosen yet

static char* slurp_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    char* b = n > 0 ? malloc((size_t)n + 1) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    if (b) b[n] = 0;
    fclose(f);
    return b;
}

// kid mode settings (used by config load/save; the UI is further down)
static int  cfg_kids = 0;
static char cfg_kidpin[8] = "";
static char cfg_kidlist[1600] = "";     // ",id,id,"
static int  cfg_stats;                  // STATS tab switched on
typedef struct { char id[48], dial[8], name[48]; } ChanLite;
static ChanLite all_ch[MAX_CHANNELS];   // the full lineup (for the picker, even in kid mode)
static int all_n;
static volatile int guide_rebuild;      // re-filter the guide now
static char tuned_id[48];               // what's tuned, by id (guide positions shift in kid mode)
static bool is_fav(const char* id) {            // favourites retired (profiles + hidden channels instead)
    (void)id; return false;
}
static void toggle_fav(const char* id) {
    char k[56]; snprintf(k, sizeof(k), ",%s,", id);
    char* at = strstr(cfg_favs, k);
    if (at) memmove(at, at + strlen(k) - 1, strlen(at + strlen(k) - 1) + 1);       // remove ",id"
    else if (strlen(cfg_favs) + strlen(id) + 2 < sizeof(cfg_favs)) { strcat(cfg_favs, id); strcat(cfg_favs, ","); }
}

// ---- Favorite shows (the same rules as the Switch / PC app's favorites.c). Starring a
// programme stars its show: "Star Trek: The Next Generation: The High Ground" stars "Star
// Trek: The Next Generation", so every episode on any channel counts. favorites.txt.
#define FAV_MAX 64
#define FAV_FILE CONFIG_DIR "/favorites.txt"
static char favs[FAV_MAX][120];
static int nfav;
static void fav_save(void) {
    FILE* f = fopen(FAV_FILE, "w");
    if (!f) return;
    for (int i = 0; i < nfav; i++) fprintf(f, "%s\n", favs[i]);
    fclose(f);
}
static void fav_init(void) {
    nfav = 0;
    FILE* f = fopen(FAV_FILE, "r");
    if (!f) return;
    char line[200];
    while (nfav < FAV_MAX && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (line[0]) snprintf(favs[nfav++], sizeof(favs[0]), "%s", line);
    }
    fclose(f);
}
// Show name: everything before the last ": " (episode titles come after it), else the whole title.
static const char* fav_show_of(const char* title, char* out, int n) {
    snprintf(out, (size_t)n, "%s", title ? title : "");
    char* c = NULL;
    for (char* p = out; (p = strstr(p, ": ")); p += 2) c = p;
    if (c && c > out) *c = 0;
    return out;
}
static bool fav_same(const char* a, const char* b) {
    for (; *a && *b; a++, b++) if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    return !*a && !*b;
}
static int fav_find(const char* title) {
    char show[120]; fav_show_of(title, show, sizeof(show));
    if (!show[0]) return -1;
    for (int i = 0; i < nfav; i++) {
        if (fav_same(favs[i], show)) return i;
        size_t k = strlen(favs[i]);                    // a starred show also matches its longer episode titles
        if (k && !strncasecmp(title, favs[i], k) && title[k] == ':') return i;
    }
    return -1;
}
static bool fav_is(const char* title) { return title && title[0] && fav_find(title) >= 0; }
static int fav_count(void) { return nfav; }
static void fav_remove(int i) {
    if (i < 0 || i >= nfav) return;
    memmove(favs[i], favs[i + 1], (size_t)(nfav - i - 1) * sizeof(favs[0]));
    nfav--;
    fav_save();
}
static bool fav_toggle(const char* title) {          // returns the new state
    int i = fav_find(title);
    if (i >= 0) { fav_remove(i); return false; }
    if (nfav >= FAV_MAX || !title || !title[0]) return false;
    fav_show_of(title, favs[nfav], sizeof(favs[0]));
    nfav++;
    fav_save();
    return true;
}
// Profiles: each has its own channel list. A normal profile lists the channels it
// HIDES (new channels just appear); a kid profile lists the channels it ALLOWS (new
// ones don't, until a grown-up adds them) and needs the PIN to switch away or edit.
#define MAX_PROFILES 4
typedef struct { char name[16]; int kid; char list[1600]; char favch[800]; } UserProfile;   // favch: favorite channels ",id,id,"
static UserProfile profiles[MAX_PROFILES] = { { "Main", 0, ",", "," } };
static int prof_n = 1, prof_cur = 0;
static bool listed_in(const UserProfile* p, const char* id) {
    char k[56]; snprintf(k, sizeof(k), ",%s,", id);
    return strstr(p->list, k) != NULL;
}
static bool channel_visible(const char* id) {
    const UserProfile* p = &profiles[prof_cur];
    return p->kid ? listed_in(p, id) : !listed_in(p, id);
}
static void list_set(UserProfile* p, const char* id, bool in) {          // add / remove ",id" in the profile's list
    char k[56]; snprintf(k, sizeof(k), ",%s,", id);
    char* at = strstr(p->list, k);
    if (in && !at && strlen(p->list) + strlen(id) + 2 < sizeof(p->list)) { if (!p->list[0]) strcpy(p->list, ","); strcat(p->list, id); strcat(p->list, ","); }
    if (!in && at) memmove(at, at + strlen(k) - 1, strlen(at + strlen(k) - 1) + 1);
}
static bool chan_fav(const char* id) {                  // a favorite channel of this profile (a star in the guide)
    char k[56]; snprintf(k, sizeof(k), ",%s,", id);
    return strstr(profiles[prof_cur].favch, k) != NULL;
}
static bool chan_fav_toggle(const char* id) {           // returns the new state
    UserProfile* p = &profiles[prof_cur];
    char k[56]; snprintf(k, sizeof(k), ",%s,", id);
    char* at = strstr(p->favch, k);
    if (at) { memmove(at, at + strlen(k) - 1, strlen(at + strlen(k) - 1) + 1); return false; }
    if (strlen(p->favch) + strlen(id) + 2 >= sizeof(p->favch)) return false;
    if (!p->favch[0]) strcpy(p->favch, ",");
    strcat(p->favch, id); strcat(p->favch, ",");
    return true;
}
static bool kid_allowed(const char* id) {
    return channel_visible(id);
}
static bool kid_allowed_old(const char* id) {           // (pre-profiles kid mode, unused)
    if (!cfg_kids) return true;
    char k[56];
    snprintf(k, sizeof(k), ",%s,", id);
    return strstr(cfg_kidlist, k) != NULL;
}
// Picture/sound sync nudges, remembered per tape (spelunkr's tape key), never
// carried over to other channels or tapes.
#define SYNC_FILE CONFIG_DIR "/sync.txt"
#define SYNC_MAX 200
static struct { char key[220]; int ms; float zoom; } sync_tab[SYNC_MAX];   // per tape: sync nudge + zoom
static int sync_n;
static void sync_load(void) {
    FILE* f = fopen(SYNC_FILE, "r");
    if (!f) return;
    char line[260];
    while (sync_n < SYNC_MAX && fgets(line, sizeof(line), f)) {
        // "key<TAB>ms" (older files) or "key<TAB>ms<TAB>zoom"
        char* t1 = strchr(line, '\t');
        if (!t1) continue;
        *t1 = 0;
        char* t2 = strchr(t1 + 1, '\t');
        snprintf(sync_tab[sync_n].key, sizeof(sync_tab[sync_n].key), "%s", line);
        sync_tab[sync_n].ms = atoi(t1 + 1);
        sync_tab[sync_n].zoom = t2 ? (float)atof(t2 + 1) : 1.0f;
        if (sync_tab[sync_n].zoom < 1.0f || sync_tab[sync_n].zoom > 2.0f) sync_tab[sync_n].zoom = 1.0f;
        sync_n++;
    }
    fclose(f);
}
static void sync_save(void) {
    FILE* f = fopen(SYNC_FILE, "w");
    if (!f) return;
    for (int i = 0; i < sync_n; i++)
        if (sync_tab[i].ms || sync_tab[i].zoom > 1.001f) fprintf(f, "%s\t%d\t%.3f\n", sync_tab[i].key, sync_tab[i].ms, sync_tab[i].zoom);
    fclose(f);
}
static int sync_get(const char* key) {
    for (int i = 0; i < sync_n; i++) if (!strcmp(sync_tab[i].key, key)) return sync_tab[i].ms;
    return 0;
}
static int sync_slot(const char* key) {                 // the tape's entry, created if needed
    if (!key[0]) return -1;
    for (int i = 0; i < sync_n; i++) if (!strcmp(sync_tab[i].key, key)) return i;
    if (sync_n == SYNC_MAX) { memmove(sync_tab, sync_tab + 1, sizeof(sync_tab[0]) * (SYNC_MAX - 1)); sync_n--; }   // forget the oldest
    snprintf(sync_tab[sync_n].key, sizeof(sync_tab[sync_n].key), "%s", key);
    sync_tab[sync_n].ms = 0; sync_tab[sync_n].zoom = 1.0f;
    return sync_n++;
}
static void sync_set(const char* key, int ms) { int i = sync_slot(key); if (i >= 0) sync_tab[i].ms = ms; }
static float zoom_get(const char* key) {
    for (int i = 0; i < sync_n; i++) if (!strcmp(sync_tab[i].key, key)) return sync_tab[i].zoom;
    return 1.0f;
}
static void zoom_set(const char* key, float z) { int i = sync_slot(key); if (i >= 0) sync_tab[i].zoom = z; }
static float cur_zoom = 1.0f;                // zoom of the tape on now (circle pad up/down)
static u64 zoom_osd_until;

static void config_load(void) {
    FILE* f = fopen(CONFIG_PATH, "r");
    if (!f) return;
    static char line[2048];                           // (was 160: long channel lists got cut short on load)
    bool saw_profiles = false;
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "server=", 7)) {
            char* colon = strrchr(line + 7, ':');
            if (colon) { *colon = 0; cfg_port = atoi(colon + 1); }
            snprintf(cfg_host, sizeof(cfg_host), "%s", line + 7);
        } else if (!strncmp(line, "name=", 5)) snprintf(cfg_name, sizeof(cfg_name), "%s", line + 5);
        else if (!strncmp(line, "last=", 5)) snprintf(cfg_last, sizeof(cfg_last), "%s", line + 5);
        else if (!strncmp(line, "mode=", 5)) cfg_mode = !strcmp(line + 5, "server") ? 1 : 0;
        else if (!strncmp(line, "volume=", 7)) cfg_volume = (float)atof(line + 7);
        else if (!strncmp(line, "avsync=", 7)) cfg_av_offset = atoi(line + 7);
        else if (!strncmp(line, "bottom=", 7)) cfg_bottom = atoi(line + 7);
        else if (!strncmp(line, "top=", 4)) cfg_top = atoi(line + 4);
        else if (!strncmp(line, "autovol=", 8)) cfg_autovol = atoi(line + 8);
        else if (!strncmp(line, "muzak=", 6)) cfg_muzak = atoi(line + 6);
        else if (!strncmp(line, "static=", 7)) cfg_static = atoi(line + 7);
        else if (!strncmp(line, "mzvol=", 6)) cfg_mzvol = atoi(line + 6);
        else if (!strncmp(line, "favs=", 5)) snprintf(cfg_favs, sizeof(cfg_favs), "%s", line + 5);
        else if (!strncmp(line, "remote=", 7)) cfg_remote = atoi(line + 7);
        else if (!strncmp(line, "tips=", 5)) cfg_tips = atoi(line + 5);
        else if (!strncmp(line, "bright=", 7)) cfg_bright = atoi(line + 7);
        else if (!strncmp(line, "sfx=", 4)) cfg_sfx = atoi(line + 4);
        else if (!strncmp(line, "reacts=", 7)) cfg_reacts = atoi(line + 7);
        else if (!strncmp(line, "vcrfont2=", 9)) cfg_vcrfont = atoi(line + 9);   // (new name: Classic became the default)
        else if (!strncmp(line, "caps=", 5)) cfg_captions = atoi(line + 5);
        else if (!strncmp(line, "hdslides=", 9)) cfg_hdslides = atoi(line + 9);
        else if (!strncmp(line, "leds=", 5)) cfg_leds = atoi(line + 5);
        else if (!strncmp(line, "link=", 5)) cfg_link = atoi(line + 5);
        else if (!strncmp(line, "linktok=", 8)) snprintf(cfg_link_tok, sizeof(cfg_link_tok), "%s", line + 8);
        else if (!strncmp(line, "linkip=", 7)) snprintf(cfg_link_ip, sizeof(cfg_link_ip), "%s", line + 7);
        else if (!strncmp(line, "dialtip2=", 9)) cfg_dialtip = atoi(line + 9);   // (new name: show the fixed tip once more)
        else if (!strncmp(line, "autoscroll=", 11)) cfg_autoscroll = atoi(line + 11);
        else if (!strncmp(line, "stvol=", 6)) cfg_stvol = atoi(line + 6);
        else if (!strncmp(line, "stats=", 6)) cfg_stats = atoi(line + 6);
        else if (!strncmp(line, "conns=", 6)) { int c = atoi(line + 6); cfg_dual = c < 1 ? 0 : c > 3 ? 2 : c - 1; }
        else if (!strncmp(line, "kids=", 5)) cfg_kids = atoi(line + 5);
        else if (!strncmp(line, "kidpin=", 7)) snprintf(cfg_kidpin, sizeof(cfg_kidpin), "%.4s", line + 7);
        else if (!strncmp(line, "kidlist=", 8)) snprintf(cfg_kidlist, sizeof(cfg_kidlist), "%s", line + 8);
        else if (!strncmp(line, "prof_n=", 7)) { prof_n = atoi(line + 7); if (prof_n < 1) prof_n = 1; if (prof_n > MAX_PROFILES) prof_n = MAX_PROFILES; saw_profiles = true; }
        else if (!strncmp(line, "prof_cur=", 9)) prof_cur = atoi(line + 9);
        else if (!strncmp(line, "favch", 5) && line[5] >= '0' && line[5] < '0' + MAX_PROFILES && line[6] == '=')
            snprintf(profiles[line[5] - '0'].favch, sizeof(profiles[0].favch), "%s", line + 7);
        else if (!strncmp(line, "prof", 4) && line[4] >= '0' && line[4] < '0' + MAX_PROFILES && line[5] == '=') {
            UserProfile* pr = &profiles[line[4] - '0'];
            char* a = line + 6; char* b1 = strchr(a, '|'); char* b2 = b1 ? strchr(b1 + 1, '|') : NULL;
            if (b1 && b2) { *b1 = 0; *b2 = 0; pr->kid = atoi(a); snprintf(pr->name, sizeof(pr->name), "%s", b1 + 1); snprintf(pr->list, sizeof(pr->list), "%s", b2 + 1); }
        }
    }
    fclose(f);
    if (!saw_profiles && strlen(cfg_kidlist) > 2) {   // the old kid mode becomes a "Kids" profile
        prof_n = 2;
        snprintf(profiles[1].name, sizeof(profiles[1].name), "Kids");
        profiles[1].kid = 1;
        snprintf(profiles[1].list, sizeof(profiles[1].list), "%s", cfg_kidlist);
        prof_cur = cfg_kids ? 1 : 0;
    }
    if (prof_cur < 0 || prof_cur >= prof_n) prof_cur = 0;
}

static void config_save(void) {
    mkdir("sdmc:/3ds", 0777);
    mkdir(CONFIG_DIR, 0777);
    FILE* f = fopen(CONFIG_PATH, "w");
    if (!f) return;
    fprintf(f, "server=%s:%d\nname=%s\nlast=%s\nmode=%s\nvolume=%.2f\navsync=%d\nbottom=%d\ntop=%d\nautovol=%d\nmuzak=%d\nstatic=%d\nstats=%d\nconns=%d\nkids=%d\nkidpin=%s\nkidlist=%s\nmzvol=%d\nstvol=%d\nfavs=%s\nremote=%d\ntips=%d\nbright=%d\nsfx=%d\nautoscroll=%d\n", cfg_host, cfg_port, cfg_name, cfg_last, cfg_mode == 1 ? "server" : "direct", cfg_volume, cfg_av_offset, cfg_bottom, cfg_top, cfg_autovol, cfg_muzak, cfg_static, cfg_stats, cfg_dual + 1, cfg_kids, cfg_kidpin, cfg_kidlist, cfg_mzvol, cfg_stvol, cfg_favs, cfg_remote, cfg_tips, cfg_bright, cfg_sfx, cfg_autoscroll);
    fprintf(f, "prof_n=%d\nprof_cur=%d\nreacts=%d\ndialtip2=%d\nvcrfont2=%d\ncaps=%d\nhdslides=%d\nlink=%d\nlinktok=%s\nlinkip=%s\nleds=%d\n", prof_n, prof_cur, cfg_reacts, cfg_dialtip, cfg_vcrfont, cfg_captions, cfg_hdslides, cfg_link, cfg_link_tok, cfg_link_ip, cfg_leds);
    for (int i = 0; i < prof_n; i++) fprintf(f, "prof%d=%d|%s|%s\n", i, profiles[i].kid, profiles[i].name, profiles[i].list);
    for (int i = 0; i < prof_n; i++) if (strlen(profiles[i].favch) > 1) fprintf(f, "favch%d=%s\n", i, profiles[i].favch);
    fclose(f);
}

static bool keyboard(const char* hint, const char* initial, char* out, size_t outlen, int maxlen) {
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, maxlen);
    swkbdSetHintText(&kb, hint);
    if (initial && *initial) swkbdSetInitialText(&kb, initial);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    return swkbdInputText(&kb, out, outlen) == SWKBD_BUTTON_CONFIRM;
}

static bool ask_server(void) {
    char buf[80], init[80];
    snprintf(init, sizeof(init), "%s:%d", cfg_host[0] ? cfg_host : "192.168.1.100", cfg_port);
    if (!keyboard("Server address, e.g. 192.168.1.10:8080", init, buf, sizeof(buf), 64)) return false;
    char* colon = strrchr(buf, ':');
    if (colon) { *colon = 0; cfg_port = atoi(colon + 1); } else cfg_port = 8080;
    snprintf(cfg_host, sizeof(cfg_host), "%s", buf);
    config_save();
    return true;
}

// ---------------------------------------------------------------------------
// Background worker: guide + chat over HTTP, so the UI never blocks.

static LightLock dlock;
// TV remote: facts about what the TV is showing (worker fills them, the top screen shows them).
static char fact_key[200], fact_desc[160], fact_text[700], fact_src[24];
static volatile int app_quit;
static Thread react_thread;
static volatile int bg_pause, worker_idle, react_idle;   // background threads step aside for the HOME Menu
static int diag_home;                                    // launched holding L: HOME allowed, decoder not started
static volatile int react_reprime;
static volatile int guide_focus = 0;  // row the user is looking at: the guide fills in around it first
static char cur_tape_key[220];        // spelunkr key of the tape on screen (worker fetches its reactions)
static char cur_tape_url[700];         // archive.org address of the tape on screen (captions)
// Captions for the tape on screen: the worker fetches them, draw_top reads them (under cap_lock).
static LightLock cap_lock;
static Caps cap_set;
static char cap_for[700];              // the tape cap_set belongs to
static char cap_status[80];            // what was found for cap_for (Stats tab)
static volatile int guide_dirty;      // guide changed: save a snapshot for an instant start next time
static volatile int chat_open;        // CHAT tab visible: poll the tuned channel's room
static volatile int chat_tuned = -1;  // channel the chat should follow
static volatile int chat_refresh;     // poll now (tab opened / channel changed)
static char* js_rooms_src;            // romfs:/chat-rooms.json
static char chat_status[96] = "";
static u64 chat_updated;
static int chat_scroll;
static const char* REACT_IDS[7];
// Reactions waiting to be sent by the worker (tiny requests, sent right away).
typedef struct { char video[220]; double t; int emoji; } PendingReaction;
static PendingReaction react_q[16];
static volatile int react_n;
static u64 react_last;          // tap guard (the sender spaces posts for the site's limit)
static int react_flash = -1;    // button highlight after a tap
static u64 react_flash_until;       // also cancels the guide worker's downloads / JS on exit
static Thread worker_thread;

static Channel guide[MAX_CHANNELS];
static int guide_n;
static u64 guide_server_ms, guide_fetched_at;
static volatile bool guide_loaded, guide_failed, want_guide;

static ChatMsg chat[MAX_CHAT];
static int chat_n;
static u32 chat_since;
static char chat_chan[48];
static volatile bool chat_enabled;
static char post_text[300];
static volatile bool post_pending;

static char* field(char** cursor) {
    char* s = *cursor;
    if (!s) return "";
    char* t = strchr(s, '\t');
    if (t) { *t = 0; *cursor = t + 1; } else *cursor = NULL;
    return s;
}

static void unescape_copy(char* dst, size_t n, const char* src) {
    size_t w = 0;
    for (size_t r = 0; src[r] && w + 1 < n; r++) {
        if (src[r] == '\\' && src[r + 1] == 'n') { dst[w++] = ' '; r++; }
        else dst[w++] = src[r];
    }
    dst[w] = 0;
}

static u32 hex_color(const char* hex) {
    unsigned v = 0x2A3580;
    if (hex[0] == '#') sscanf(hex + 1, "%6x", &v);
    return C2D_Color32((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF, 0xFF);
}

static void fetch_guide(void) {
    char* body = NULL;
    if (net_request(cfg_host, cfg_port, "GET", "/3ds/guide", NULL, &body) < 0 || strncmp(body, "SPELUNKR3DS", 11)) {
        free(body);
        guide_failed = true;
        return;
    }
    static Channel tmp[MAX_CHANNELS];
    int n = 0;
    u64 server_ms = 0;
    char* save = NULL;
    for (char* line = strtok_r(body, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char* c = line;
        if (!strncmp(line, "SPELUNKR3DS", 11)) {
            field(&c); field(&c);
            server_ms = strtoull(field(&c), NULL, 10);
            continue;
        }
        if (n >= MAX_CHANNELS) break;
        Channel* ch = &tmp[n];
        memset(ch, 0, sizeof(*ch));
        snprintf(ch->id, sizeof(ch->id), "%s", field(&c));
        snprintf(ch->dial, sizeof(ch->dial), "%s", field(&c));
        unescape_copy(ch->name, sizeof(ch->name), field(&c));
        ch->color = hex_color(field(&c));
        unescape_copy(ch->now, sizeof(ch->now), field(&c));
        snprintf(ch->year, sizeof(ch->year), "%s", field(&c));
        ch->end_ms = strtoull(field(&c), NULL, 10);
        unescape_copy(ch->next, sizeof(ch->next), field(&c));
        unescape_copy(ch->desc, sizeof(ch->desc), field(&c));
        if (ch->id[0]) n++;
    }
    free(body);

    LightLock_Lock(&dlock);
    memcpy(guide, tmp, sizeof(Channel) * n);
    guide_n = n;
    guide_server_ms = server_ms;
    guide_fetched_at = osGetTime();
    guide_loaded = n > 0;
    guide_failed = n == 0;
    LightLock_Unlock(&dlock);
}

static void fetch_chat(void) {
    char path[128], chan[48];
    LightLock_Lock(&dlock);
    snprintf(chan, sizeof(chan), "%s", chat_chan);
    snprintf(path, sizeof(path), "/3ds/chat/%s?since=%lu", chan, (unsigned long)chat_since);
    LightLock_Unlock(&dlock);
    if (!chan[0]) return;

    char* body = NULL;
    if (net_request(cfg_host, cfg_port, "GET", path, NULL, &body) < 0) { free(body); return; }

    LightLock_Lock(&dlock);
    if (strcmp(chan, chat_chan) == 0) { // channel didn't change mid-request
        char* save = NULL;
        for (char* line = strtok_r(body, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            char* c = line;
            u32 seq = strtoul(field(&c), NULL, 10);
            if (seq <= chat_since) continue;
            if (chat_n == MAX_CHAT) { memmove(chat, chat + 1, sizeof(ChatMsg) * (MAX_CHAT - 1)); chat_n--; }
            ChatMsg* m = &chat[chat_n++];
            m->seq = seq;
            unescape_copy(m->user, sizeof(m->user), field(&c));
            unescape_copy(m->text, sizeof(m->text), field(&c));
            chat_since = seq;
        }
    }
    LightLock_Unlock(&dlock);
    free(body);
}

static void post_chat(void) {
    char path[128], body[340];
    LightLock_Lock(&dlock);
    snprintf(path, sizeof(path), "/3ds/chat/%s", chat_chan);
    snprintf(body, sizeof(body), "%s\n%s", cfg_name, post_text);
    post_pending = false;
    LightLock_Unlock(&dlock);
    char* out = NULL;
    net_request(cfg_host, cfg_port, "POST", path, body, &out);
    free(out);
}

// ---------------------------------------------------------------------------
// Direct mode: the guide comes straight from Spelunkr (own QuickJS engine;
// engines are single-threaded, so this thread has its own).

static char* js_engine_src;
static char* js_glue_src;

// Reactions on the current tape, shown as they come up. Compact: the tape key is
// kept once for the whole set (reactions_key), not per reaction.
typedef struct { float t; char emoji[12]; } Reaction;
static char reactions_key[220];
static Reaction reactions[MAX_REACTIONS];
static int reaction_n;

static int64_t unix_ms_local(void) { return (int64_t)osGetTime() - 2208988800000LL; }

static void apply_lines(char* lines, int kind) {   // kind 0 = live counts, 1 = reactions
    if (!lines) return;
    LightLock_Lock(&dlock);
    if (kind == 1) reaction_n = 0;
    char* save = NULL;
    for (char* l = strtok_r(lines, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char* c = l;
        if (kind == 0) {
            char* id = field(&c); int n = atoi(field(&c));
            for (int i = 0; i < guide_n; i++) if (!strcmp(guide[i].id, id)) guide[i].watching = n;
        } else if (reaction_n < MAX_REACTIONS) {
            char vid[220];
            unescape_copy(vid, sizeof(vid), field(&c));
            if (strcmp(vid, cur_tape_key)) continue;
            snprintf(reactions_key, sizeof(reactions_key), "%s", vid);
            Reaction* r = &reactions[reaction_n++];
            r->t = (float)atof(field(&c));
            unescape_copy(r->emoji, sizeof(r->emoji), field(&c));
        }
    }
    LightLock_Unlock(&dlock);
}

static void fetch_feed(Http* h, Engine* e, const char* name, const char* fn, int kind) {
    char url[200], *body = NULL;
    size_t len;
    snprintf(url, sizeof(url), "%s%s", DATA_BASE, name);
    if (http_get(h, url, &body, &len, 1u << 20) == 200) {
        char* lines = engine_call(e, fn, "s", body);
        apply_lines(lines, kind);
        free(lines);
    }
    free(body);
}

// Refreshes the stale guide row nearest to where the user is looking.
// cached_only: only channels whose schedule files are already on the SD card.
// Last guide, saved to the SD card, so the next launch shows it instantly.
#define GUIDE_SNAP CONFIG_DIR "/guide.txt"
static void guide_save(void) {
    // Copy the guide under the lock (microseconds), then write the copy with the
    // lock released: the SD write takes ~0.5 s, and holding the lock through it
    // froze the screen every ~30 s (the picture hung, audio could run dry).
    static Channel snap[MAX_CHANNELS];
    LightLock_Lock(&dlock);
    int n = guide_n;
    memcpy(snap, guide, sizeof(Channel) * (size_t)n);
    LightLock_Unlock(&dlock);
    FILE* f = fopen(GUIDE_SNAP ".part", "w");
    if (!f) return;
    for (int i = 0; i < n; i++) {
        Channel* g = &snap[i];
        fprintf(f, "%s\t%s\t%s\t%lu\t%s\t%s\t%s\t%llu\n", g->id, g->dial, g->name, (unsigned long)g->color,
                g->now, g->year, g->next, (unsigned long long)g->end_ms);
    }
    fclose(f);
    remove(GUIDE_SNAP);
    rename(GUIDE_SNAP ".part", GUIDE_SNAP);
}
static void guide_load_snapshot(void) {
    FILE* f = fopen(GUIDE_SNAP, "r");
    if (!f) return;
    char line[1024];
    LightLock_Lock(&dlock);
    guide_n = 0;
    while (fgets(line, sizeof(line), f) && guide_n < MAX_CHANNELS) {
        line[strcspn(line, "\n")] = 0;
        char* c = line;
        Channel* g = &guide[guide_n];
        memset(g, 0, sizeof(*g));
        snprintf(g->id, sizeof(g->id), "%s", field(&c));
        snprintf(g->dial, sizeof(g->dial), "%s", field(&c));
        snprintf(g->name, sizeof(g->name), "%s", field(&c));
        g->color = (u32)strtoul(field(&c), NULL, 10);
        snprintf(g->now, sizeof(g->now), "%s", field(&c));
        snprintf(g->year, sizeof(g->year), "%s", field(&c));
        snprintf(g->next, sizeof(g->next), "%s", field(&c));
        g->end_ms = 0;                                   // shown at once, refreshed as the worker gets to it
        (void)field(&c);
        if (g->id[0] && kid_allowed(g->id)) guide_n++;
    }
    if (guide_n) { guide_loaded = true; guide_fetched_at = osGetTime(); }
    LightLock_Unlock(&dlock);
    fclose(f);
}

static bool refresh_row(Spelunkr* spk, bool cached_only) {
    double t = spk_now_ms(spk);
    int stale = -1;
    char id[48] = "";
    LightLock_Lock(&dlock);
    int f = guide_focus < guide_n ? guide_focus : 0;
    char ids[MAX_CHANNELS][48]; int order[MAX_CHANNELS], n = 0;
    for (int d = 0; d < guide_n; d++) {
        int cand[2] = { f + d, f - d };
        for (int k = 0; k < (d ? 2 : 1); k++) {
            int i = cand[k];
            if (i >= 0 && i < guide_n && (double)guide[i].end_ms <= t && n < MAX_CHANNELS) { order[n] = i; snprintf(ids[n], 48, "%s", guide[i].id); n++; }
        }
    }
    LightLock_Unlock(&dlock);
    for (int k = 0; k < n && stale < 0; k++)
        if (!cached_only || spk_channel_cached(spk, ids[k])) { stale = order[k]; snprintf(id, sizeof(id), "%s", ids[k]); }
    if (stale < 0) return false;
    SpkGuideRow row;
    if (spk_load_channel(spk, id) == 0 && spk_guide_row(spk, id, t, &row) == 0) {
        spk_unload_channel(spk, id);
        LightLock_Lock(&dlock);
        Channel* g = &guide[stale];
        if (!strcmp(g->id, id)) {
            snprintf(g->now, sizeof(g->now), "%s", row.title);
            snprintf(g->year, sizeof(g->year), "%s", row.year);
            snprintf(g->next, sizeof(g->next), "%s", row.next_title);
            // Refresh 15 s after this show ends (at least 30 s from now). It used to be
            // "3 minutes from now at the earliest", so a show ending sooner kept the old
            // Now / Up next showing for minutes (CH 401's "Curse of Anubis").
            // A bad end time from the schedule (not a number, past, or over a day away)
            // is not stored: refresh again in 5 minutes and leave "next at" unknown.
            bool ok_end = row.end_ms == row.end_ms && row.end_ms > t - 60000 && row.end_ms < t + 24.0 * 3600 * 1000;
            if (ok_end) {
                g->end_ms = (u64)(row.end_ms + 15000 > t + 30000 ? row.end_ms + 15000 : t + 30000);
                g->next_at = (u64)row.end_ms;
            } else {
                g->end_ms = (u64)(t + 300000);
                g->next_at = 0;
                log_printf("guide: %s gave an odd end time (%.0f) - ignored", g->id, row.end_ms);
            }
        }
        guide_server_ms = (u64)spk_now_ms(spk);
        guide_fetched_at = osGetTime();
        guide_dirty = 1;
        LightLock_Unlock(&dlock);
        for (int i = 0; i < (cached_only ? 3 : 10) && !app_quit; i++) svcSleepThread(100 * 1000000LL);   // pace
        return true;
    }
    LightLock_Lock(&dlock);
    guide[stale].end_ms = (u64)t + 60000;           // retry this row in a minute
    LightLock_Unlock(&dlock);
    return false;
}

// Sends reactions as you tap them: its own thread and connection, so it never
// waits behind the guide, spaced ~2 s apart (the site's limit), retrying on 429.
static void react_main(void* arg) {
    (void)arg;
    Http* h = http_new(CA_PATH);
    if (h) http_set_cancel(h, &app_quit);
    u64 last_post = 0;
    int my_epoch = http_net_epoch;
    while (!app_quit && h) {
        if (bg_pause) { react_idle = 1; svcSleepThread(50 * 1000000LL); continue; }
        react_idle = 0;
        if (my_epoch != http_net_epoch) { my_epoch = http_net_epoch; http_reset(h); }   // Wi-Fi came back: fresh connection
        if (react_n == 0 || !spk_reactions_ready()) { svcSleepThread(60 * 1000000LL); continue; }
        u64 now = osGetTime();
        if (now - last_post < 3200) { svcSleepThread((s64)(3200 - (now - last_post)) * 1000000LL); continue; }   // site allows ~1 per 3 s
        PendingReaction r;
        LightLock_Lock(&dlock);
        r = react_q[0];
        LightLock_Unlock(&dlock);
        int retry = 0;
        int st = spk_post_reaction(h, r.video, r.t, REACT_IDS[r.emoji], &retry);
        last_post = osGetTime();
        if (st == 429) { svcSleepThread((s64)(retry > 0 ? retry + 150 : 2000) * 1000000LL); continue; }   // keep it, try again
        if (st == 401 || st == 403) { react_reprime = 1; svcSleepThread(2000 * 1000000LL); continue; }
        LightLock_Lock(&dlock);                         // sent (or failed for good): drop it
        memmove(react_q, react_q + 1, (size_t)(react_n - 1) * sizeof(PendingReaction));
        react_n--;
        LightLock_Unlock(&dlock);
    }
    http_free(h);
}

static void wifi_check(void);   // (defined with the music code; runs on this worker's loop)
static void battery_check(void);
static void leds_step(void);
// ---- Bulletin queue: short news crawls posted from any thread, shown one at a
// time (each for its own time) when nothing more urgent is on the crawl.
#define BQ_MAX 6
typedef struct { char text[160]; u32 ms; } BqItem;
static BqItem bq[BQ_MAX];
static int bq_n;
static char bq_text[160];
static u64 bq_until;
static LightLock bq_lock;
static void bulletin_post(const char* text, u32 ms) {
    LightLock_Lock(&bq_lock);
    bool dup = !strcmp(bq_text, text) && osGetTime() < bq_until;
    for (int i = 0; i < bq_n && !dup; i++) dup = !strcmp(bq[i].text, text);
    if (!dup && bq_n < BQ_MAX) { snprintf(bq[bq_n].text, sizeof(bq[0].text), "%s", text); bq[bq_n].ms = ms; bq_n++; }
    LightLock_Unlock(&bq_lock);
    if (!dup) log_printf("bulletin: %s", text);
}
static bool bulletin_current(char* out, size_t n) {   // the queued bulletin to show now, if any
    u64 now = osGetTime();
    LightLock_Lock(&bq_lock);
    if (now >= bq_until && bq_n) {
        snprintf(bq_text, sizeof(bq_text), "%s", bq[0].text);
        bq_until = now + bq[0].ms;
        memmove(bq, bq + 1, sizeof(BqItem) * (size_t)(bq_n - 1));
        bq_n--;
    }
    bool on = now < bq_until;
    if (on) snprintf(out, n, "%s", bq_text);
    LightLock_Unlock(&bq_lock);
    return on;
}

// New channels: the lineup is compared with the channels seen before (a small file
// on the card, written here on the worker thread). A new one gets a bulletin; the
// very first run only records them.
#define SEEN_PATH CONFIG_DIR "/channels-seen.txt"
static void note_new_channels(void) {
    static bool loaded, first_run;
    static char seen[MAX_CHANNELS * 2][48];
    static int seen_n;
    if (!loaded) {
        loaded = true;
        FILE* f = fopen(SEEN_PATH, "r");
        if (!f) first_run = true;
        else {
            char line[64];
            while (seen_n < MAX_CHANNELS * 2 && fgets(line, sizeof(line), f)) {
                line[strcspn(line, "\r\n")] = 0;
                if (line[0]) snprintf(seen[seen_n++], sizeof(seen[0]), "%s", line);
            }
            fclose(f);
        }
    }
    ChanLite fresh[MAX_CHANNELS];
    int fn = 0;
    LightLock_Lock(&dlock);
    for (int i = 0; i < all_n && fn < MAX_CHANNELS; i++) {
        bool known = false;
        for (int k = 0; k < seen_n && !known; k++) known = !strcmp(seen[k], all_ch[i].id);
        if (!known) fresh[fn++] = all_ch[i];
    }
    LightLock_Unlock(&dlock);
    if (!fn) return;
    for (int i = 0; i < fn; i++) {
        if (seen_n < MAX_CHANNELS * 2) snprintf(seen[seen_n++], sizeof(seen[0]), "%s", fresh[i].id);
        if (!first_run && channel_visible(fresh[i].id)) {
            char m[160];
            snprintf(m, sizeof(m), "NEW CHANNEL: CH %s %s has joined the lineup - tune in!", fresh[i].dial, fresh[i].name);
            bulletin_post(m, 20000);
        }
    }
    log_printf("channels: %d new%s", fn, first_run ? " (first run: noted, not announced)" : "");
    first_run = false;
    FILE* f = fopen(SEEN_PATH, "w");
    if (f) { for (int k = 0; k < seen_n; k++) fprintf(f, "%s\n", seen[k]); fclose(f); }
}

// ---- In-app updates. Once per launch (after the first channel is playing, so it
// never slows a tune) ask GitHub for the newest release. Installing runs here too,
// on this thread, when the viewer asks for it in Settings > APP > Updates.
enum { UPD_UNKNOWN, UPD_CURRENT, UPD_AVAILABLE, UPD_FAILED, UPD_INSTALLING, UPD_DONE, UPD_ERROR };
static volatile int upd_state, upd_go, upd_recheck, upd_exit;
static UpdRelease upd_rel;
static volatile uint32_t upd_done;
static const char* upd_err;
static u64 upd_seen_at;                                 // when the update bulletin first showed
static bool upd_is_cia(void) { return !envIsHomebrew(); }   // (the .3dsx can't install itself)
// Captions: the item's file list from archive.org, the subtitle file that goes with
// this video (if there is one), parsed into cap_set. 0 = done (found or not), -1 = network trouble.
// A JSON string value by key (first match), unescaped to UTF-8. Small and forgiving: enough
// for Wikipedia's summary and archive.org's metadata.
static bool json_str(const char* js, const char* key, char* out, size_t n) {
    char pat[48];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char* p = js ? strstr(js, pat) : NULL;
    if (!p || n < 8) return false;
    p += strlen(pat);
    size_t o = 0;
    while (*p && *p != '"' && o + 5 < n) {
        if (*p != '\\') { out[o++] = *p++; continue; }
        char c = p[1];
        if (!c) break;
        p += 2;
        if (c == 'n' || c == 't' || c == 'r') out[o++] = ' ';
        else if (c == 'u') {
            unsigned cp = 0; int k = 0;
            for (; k < 4 && isxdigit((unsigned char)p[k]); k++) cp = cp * 16 + (unsigned)(isdigit((unsigned char)p[k]) ? p[k] - '0' : (tolower((unsigned char)p[k]) - 'a' + 10));
            p += k;
            if (cp >= 0xD800 && cp <= 0xDFFF) { if (p[0] == '\\' && p[1] == 'u') p += 6; continue; }   // (emoji etc.: dropped)
            if (cp < 0x80) out[o++] = (char)cp;
            else if (cp < 0x800) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 63)); }
            else { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 63)); out[o++] = (char)(0x80 | (cp & 63)); }
        } else out[o++] = c;                            // \" \\ \/
    }
    out[o] = 0;
    return o > 0;
}
// Drops HTML tags and squeezes spaces (archive.org descriptions are often HTML).
static void strip_html(char* s) {
    char* w = s; bool tag = false, sp = true;
    for (char* r = s; *r; r++) {
        if (*r == '<') { tag = true; continue; }
        if (tag) { if (*r == '>') { tag = false; if (!sp) { *w++ = ' '; sp = true; } } continue; }
        bool space = *r == ' ' || *r == '\n' || *r == '\r' || *r == '\t';
        if (space) { if (!sp) { *w++ = ' '; sp = true; } continue; }
        *w++ = *r; sp = false;
    }
    while (w > s && w[-1] == ' ') w--;
    *w = 0;
}
static void url_title(char* out, size_t n, const char* t) {   // a Wikipedia page name in a URL
    static const char* HEX = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char* c = (const unsigned char*)t; *c && o + 4 < n; c++) {
        if (*c == ' ') out[o++] = '_';
        else if (isalnum(*c) || strchr("-_.~()',!", *c)) out[o++] = (char)*c;
        else { out[o++] = '%'; out[o++] = HEX[*c >> 4]; out[o++] = HEX[*c & 15]; }
    }
    out[o] = 0;
}
// Facts about a show: Wikipedia's summary (film by year first, then the title, then the series
// name before a colon), else the tape's own archive.org description. Returns how many requests.
static int facts_fetch(Http* h, const LinkNow* ln, char* desc, size_t dn, char* text, size_t tn, char* src, size_t sn) {
    char base[160];
    snprintf(base, sizeof(base), "%s", ln->title);
    char* par = strrchr(base, '(');                      // "Heroes of Wrestling (Oct. '99)" -> "Heroes of Wrestling"
    if (par && par > base + 2) { par[-1] == ' ' ? (par[-1] = 0) : (*par = 0); }
    char tries[3][200]; int nt = 0;
    if (ln->year[0] && strlen(ln->year) == 4) snprintf(tries[nt++], sizeof(tries[0]), "%s (%s film)", base, ln->year);
    snprintf(tries[nt++], sizeof(tries[0]), "%s", base);
    char* colon = strstr(base, ": ");
    if (colon) { *colon = 0; snprintf(tries[nt++], sizeof(tries[0]), "%s", base); }
    int req = 0;
    for (int i = 0; i < nt; i++) {
        char t[400], url[480];
        url_title(t, sizeof(t), tries[i]);
        snprintf(url, sizeof(url), "https://en.wikipedia.org/api/rest_v1/page/summary/%s", t);
        char* body = NULL; size_t len = 0;
        int st = http_get(h, url, &body, &len, 256u << 10);
        req++;
        bool ok = st == 200 && body && !strstr(body, "\"type\":\"disambiguation\"") && json_str(body, "extract", text, tn);
        if (ok) {
            if (!json_str(body, "description", desc, dn)) desc[0] = 0;
            snprintf(src, sn, "Wikipedia");
            log_printf("facts: \"%s\" from Wikipedia (%u KB)", tries[i], (unsigned)(len / 1024));
        }
        free(body);
        if (ok) return req;
    }
    if (ln->archive_id[0]) {
        char url[300];
        snprintf(url, sizeof(url), "https://archive.org/metadata/%s/metadata", ln->archive_id);
        char* body = NULL; size_t len = 0;
        int st = http_get(h, url, &body, &len, 512u << 10);
        req++;
        static char big[4000];
        if (st == 200 && json_str(body, "description", big, sizeof(big))) {
            strip_html(big);
            snprintf(text, tn, "%s", big);
            desc[0] = 0;
            snprintf(src, sn, "archive.org");
            log_printf("facts: \"%s\" from archive.org", ln->title);
        }
        free(body);
    }
    if (!text[0]) log_printf("facts: nothing found for \"%s\"", ln->title);
    return req;
}

static int captions_fetch(Http* h, const char* url) {
    char id[200], file[500];
    if (caps_split_url(url, id, sizeof(id), file, sizeof(file))) return 0;   // not an archive.org tape
    u64 t0 = osGetTime();
    char murl[300];
    snprintf(murl, sizeof(murl), "https://archive.org/metadata/%s/files", id);
    char* body = NULL; size_t len = 0;
    int st = http_get(h, murl, &body, &len, 4u << 20);
    if (st != 200) { log_printf("captions: file list for %.60s: HTTP %d", id, st); return st < 0 ? -1 : 0; }
    static char sub[500];
    int found = body && caps_pick(body, file, sub, sizeof(sub));
    free(body); body = NULL;
    Caps c; memset(&c, 0, sizeof(c));
    if (found) {
        static char path[900], surl[1200];
        caps_url_path(sub, path, sizeof(path));
        snprintf(surl, sizeof(surl), "https://archive.org/download/%s/%s", id, path);
        len = 0;
        st = http_get(h, surl, &body, &len, 3u << 20);
        if (st == 200 && body) caps_parse(body, len, &c);
        free(body);
        if (st != 200) { log_printf("captions: %.80s: HTTP %d", sub, st); if (st < 0) return -1; }
    }
    int asr = found && (strstr(sub, ".asr.") || strstr(sub, "autogenerated"));
    LightLock_Lock(&cap_lock);
    caps_free(&cap_set);
    cap_set = c;
    snprintf(cap_for, sizeof(cap_for), "%s", url);
    if (!found) snprintf(cap_status, sizeof(cap_status), "none for this tape");
    else if (!c.n) snprintf(cap_status, sizeof(cap_status), "file found but unreadable");
    else snprintf(cap_status, sizeof(cap_status), "yes - %d lines (%s)", c.n, asr ? "speech-to-text" : "subtitle file");
    LightLock_Unlock(&cap_lock);
    if (!found) log_printf("captions: none for %.60s (%llu ms)", id, (unsigned long long)(osGetTime() - t0));
    else log_printf("captions: %d lines from %.80s (%lu KB, %llu ms)", c.n, sub, (unsigned long)(len / 1024), (unsigned long long)(osGetTime() - t0));
    return 0;
}

static void update_step(Http* h) {
    static bool checked;
    static u64 guide_at;
    if (upd_recheck) { upd_recheck = 0; checked = false; upd_state = UPD_UNKNOWN; }
    if (guide_loaded && !guide_at) guide_at = osGetTime();
    if (!checked && guide_at && (player_state() == PLAYER_PLAYING || osGetTime() - guide_at > 60000)) {
        checked = true;
        if (upd_version_cmp(APP_VERSION, "0.0.0") == -2) { log_printf("update: version %s isn't a release number - no update check", APP_VERSION); return; }
        char* body = NULL; size_t len = 0;
        int st = http_get(h, UPD_REPO_API, &body, &len, 512u << 10);
        UpdRelease r;
        if (st == 200 && upd_parse_release(body, "spelunkr3ds.cia", &r)) {
            int c = upd_version_cmp(r.tag, APP_VERSION);
            upd_rel = r;
            __sync_synchronize();                       // (the release details before the state the UI reads)
            upd_state = c > 0 ? UPD_AVAILABLE : UPD_CURRENT;
            log_printf("update: newest release %s (%lu bytes), this is v%s - %s", r.tag, (unsigned long)r.size, APP_VERSION, c > 0 ? "update available" : "up to date");
        } else {
            upd_state = UPD_FAILED;
            log_printf("update: check failed (HTTP %d)", st);
        }
        free(body);
    }
    if (upd_go) {
        upd_state = UPD_INSTALLING;                     // (before clearing upd_go: the progress screen waits on either)
        upd_go = 0;
        upd_err = upd_install(h, &upd_rel, &upd_done, &app_quit);
        __sync_synchronize();
        upd_state = upd_err ? UPD_ERROR : UPD_DONE;
    }
}

static void direct_worker(void) {
    Http* h = http_new(CA_PATH);
    Engine* e = engine_create(js_engine_src, js_glue_src);
    if (h) http_set_cancel(h, &app_quit);           // quitting never waits on a download or a schedule parse
    if (e) engine_set_interrupt(e, &app_quit);
    if (e) free(engine_call(e, "setWantGuide", ""));   // guide rows come from spelunkr's guide file
    Spelunkr* spk = (h && e) ? spk_new(h, e, DATA_BASE, SNAPSHOT_BASE, CACHE_DIR, unix_ms_local) : NULL;
    u64 last_live = 0, last_lineup = 0, last_snap = 0;
    int my_epoch = http_net_epoch;
    while (spk && !app_quit) {
        if (bg_pause) { worker_idle = 1; svcSleepThread(50 * 1000000LL); continue; }   // HOME Menu open: stay out of the way
        worker_idle = 0;
        if (my_epoch != http_net_epoch) { my_epoch = http_net_epoch; http_reset(h); log_printf("net: guide/chat connections reset after Wi-Fi returned"); }
        wifi_check();                                // (every 2 s; was on the music thread)
        if (save_at && osGetTime() > save_at) { save_at = 0; config_save(); }   // settings, off the screen thread
        {   // Once per launch: save spelunkr's timetable.json to the SD card (for moving the
            // schedule onto their published timetable instead of a copy of their engine).
            static bool sampled;
            if (!sampled && guide_loaded) {
                sampled = true;
                char* body = NULL; size_t len = 0;
                int st = http_get(h, "https://data.spelunkr.tv/timetable.json", &body, &len, 4u << 20);
                if (body && len) {
                    mkdir(CONFIG_DIR "/samples", 0777);
                    FILE* f = fopen(CONFIG_DIR "/samples/timetable.json", "w");
                    if (f) { fwrite(body, 1, len, f); fclose(f); }
                    char head[161]; snprintf(head, sizeof(head), "%.160s", body);
                    for (char* c = head; *c; c++) if (*c == '\n' || *c == '\r' || *c == '\t') *c = ' ';
                    log_printf("sample: timetable.json HTTP %d, %u bytes saved to samples/ - starts: %s", st, (unsigned)len, head);
                } else log_printf("sample: timetable.json HTTP %d (nothing saved)", st);
                free(body);
            }
        }
        battery_check();                             // (every 30 s, off the screen thread: it asks a system service)
        leds_step();                                 // status lights off, if chosen (every 10 s; sleep turns them on)
        update_step(h);                              // newest release on GitHub; installs when asked
        u64 now = osGetTime();
        bool did = false;
        // Read-only chat: latest messages of the tuned channel's Discord room.
        static u64 last_chat;
        static char chat_for[48];
        bool prefetch = chat_prefetch && player_state() == PLAYER_PLAYING;   // (never while the video is loading)
        if ((chat_open || prefetch) && chat_tuned >= 0 && js_rooms_src && (chat_refresh || prefetch || now - last_chat > 6000)) {
            chat_prefetch = 0;
            static int rooms_loaded;
            if (!rooms_loaded) { free(engine_call(e, "setChatRooms", "s", js_rooms_src)); rooms_loaded = 1; }
            chat_refresh = 0;
            last_chat = now;
            char cid[48] = "";
            LightLock_Lock(&dlock);
            if (chat_tuned < guide_n) snprintf(cid, sizeof(cid), "%s", guide[chat_tuned].id);
            LightLock_Unlock(&dlock);
            // Discover rooms from the server's channel list: once per session, and
            // again (at most every 10 min) if this channel has no room yet.
            {
                static u64 last_rooms;
                char* known = cid[0] ? engine_call(e, "chatRoom", "s", cid) : NULL;
                bool need = !last_rooms || (!(known && known[0]) && now - last_rooms > 600000);
                free(known);
                if (need) {
                    last_rooms = now;
                    char* guild0 = engine_call(e, "chatGuild", "");
                    char* qb = guild0 ? engine_call(e, "channelsQueryBody", "s", guild0) : NULL;
                    const char* hdr0[] = { "Content-Type: application/json", NULL };
                    char* resp0 = NULL;
                    int st0 = qb ? http_post_body(h, "https://stonks.widgetbot.io/api/graphql", hdr0, qb, &resp0, 1u << 20) : -1;
                    char* cnt = st0 == 200 && resp0 ? engine_call(e, "setLiveRooms", "s", resp0) : NULL;
                    log_printf("chat: room list from Discord: %s rooms (HTTP %d)", cnt ? cnt : "0", st0);
                    free(cnt); free(resp0); free(qb); free(guild0);
                }
            }
            char* room = cid[0] ? engine_call(e, "chatRoom", "s", cid) : NULL;
            char* guild = engine_call(e, "chatGuild", "");
            if (room && room[0] && guild) {
                char* body = engine_call(e, "chatQueryBody", "ssd", guild, room, 30.0);
                const char* hdr[] = { "Content-Type: application/json", NULL };
                char* resp = NULL;
                int st = body ? http_post_body(h, "https://stonks.widgetbot.io/api/graphql", hdr, body, &resp, 1u << 20) : -1;
                char* lines = (st == 200 && resp) ? engine_call(e, "chatLines", "s", resp) : NULL;
                LightLock_Lock(&dlock);
                if (strcmp(chat_for, cid)) { chat_n = 0; chat_scroll = 0; snprintf(chat_for, sizeof(chat_for), "%s", cid); }
                if (lines) {
                    chat_n = 0;
                    char* save = NULL;
                    for (char* l = strtok_r(lines, "\n", &save); l && chat_n < MAX_CHAT; l = strtok_r(NULL, "\n", &save)) {
                        char* c = l;
                        ChatMsg* m = &chat[chat_n++];
                        m->seq = (u32)chat_n;
                        unescape_copy(m->user, sizeof(m->user), field(&c));
                        unescape_copy(m->text, sizeof(m->text), field(&c));
                        double sent = atof(field(&c));        // ms UTC -> the 3DS's local clock
                        long long loc = (long long)(sent - (spk_now_ms(spk) - (double)unix_ms_local())) / 1000;
                        int mins = (int)((loc / 60) % 1440); if (mins < 0) mins += 1440;
                        int hh = mins / 60, mm = mins % 60;
                        long long day = loc / 86400, today = (long long)(unix_ms_local() / 1000) / 86400;
                        if (sent <= 0) m->when[0] = 0;
                        else if (day == today) snprintf(m->when, sizeof(m->when), "%d:%02d%c", hh % 12 ? hh % 12 : 12, mm, hh < 12 ? 'a' : 'p');
                        else {                                  // civil date from days since 1970
                            static const char* MON[12] = { "Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec" };
                            long long z = day + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
                            unsigned doe = (unsigned)(z - era * 146097), yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
                            unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
                            unsigned dd = doy - (153 * mp + 2) / 5 + 1, mo = mp < 10 ? mp + 3 : mp - 9;
                            snprintf(m->when, sizeof(m->when), "%s %u %d:%02d%c", MON[mo - 1], dd, hh % 12 ? hh % 12 : 12, mm, hh < 12 ? 'a' : 'p');
                        }
                    }
                    snprintf(chat_status, sizeof(chat_status), "%s", chat_n ? "" : "No messages yet");
                    chat_updated = osGetTime();
                } else snprintf(chat_status, sizeof(chat_status), "Couldn't load chat (%d)", st);
                LightLock_Unlock(&dlock);
                if (!lines) log_printf("chat: load failed (HTTP %d)", st);
                free(lines); free(resp); free(body);
            } else {
                LightLock_Lock(&dlock);
                chat_n = 0;
                snprintf(chat_status, sizeof(chat_status), "This channel has no chat room");
                LightLock_Unlock(&dlock);
            }
            free(room); free(guild);
        }
        // The reaction sender thread needs the site's key: look it up here (once,
        // or again if the site rejected it).
        if (!spk_reactions_ready() || react_reprime) {
            static u64 last_prime;
            if (now - last_prime > 15000) { last_prime = now; if (spk_prime_reactions(spk, react_reprime) == 0) react_reprime = 0; }
        }
        // Guide failed (e.g. Wi-Fi still reconnecting after sleep): keep retrying by itself.
        if (!guide_loaded && guide_failed && now - last_lineup > 5000) want_guide = true;
        // Captions for the tape on screen (Settings > SOUND > Captions): once per tape, after
        // it's playing (so the downloads never slow a tune).
        if (cfg_captions && !player_busy()) {
            static char cap_tried[700];
            static u64 cap_retry;
            char tu[700];
            LightLock_Lock(&dlock);
            snprintf(tu, sizeof(tu), "%s", cur_tape_url);
            LightLock_Unlock(&dlock);
            if (tu[0] && strcmp(cap_tried, tu) && now >= cap_retry) {
                snprintf(cap_tried, sizeof(cap_tried), "%s", tu);
                if (captions_fetch(h, tu) < 0) { cap_tried[0] = 0; cap_retry = now + 30000; }   // network trouble: again in 30 s
            }
        }
        // Reactions for the tape on screen (one small file, refreshed every minute).
        {
            static u64 last_tape_rx;
            static char rx_for[220];
            char key[220];
            LightLock_Lock(&dlock);
            snprintf(key, sizeof(key), "%s", cur_tape_key);
            LightLock_Unlock(&dlock);
            if (key[0] && (strcmp(rx_for, key) || now - last_tape_rx > 60000)) {
                last_tape_rx = now;
                snprintf(rx_for, sizeof(rx_for), "%s", key);
                char* url = engine_call(e, "reactionsUrl", "sd", key, spk_now_ms(spk));
                char* body = NULL; size_t blen;
                int st = url ? http_get(h, url, &body, &blen, 2u << 20) : -1;
                char* lines = st == 200 ? engine_call(e, "tapeReactionLines", "ss", body, key) : NULL;
                LightLock_Lock(&dlock);
                int keep = 0;                               // our own recent taps stay until the file catches up
                if (!strcmp(reactions_key, key))
                    for (int i = 0; i < reaction_n; i++) if (reactions[i].emoji[0] == '!') reactions[keep++] = reactions[i];
                reaction_n = keep;
                snprintf(reactions_key, sizeof(reactions_key), "%s", key);
                char* save = NULL;
                for (char* l = lines ? strtok_r(lines, "\n", &save) : NULL; l && reaction_n < MAX_REACTIONS; l = strtok_r(NULL, "\n", &save)) {
                    char* c = l;
                    Reaction* r = &reactions[reaction_n++];
                    r->t = (float)atof(field(&c));
                    unescape_copy(r->emoji, sizeof(r->emoji), field(&c));
                }
                LightLock_Unlock(&dlock);
                log_printf("reactions: %d for this tape (HTTP %d)", reaction_n, st);
                free(lines); free(body); free(url);
            }
        }
        // TV remote: facts about what the TV is showing, once per title.
        if (link_active()) {
            static unsigned fact_seq = 0xFFFFFFFF;
            LinkNow ln;
            if (link_now(&ln) && ln.seq != fact_seq) {
                fact_seq = ln.seq;
                char key[200];
                snprintf(key, sizeof(key), "%s|%s", ln.title, ln.year);
                LightLock_Lock(&dlock);
                bool same = !strcmp(key, fact_key);
                LightLock_Unlock(&dlock);
                if (!same) {
                    static char d[160], x[700], src[24];
                    d[0] = x[0] = src[0] = 0;
                    if (ln.title[0] && strcmp(ln.kind, "break")) facts_fetch(h, &ln, d, sizeof(d), x, sizeof(x), src, sizeof(src));
                    LightLock_Lock(&dlock);
                    snprintf(fact_key, sizeof(fact_key), "%s", key);
                    snprintf(fact_desc, sizeof(fact_desc), "%s", d);
                    snprintf(fact_text, sizeof(fact_text), "%s", x);
                    snprintf(fact_src, sizeof(fact_src), "%s", src);
                    LightLock_Unlock(&dlock);
                }
            }
        }
        if (!player_network_free() && guide_loaded) {
            // Wi-Fi is busy with the tape, but rows whose schedules are on the SD card need no network.
            if (!player_busy() && refresh_row(spk, true)) continue;
            svcSleepThread(200 * 1000000LL);
            continue;
        }
        if (guide_rebuild) { guide_rebuild = 0; want_guide = true; }
        if (want_guide || (guide_loaded && now - last_lineup > 30 * 60000)) {
            want_guide = false;
            last_lineup = now;
            if (spk_refresh_lineup(spk) == 0) {
                LightLock_Lock(&dlock);
                int n = spk_channel_count(spk), gi = 0;
                static Channel old[MAX_CHANNELS];
                int old_n = guide_n;
                memcpy(old, guide, sizeof(Channel) * (size_t)old_n);
                all_n = 0;
                for (int i = 0; i < n && i < MAX_CHANNELS; i++) {
                    const SpkChannel* c = spk_channel(spk, i);
                    ChanLite* a = &all_ch[all_n++];
                    snprintf(a->id, sizeof(a->id), "%s", c->id);
                    snprintf(a->dial, sizeof(a->dial), "%s", c->dial);
                    snprintf(a->name, sizeof(a->name), "%s", c->name);
                }
                for (int pass = 0; pass < 2; pass++)                // favorites first, then the rest
                for (int i = 0; i < n && i < MAX_CHANNELS; i++) {
                    const SpkChannel* c = spk_channel(spk, i);
                    if (!kid_allowed(c->id)) continue;           // kid mode: only the picked channels
                    if (is_fav(c->id) != (pass == 0)) continue;
                    Channel* g = &guide[gi++];
                    bool same = false;
                    for (int k = 0; k < old_n; k++) if (!strcmp(old[k].id, c->id)) { *g = old[k]; same = true; break; }
                    snprintf(g->id, sizeof(g->id), "%s", c->id);
                    snprintf(g->dial, sizeof(g->dial), "%s", c->dial);
                    snprintf(g->name, sizeof(g->name), "%s", c->name);
                    snprintf(g->desc, sizeof(g->desc), "%s", c->description);
                    g->color = hex_color(c->color);
                    if (!same) { snprintf(g->now, sizeof(g->now), "Loading..."); g->end_ms = 0; g->next[0] = 0; g->year[0] = 0; }
                }
                guide_n = gi;
                guide_server_ms = (u64)spk_now_ms(spk);
                guide_fetched_at = osGetTime();
                guide_loaded = guide_n > 0;
                guide_failed = !guide_loaded;
                LightLock_Unlock(&dlock);
                note_new_channels();                     // (new on spelunkr since last time: a bulletin)
            } else if (!guide_loaded) guide_failed = true;
            did = true;
        }
        // Refresh one stale guide row per pass (each needs its schedule loaded).
        if (guide_loaded && !player_busy() && refresh_row(spk, false)) did = true;
        if (guide_loaded && now - last_live > 60000) { last_live = now; fetch_feed(h, e, "live.json", "liveLines", 0); did = true; }
        if (guide_dirty && now - last_snap > 30000) { guide_dirty = 0; last_snap = now; guide_save(); }
        if (!did) svcSleepThread(200 * 1000000LL);
    }
    if (!spk) guide_failed = true;
    spk_free(spk);
    engine_destroy(e);
    http_free(h);
}

static void worker_main(void* arg) {
    if (cfg_mode == 0) { direct_worker(); return; }
    (void)arg;
    u64 last_guide = 0, last_chat = 0;
    while (!app_quit) {
        u64 now = osGetTime();
        if (want_guide || (guide_loaded && now - last_guide > 60000)) {
            want_guide = false;
            last_guide = now;
            fetch_guide();
        }
        if (post_pending) { post_chat(); last_chat = 0; }
        if (chat_enabled && now - last_chat > 3000) { last_chat = now; fetch_chat(); }
        svcSleepThread(100 * 1000000LL);
    }
}

static void chat_set_channel(const char* id) {
    LightLock_Lock(&dlock);
    if (strcmp(chat_chan, id) != 0) {
        snprintf(chat_chan, sizeof(chat_chan), "%s", id);
        chat_n = 0;
        chat_since = 0;
    }
    LightLock_Unlock(&dlock);
}

// ---------------------------------------------------------------------------
// Drawing helpers

static C2D_TextBuf tbuf;

// citro2d sorts by depth, not drawing order: overlays (bars over a list) raise zlayer.
static float zlayer;
// The 3DS system font has no Latin Extended-A letters (o with a line over it in
// "Aki no Hyo...", u-macron, l-stroke...): they showed as "?". Fold them to the
// plain letter, in place (2 UTF-8 bytes -> 1).
static void fold_latin(char* s) {
    static const char MAP[129] = "AaAaAaCcCcCcCcDdDdEeEeEeEeEeGgGgGgGgHhHhIiIiIiIiIiIiJjKkkLlLlLlLlLlNnNnNnnNnOoOoOoOoRrRrRrSsSsSsSsTtTtTtUuUuUuUuUuUuWwYyYZzZzZzs";
    char* w = s;
    for (const unsigned char* r = (const unsigned char*)s; *r; ) {
        if ((r[0] == 0xC4 || r[0] == 0xC5) && (r[1] & 0xC0) == 0x80) {
            unsigned cp = ((r[0] & 0x1Fu) << 6) | (r[1] & 0x3Fu);        // U+0100 .. U+017F
            *w++ = MAP[cp - 0x100];
            r += 2;
        } else *w++ = (char)*r++;
    }
    *w = 0;
}
static void text(float x, float y, float size, u32 color, u32 flags, float wrap, const char* fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    fold_latin(buf);
    C2D_Text t;
    if (!C2D_TextParse(&t, tbuf, buf)) return;
    C2D_TextOptimize(&t);
    if (flags & C2D_WordWrap) C2D_DrawText(&t, C2D_WithColor | flags, x, y, 0.5f + zlayer, size, size, color, wrap);
    else C2D_DrawText(&t, C2D_WithColor | flags, x, y, 0.5f + zlayer, size, size, color);
}
static float text_width(float size, const char* str) {
    C2D_Text t;
    if (!C2D_TextParse(&t, tbuf, str)) return 0;
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, size, size, &w, &h);
    return w;
}
// Retro fonts: VT323 (logo, tuning screen, VCR-style labels, channel names) and
// Share Tech Mono (the lower third's show title), drawn from one small glyph atlas
// (romfs:/retro.t3x, 256x512 4-bit alpha = 64 KB of linear memory; the mkbcfnt fonts
// took 512 KB each and starved the video). Each character is a sprite cut from the
// atlas, scaled with nearest filtering so the pixels stay crisp. Settings > PICTURE >
// Font switches back to the system font; text with characters outside printable
// ASCII (e.g. accented letters) always uses the system font.
#include "retro_font.h"
#define ATLAS_W 256.0f
#define ATLAS_H 512.0f
static C3D_Tex atlas_tex;
static bool atlas_ok;
static void atlas_load(void) {
    FILE* f = fopen("romfs:/retro.t3x", "rb");
    if (!f) { log_printf("font: romfs:/retro.t3x missing - system font"); return; }
    Tex3DS_Texture t = Tex3DS_TextureImportStdio(f, &atlas_tex, NULL, false);
    fclose(f);
    if (!t) { log_printf("font: atlas didn't load - system font"); return; }
    Tex3DS_TextureFree(t);
    C3D_TexSetFilter(&atlas_tex, GPU_NEAREST, GPU_NEAREST);
    atlas_ok = true;
    log_printf("font: retro atlas loaded (%dx%d)", atlas_tex.width, atlas_tex.height);
}
static bool atlas_usable(const char* s) {
    if (!atlas_ok || !cfg_vcrfont) return false;
    for (const unsigned char* c = (const unsigned char*)s; *c; c++) if (*c < 32 || *c > 126) return false;
    return true;
}
// size is "system font equivalent" (VT323 runs 1.35x larger to match its look)
static float atlas_scale(const AtlasFont* F, float size) { return size * 30.0f * (F == &RETRO_FONT ? 1.35f : 1.0f) / F->em; }
static float atlas_width(const AtlasFont* F, float size, const char* s) {
    float k = atlas_scale(F, size), w = 0;
    for (const unsigned char* c = (const unsigned char*)s; *c; c++) w += F->g[*c - 32].adv * k;
    return w;
}
static void atlas_draw(const AtlasFont* F, float x, float y, float size, u32 color, u32 flags, const char* s) {
    float k = atlas_scale(F, size);
    if (flags & C2D_AlignCenter) x -= atlas_width(F, size, s) / 2;
    else if (flags & C2D_AlignRight) x -= atlas_width(F, size, s);
    C2D_ImageTint tint;
    C2D_PlainImageTint(&tint, color, 1.0f);
    for (const unsigned char* c = (const unsigned char*)s; *c; c++) {
        const AtlasGlyph* g = &F->g[*c - 32];
        if (g->w) {
            Tex3DS_SubTexture sub = { g->w, g->h,
                g->x / ATLAS_W, 1.0f - g->y / ATLAS_H, (g->x + g->w) / ATLAS_W, 1.0f - (g->y + g->h) / ATLAS_H };
            C2D_Image img = { &atlas_tex, &sub };
            C2D_DrawImageAt(img, x + g->xoff * k, y + g->yoff * k, 0.5f + zlayer, &tint, k, k);
        }
        x += g->adv * k;
    }
}
static void rtext(float x, float y, float size, u32 color, u32 flags, float wrap, const char* fmt, ...) {
    char b[300]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    fold_latin(b);
    if (!(flags & C2D_WordWrap) && atlas_usable(b)) atlas_draw(&RETRO_FONT, x, y, size, color, flags, b);
    else text(x, y, size, color, flags, wrap, "%s", b);
}
static void dtext(float x, float y, float size, u32 color, const char* fmt, ...) {
    char b[300]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    fold_latin(b);
    if (atlas_usable(b)) atlas_draw(&DESC_FONT, x, y, size, color, 0, b);
    else text(x, y, size, color, 0, 0, "%s", b);
}
static float rtext_width(float size, const char* s) {
    return atlas_usable(s) ? atlas_width(&RETRO_FONT, size, s) : text_width(size, s);
}


// Copies at most maxchars UTF-8 characters, adding "..." if truncated.
static const char* fit(const char* s, int maxchars) {
    static char out[4][200];
    static int slot;
    char* o = out[slot = (slot + 1) & 3];
    int chars = 0;
    size_t i = 0;
    while (s[i] && i < sizeof(out[0]) - 4) {
        if ((s[i] & 0xC0) != 0x80) {
            if (chars == maxchars) { memcpy(o + i, "...", 4); return o; }
            chars++;
        }
        o[i] = s[i];
        i++;
    }
    o[i] = 0;
    return o;
}

static void rect(float x, float y, float w, float h, u32 c) { C2D_DrawRectSolid(x, y, 0.4f + zlayer, w, h, c); }

// ---------------------------------------------------------------------------
// App state

enum { TAB_GUIDE, TAB_NOW, TAB_CHAT, TAB_REMOTE, TAB_STATS, TAB_MAX };
static const char* TAB_NAMES[TAB_MAX] = { "GUIDE", "NOW", "CHAT", "REMOTE", "STATS" };
// The fifth tab: STATS when switched on in Settings, or TV (the PC / Switch's sets and
// rooms) while this 3DS is a TV remote.
#define TAB_COUNT ((cfg_stats || link_active()) ? 5 : 4)
#define TAB_IS_TV (tab == TAB_STATS && link_active())
static const char* tab_name(int i) { return i == TAB_STATS && link_active() ? "TV" : TAB_NAMES[i]; }
static int tv_sel = -1, tv_scroll;          // TV tab: the highlighted set / room, and the list's scroll

static int tab = TAB_GUIDE;
static int tuned = -1;        // channel actually streaming
static u64 vol_osd_until;     // show the volume overlay until this time
static volatile int wifi_ok = 1;
static volatile int wifi_came_back;
static u64 wake_wait_since;           // woke up with no Wi-Fi yet: tune back in when it returns (not twice)
static char toast[64];
static u64 toast_until;
static u64 sync_osd_until;    // show the A/V sync overlay until this time
static u64 sync_dirty;        // save the per-tape sync table after nudging stops
static int cursor = -1;       // highlighted channel in the guide (browsing never tunes)
static u64 osd_until;
static int guide_scroll;
static bool scroll_free;          // user dragged the list: don't snap back to the highlighted row
static float guide_frac;          // sub-row offset while dragging (smooth touch scrolling)

static Channel* chan_at(int i) { return (i >= 0 && i < guide_n) ? &guide[i] : NULL; }

static u64 server_now(void) { return guide_server_ms + (osGetTime() - guide_fetched_at); }
// A spelunkr (server) time as the 3DS's local clock time, e.g. "9:15p".
static void clock_str(u64 server_ms, char* out, size_t n) {
    s64 loc = (s64)server_ms - ((s64)server_now() - (s64)unix_ms_local());
    int mins = (int)((loc / 60000) % 1440); if (mins < 0) mins += 1440;
    snprintf(out, n, "%d:%02d%c", (mins / 60) % 12 ? (mins / 60) % 12 : 12, mins % 60, mins < 720 ? 'a' : 'p');
}

// Moves the guide highlight. Tuning is a separate action (A, or tap the
// highlighted row again), so you can browse without changing channels.
// ===================================================================== sound effects
// Button clicks, dial clunks and "channel surfing" (static plus a split second
// of a random made-up station). Generated at start-up, played on their own
// audio channel. No recordings, nothing to license.
#define SFX_CH 2
#define SFX_SR 22050
enum { SFX_CLICK, SFX_SURF0, SFX_SURF_N = 6, SFX_FLIP = SFX_SURF0 + SFX_SURF_N, SFX_COUNT };
static s16* sfx_pcm[SFX_COUNT];
static u32 sfx_len[SFX_COUNT];
static ndspWaveBuf sfx_wb[3];
static int sfx_next;
static bool sfx_ready;

static u32 sfx_rng = 0x9E3779B9;
static float sfx_rand(void) { sfx_rng ^= sfx_rng << 13; sfx_rng ^= sfx_rng >> 17; sfx_rng ^= sfx_rng << 5; return (sfx_rng & 0xFFFF) / 32768.0f - 1.0f; }

// A split second of a fake station, by kind.
static float station(int kind, float t, float* st) {
    switch (kind) {
    case 0: {   // a muffled voice: noise through two vowel formants, syllable rhythm
        float n = sfx_rand();
        st[0] += (n - st[0]) * 0.18f; st[1] += (st[0] - st[1]) * 0.18f;
        float v = (st[0] - st[1]) * (0.6f + 0.4f * sinf(6.2832f * 5.5f * t));
        return v * 3.0f;
    }
    case 1: return 0.35f * (sinf(6.2832f * 261.6f * t) + sinf(6.2832f * 329.6f * t) + sinf(6.2832f * 392.0f * t)) * (0.8f + 0.2f * sinf(6.2832f * 6 * t));   // music sting
    case 2: { float p = fmodf(t * 220.0f, 1.0f); return 0.5f * (2 * p - 1) * (t < 0.03f ? t / 0.03f : 1); }      // brass hit
    case 3: { float n = sfx_rand(); st[2] += (n - st[2]) * 0.35f; return st[2] * (0.5f + 0.5f * fabsf(sinf(6.2832f * 9 * t))) * 1.6f; }   // laugh track
    case 4: return 0.6f * sinf(6.2832f * 1568.0f * t) * expf(-t * 9);                      // game-show ding
    default: return 0.6f * sinf(6.2832f * (180.0f + 900.0f * t) * t);                      // cartoon boing
    }
}

static s16* sfx_make(u32 n) { s16* p = linearAlloc(n * 2); return p; }

static void sfx_init(void) {
    // click: a short plastic tick
    u32 n = SFX_SR * 25 / 1000;
    if (!(sfx_pcm[SFX_CLICK] = sfx_make(n))) return;
    for (u32 i = 0; i < n; i++) {
        float t = (float)i / SFX_SR;
        float v = (0.6f * sinf(6.2832f * 2300 * t) + 0.5f * sfx_rand()) * expf(-t * 260);
        sfx_pcm[SFX_CLICK][i] = (s16)(v * 12000);
    }
    sfx_len[SFX_CLICK] = n;
    // dial notch: clunk + static + a flash of a random station (6 variants)
    for (int k = 0; k < SFX_SURF_N + 1; k++) {
        int id = k < SFX_SURF_N ? SFX_SURF0 + k : SFX_FLIP;
        u32 m = SFX_SR * (k < SFX_SURF_N ? 230 : 420) / 1000;
        if (!(sfx_pcm[id] = sfx_make(m))) return;
        float st[3] = { 0, 0, 0 }, lp = 0, hp = 0;
        for (u32 i = 0; i < m; i++) {
            float t = (float)i / SFX_SR, dur = (float)m / SFX_SR;
            float clunk = (0.8f * sinf(6.2832f * 170 * t) + 0.5f * sfx_rand()) * expf(-t * 70);
            float noise = sfx_rand();
            lp += (noise - lp) * 0.5f; hp += (lp - hp) * 0.02f;
            float stat = (lp - hp) * 0.55f;
            float sta = 0;
            if (k < SFX_SURF_N && t > 0.06f && t < dur - 0.03f) sta = station(k, t - 0.06f, st);            // the station peeks through
            if (k == SFX_SURF_N && t > 0.12f && t < 0.3f) sta = station((int)((i / 900) % 6), t, st) * 0.7f;  // flip: stations race by
            float env = t < 0.005f ? t / 0.005f : (t > dur - 0.05f ? (dur - t) / 0.05f : 1.0f);
            float v = (clunk * 0.9f + stat * (k == SFX_SURF_N ? 1.0f : 0.7f) + sta * 0.6f) * env;
            v = v / (1.0f + fabsf(v));
            sfx_pcm[id][i] = (s16)(v * 14000);
        }
        sfx_len[id] = m;
    }
    for (int i = 0; i < SFX_COUNT; i++) DSP_FlushDataCache(sfx_pcm[i], sfx_len[i] * 2);
    ndspChnReset(SFX_CH);
    ndspChnSetInterp(SFX_CH, NDSP_INTERP_LINEAR);
    ndspChnSetRate(SFX_CH, (float)SFX_SR);
    ndspChnSetFormat(SFX_CH, NDSP_FORMAT_MONO_PCM16);
    float mix[12]; memset(mix, 0, sizeof(mix)); mix[0] = mix[1] = 0.7f;
    ndspChnSetMix(SFX_CH, mix);
    memset(sfx_wb, 0, sizeof(sfx_wb));
    sfx_ready = true;
}

static void sfx_play(int id) {
    if (!sfx_ready || !cfg_sfx || id < 0 || id >= SFX_COUNT || !sfx_pcm[id]) return;
    if (id != SFX_CLICK) ndspChnWaveBufClear(SFX_CH);        // a new notch cuts the last one off, like a real dial
    ndspWaveBuf* w = &sfx_wb[sfx_next++ % 3];
    if (w->status == NDSP_WBUF_QUEUED || w->status == NDSP_WBUF_PLAYING) return;
    memset(w, 0, sizeof(*w));
    w->data_vaddr = sfx_pcm[id];
    w->nsamples = sfx_len[id];
    ndspChnWaveBufAdd(SFX_CH, w);
}
static void sfx_surf(void) { sfx_play(SFX_SURF0 + (int)(osGetTime() % SFX_SURF_N)); }
static u64 surf_until;     // the top screen shows TV snow while channels race by

static void move_cursor(int delta) {
    if (guide_n == 0) return;
    int base = cursor >= 0 ? cursor : (tuned >= 0 ? tuned : 0);
    cursor = base + delta;
    scroll_free = false;                          // D-pad: the list follows the highlight again
    guide_frac = 0;
    if (cursor < 0) cursor = guide_n - 1;
    if (cursor >= guide_n) cursor = 0;
    tab = TAB_GUIDE;
}

static u32 tune_seq;          // bumped by every tune, refreshes included (the stats timer restarts)
static char rc_digits[4];     // remote digits being typed (shown VCR-style on the top screen)
static u64 marquee_t0;        // scrolling text starts over from here (channel change)
static bool ctl_locked;       // L + R + Y: no channel changes, settings or quitting
static volatile int want_profiles;   // the remote's PRF button: open the profile screen
static volatile int dial_resync;   // a channel change: the dial jumps to the new channel's group
static u64 tune_t0;                // when the current tune began (the "taking longer" bulletin)
int tuner_index_large(void);        // (core/tuner.c: the tape being opened has a larger-than-average index)
static void tune_now(int i) {
    dial_resync = 1;
    tune_t0 = osGetTime();
    log_mem("");                                       // (video frames need the linear memory)
    if (ctl_locked && i != tuned) {
        snprintf(toast, sizeof(toast), "Controls locked - L + R + Y to unlock");
        toast_until = osGetTime() + 1800;
        return;
    }
    tune_seq++;
    marquee_t0 = osGetTime();
    if (i >= 0 && i < guide_n && tuned_id[0] && strcmp(tuned_id, guide[i].id)) snprintf(prev_id, sizeof(prev_id), "%s", tuned_id);
    if (i >= 0 && i < guide_n) snprintf(tuned_id, sizeof(tuned_id), "%s", guide[i].id);
    sleep_ended = false;
    char id[48];
    LightLock_Lock(&dlock);
    Channel* ch = chan_at(i);
    if (ch) snprintf(id, sizeof(id), "%s", ch->id);
    LightLock_Unlock(&dlock);
    if (!ch) return;
    tuned = cursor = i;
    sfx_play(SFX_FLIP);                                // the channel-flip sound, everywhere
    surf_until = osGetTime() + 420;
    log_printf("ui: tune %s", id);
    if (link_active()) link_tune(id);                  // TV remote: the PC / Switch changes channel, not this 3DS
    else if (cfg_mode == 0) player_tune_direct(id);
    else player_tune(cfg_host, cfg_port, id);
    chat_set_channel(id);
    snprintf(cfg_last, sizeof(cfg_last), "%s", id);
    save_at = osGetTime() + 2000;                   // (the worker saves it: no SD write on the screen thread)
    osd_until = osGetTime() + OSD_MS;
}

// ---------------------------------------------------------------------------
// Top screen

// Floating reactions: other viewers' reactions pinned to this moment of the tape.
// spelunkr.tv's reactions, in the site's order. The 3DS font has no emoji,
// so each gets a short label.
static const char* REACT_IDS[7]    = { "laugh", "skull", "shocked", "fire", "question", "sad", "heart" };

static int reaction_index(const char* e) {
    if (e[0] == '!') e++;                             // our own tap (kept until the server's file has it)
    for (int i = 0; i < 7; i++) if (!strcmp(e, REACT_IDS[i])) return i;
    return -1;
}

// Twemoji reaction art (react_atlas.h, CC-BY 4.0): one 256x32 RGBA8 texture (32 KB),
// the same look as SPELUNKR on PC / Switch. Each icon is one image, so it fades as one.
static C3D_Tex react_tex;
static bool react_tex_ok;
static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}
static void react_atlas_load(void) {
    const u32 W = REACT_ATLAS_W, H = REACT_ATLAS_H;
    if (!C3D_TexInit(&react_tex, W, H, GPU_RGBA8)) { log_printf("reactions: no memory for the emoji art - drawn icons"); return; }
    u32* dst = (u32*)react_tex.data;
    u32 acc = 0, n = 0; int bits = 0, k = 0; u8 px[4];
    for (const char* c = REACT_ATLAS_B64; *c && n < W * H; c++) {
        int v = b64_val(*c);
        if (v < 0) continue;
        acc = (acc << 6) | (u32)v; bits += 6;
        if (bits < 8) continue;
        bits -= 8;
        px[k++] = (u8)(acc >> bits);
        if (k < 4) continue;
        k = 0;
        u32 x = n % W, y = n / W;                       // (same layout as the video frames: row 0 = top, t = 1.0)
        u32 tile = ((y >> 3) * (W >> 3) + (x >> 3)) << 6;
        u32 m = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
        dst[tile + m] = (u32)px[0] | ((u32)px[1] << 8) | ((u32)px[2] << 16) | ((u32)px[3] << 24);   // (A,B,G,R bytes = 0xRRGGBBAA)
        n++;
    }
    if (n != W * H) { log_printf("reactions: emoji art is short (%lu of %lu pixels) - drawn icons", (unsigned long)n, (unsigned long)(W * H)); C3D_TexDelete(&react_tex); return; }
    C3D_TexFlush(&react_tex);
    C3D_TexSetFilter(&react_tex, GPU_LINEAR, GPU_LINEAR);
    react_tex_ok = true;
    log_printf("reactions: emoji art loaded (%lux%lu)", (unsigned long)W, (unsigned long)H);
}

// Spelunkr's reactions: Twemoji when loaded, else little drawn icons.
// r = radius; a = alpha (fading overlay).
static void draw_react_icon(int which, float cx, float cy, float r, u8 a) {
    if (react_tex_ok && which >= 0 && which < 7) {
        Tex3DS_SubTexture sub = { REACT_ICON, REACT_ICON, which * (float)REACT_ICON / REACT_ATLAS_W, 1.0f,
                                  (which + 1) * (float)REACT_ICON / REACT_ATLAS_W, 0.0f };
        C2D_Image img = { &react_tex, &sub };
        C2D_ImageTint tint;
        C2D_AlphaImageTint(&tint, a / 255.0f);
        float k = 2.2f * r / REACT_ICON;                 // (a touch bigger than the drawn circle: Twemoji has margins)
        C2D_DrawImageAt(img, cx - REACT_ICON * k / 2, cy - REACT_ICON * k / 2, 0.5f, &tint, k, k);
        return;
    }
    u32 face = C2D_Color32(0xFF, 0xD2, 0x3C, a), ink = C2D_Color32(0x3A, 0x22, 0x08, a);
    u32 white = C2D_Color32(0xF2, 0xF2, 0xEE, a), dark = C2D_Color32(0x22, 0x22, 0x2A, a);
    float e = r * 0.32f;                                     // eye offset
    switch (which) {
    case 0:   // laugh: closed happy eyes, big open grin
        C2D_DrawCircleSolid(cx, cy, 0.5f, r, face);
        C2D_DrawRectSolid(cx - e - r * 0.16f, cy - r * 0.32f, 0.5f, r * 0.32f, r * 0.1f, ink);
        C2D_DrawRectSolid(cx + e - r * 0.16f, cy - r * 0.32f, 0.5f, r * 0.32f, r * 0.1f, ink);
        C2D_DrawEllipseSolid(cx - r * 0.55f, cy - r * 0.05f, 0.5f, r * 1.1f, r * 0.8f, ink);
        C2D_DrawRectSolid(cx - r * 0.6f, cy - r * 0.08f, 0.5f, r * 1.2f, r * 0.34f, face);   // flat top of the grin
        break;
    case 1:   // skull
        C2D_DrawCircleSolid(cx, cy - r * 0.15f, 0.5f, r * 0.85f, white);
        C2D_DrawRectSolid(cx - r * 0.45f, cy + r * 0.35f, 0.5f, r * 0.9f, r * 0.5f, white);
        C2D_DrawCircleSolid(cx - r * 0.33f, cy - r * 0.12f, 0.5f, r * 0.24f, dark);
        C2D_DrawCircleSolid(cx + r * 0.33f, cy - r * 0.12f, 0.5f, r * 0.24f, dark);
        C2D_DrawTriangle(cx, cy + r * 0.12f, dark, cx - r * 0.1f, cy + r * 0.32f, dark, cx + r * 0.1f, cy + r * 0.32f, dark, 0.5f);
        for (int t = -1; t <= 1; t++) C2D_DrawRectSolid(cx + t * r * 0.22f - r * 0.03f, cy + r * 0.55f, 0.5f, r * 0.06f, r * 0.28f, dark);
        break;
    case 2:   // shocked: wide eyes, O mouth
        C2D_DrawCircleSolid(cx, cy, 0.5f, r, face);
        C2D_DrawCircleSolid(cx - e, cy - r * 0.25f, 0.5f, r * 0.14f, ink);
        C2D_DrawCircleSolid(cx + e, cy - r * 0.25f, 0.5f, r * 0.14f, ink);
        C2D_DrawEllipseSolid(cx - r * 0.2f, cy + r * 0.1f, 0.5f, r * 0.4f, r * 0.5f, ink);
        break;
    case 3: { // fire
        u32 o = C2D_Color32(0xFF, 0x6A, 0x10, a), y = C2D_Color32(0xFF, 0xD4, 0x30, a);
        C2D_DrawCircleSolid(cx, cy + r * 0.35f, 0.5f, r * 0.62f, o);
        C2D_DrawTriangle(cx - r * 0.62f, cy + r * 0.3f, o, cx + r * 0.62f, cy + r * 0.3f, o, cx + r * 0.1f, cy - r, o, 0.5f);
        C2D_DrawTriangle(cx - r * 0.62f, cy + r * 0.3f, o, cx - r * 0.1f, cy + r * 0.3f, o, cx - r * 0.55f, cy - r * 0.35f, o, 0.5f);
        C2D_DrawCircleSolid(cx, cy + r * 0.45f, 0.5f, r * 0.32f, y);
        C2D_DrawTriangle(cx - r * 0.32f, cy + r * 0.4f, y, cx + r * 0.32f, cy + r * 0.4f, y, cx, cy - r * 0.25f, y, 0.5f);
        break; }
    case 4:   // question
        C2D_DrawCircleSolid(cx, cy, 0.5f, r, C2D_Color32(0x4A, 0x7B, 0xE8, a));
        text(cx, cy - r * 0.78f, r / 13.0f, C2D_Color32(0xFF, 0xFF, 0xFF, a), C2D_AlignCenter, 0, "?");
        break;
    case 5:   // sad: dot eyes, frown, a tear
        C2D_DrawCircleSolid(cx, cy, 0.5f, r, face);
        C2D_DrawCircleSolid(cx - e, cy - r * 0.2f, 0.5f, r * 0.11f, ink);
        C2D_DrawCircleSolid(cx + e, cy - r * 0.2f, 0.5f, r * 0.11f, ink);
        C2D_DrawEllipseSolid(cx - r * 0.4f, cy + r * 0.28f, 0.5f, r * 0.8f, r * 0.5f, ink);
        C2D_DrawEllipseSolid(cx - r * 0.34f, cy + r * 0.36f, 0.5f, r * 0.68f, r * 0.5f, face);   // hollow out: a frown
        C2D_DrawCircleSolid(cx + e + r * 0.05f, cy + r * 0.05f, 0.5f, r * 0.1f, C2D_Color32(0x5A, 0xB4, 0xFF, a));
        break;
    default:  // heart
        { u32 h = C2D_Color32(0xFF, 0x3D, 0x6E, a);
          C2D_DrawCircleSolid(cx - r * 0.42f, cy - r * 0.22f, 0.5f, r * 0.5f, h);
          C2D_DrawCircleSolid(cx + r * 0.42f, cy - r * 0.22f, 0.5f, r * 0.5f, h);
          C2D_DrawTriangle(cx - r * 0.9f, cy - r * 0.05f, h, cx + r * 0.9f, cy - r * 0.05f, h, cx, cy + r * 0.85f, h, 0.5f); }
        break;
    }
}

static void draw_reactions(void) {
    const ProgramInfo* pi = player_program();
    if (!pi || !pi->video_key[0]) return;
    double pos = pi->seek_start + ((double)player_clock_ms() - pi->start_pts) / 1000.0;   // seconds into the tape
    if (strcmp(reactions_key, pi->video_key)) return;
    if (!cfg_reacts) return;                         // Settings: reactions off
    for (int i = 0; i < reaction_n; i++) {
        Reaction* r = &reactions[i];
        double age = pos - r->t;
        if (age < 0 || age > 3) continue;
        // Each reaction gets its own spot across the right side of the picture, a
        // staggered start and a little sway: several at once read as several.
        u32 hsh = (u32)i * 2654435761u;
        float x = 236 + (float)(hsh % 148) + sinf((float)age * 3.0f + (float)(i % 7)) * 5.0f;
        float y = 214 - (float)((hsh >> 9) % 26) - (float)(age * 42);
        int k = reaction_index(r->emoji);
        if (k >= 0) draw_react_icon(k, x, y, 11, (u8)(255 * (1 - age / 3)));
    }
}

// ---- broadcast look -------------------------------------------------------
#define VCR_GREEN C2D_Color32(0x6C, 0xFF, 0x6C, 0xFF)
// VCR-style on-screen text: bright green with a hard black drop shadow.
static void vcr_text(float x, float y, float size, u32 align, const char* fmt, ...) {
    char b[160]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    rtext(x + 2, y + 2, size, C2D_Color32(0, 0, 0, 0xD0), align, 0, "%s", b);
    rtext(x, y, size, VCR_GREEN, align, 0, "%s", b);
}
static bool crawl_drawn;               // a bulletin crawl is on screen this frame (captions sit above it)
// A news-bulletin crawl: red tag on the left, short text crawling right to left.
static void bulletin(float y, const char* msg) {
    float tw = text_width(0.5f, msg), period = tw + 120;
    crawl_drawn = true;
    float off = fmodf((osGetTime() % 600000) / 1000.0f * 55.0f, period);
    rect(0, y - 2, 400, 2, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
    rect(0, y, 400, 26, C2D_Color32(0x10, 0x18, 0x3A, 0xF0));
    rect(0, y + 26, 400, 2, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
    text(400 - off, y + 4, 0.5f, COL_TEXT, 0, 0, "%s", msg);
    if (400 - off + period < 400) text(400 - off + period, y + 4, 0.5f, COL_TEXT, 0, 0, "%s", msg);
    float z = zlayer; zlayer = 0.42f;                              // the tag sits on top of the crawl
    rect(0, y, 86, 26, C2D_Color32(0xC8, 0x22, 0x22, 0xFF));
    rect(86, y, 4, 26, C2D_Color32(0x7A, 0x10, 0x10, 0xFF));
    text(43, y + 5, 0.46f, C2D_Color32(0xFF, 0xF4, 0xD0, 0xFF), C2D_AlignCenter, 0, "BULLETIN");
    zlayer = z;
}
// A beveled title card (old station caption box).
static void title_card(float cx, float y, const char* msg) {
    float w = text_width(0.48f, msg) + 28, x = cx - w / 2;
    float zt = zlayer; zlayer = 0.45f;
    rect(x - 3, y - 3, w + 6, 30, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));     // gold frame
    rect(x - 1, y - 1, w + 2, 26, C2D_Color32(0x5A, 0x44, 0x10, 0xFF));
    rect(x, y, w, 24, C2D_Color32(0x10, 0x18, 0x3A, 0xF4));
    rect(x, y, w, 2, C2D_Color32(0x40, 0x50, 0x90, 0xFF));                  // top bevel
    text(cx, y + 4, 0.48f, COL_TEXT, C2D_AlignCenter, 0, "%s", msg);
    zlayer = zt;
}

// Captions (Settings > SOUND > Captions): the line for this moment of the tape, white
// on dark boxes at the bottom of the picture, above any crawl or lower third.
static void draw_captions(float bottom) {
    if (!cfg_captions || !player_has_video() || player_state() != PLAYER_PLAYING) return;
    const ProgramInfo* pi = player_program();
    if (!pi || !pi->tape_url[0]) return;
    static char cap[CAP_TEXT_MAX + 1];
    const char* t = NULL;
    LightLock_Lock(&cap_lock);
    if (!strcmp(cap_for, pi->tape_url))
        t = caps_at(&cap_set, pi->seek_start * 1000.0 + ((double)player_clock_ms() - pi->start_pts));
    if (t) snprintf(cap, sizeof(cap), "%s", t);
    LightLock_Unlock(&cap_lock);
    if (!t) return;
    // Word-wrap to the screen (3 lines at most), keeping the file's own line breaks.
    const float size = 0.5f, maxw = 380, lh = 17;
    static char lines[3][CAP_TEXT_MAX + 1], cur[CAP_TEXT_MAX + 1], tryl[2 * CAP_TEXT_MAX + 4];
    int nl = 0;
    char* save = NULL;
    for (char* part = strtok_r(cap, "\n", &save); part && nl < 3; part = strtok_r(NULL, "\n", &save)) {
        cur[0] = 0;
        for (char* w = part; *w && nl < 3;) {
            while (*w == ' ') w++;
            if (!*w) break;
            int wl = (int)strcspn(w, " ");
            snprintf(tryl, sizeof(tryl), "%s%s%.*s", cur, cur[0] ? " " : "", wl, w);
            if (cur[0] && text_width(size, tryl) > maxw) {
                memcpy(lines[nl++], cur, sizeof(cur));
                snprintf(cur, sizeof(cur), "%.*s", wl, w);
            } else {
                size_t k = strlen(tryl);
                if (k > CAP_TEXT_MAX) k = CAP_TEXT_MAX;
                memcpy(cur, tryl, k); cur[k] = 0;
            }
            w += wl;
        }
        if (cur[0] && nl < 3) memcpy(lines[nl++], cur, sizeof(cur));
    }
    float z = zlayer; zlayer = 0.4f;
    for (int i = 0; i < nl; i++) {
        float y = bottom - (nl - i) * lh;
        float w = text_width(size, lines[i]);
        rect(200 - w / 2 - 5, y - 1, w + 10, lh, C2D_Color32(0, 0, 0, 0xB8));
        text(200, y, size, C2D_Color32(0xFF, 0xFF, 0xFF, 0xFF), C2D_AlignCenter, 0, "%s", lines[i]);
    }
    zlayer = z;
}

static void draw_link_card(void);
static void draw_top(void) {
    if (link_active()) { draw_link_card(); return; }
    PlayerState st = player_state();
    const ProgramInfo* pi = player_program();
    const CardSet* cs = player_cards();
    crawl_drawn = false;
    Channel* shown = chan_at(tuned);

    if (player_has_video()) {
        float fx, fy, kx, ky;
        player_frame_geom(&fx, &fy, &kx, &ky);           // GPU scales the tape to fit 400x240, correct shape
        if (cur_zoom > 1.001f) {                         // zoom around the picture's centre (edges fall off screen)
            C2D_Image im = player_frame();
            float iw = im.subtex->width, ih = im.subtex->height;
            float cx = fx + iw * kx / 2, cy = fy + ih * ky / 2;
            kx *= cur_zoom; ky *= cur_zoom;
            fx = cx - iw * kx / 2; fy = cy - ih * ky / 2;
        }
        C2D_DrawImageAt(player_frame(), fx, fy, 0.3f, NULL, kx, ky);
        draw_reactions();
    } else if (cs->active && pi) {
        // Station break: channel colour + bump cards, like the site.
        rect(0, 0, 400, 240, pi->color);
        u32 t = (player_clock_ms() - cs->start_pts) + cs->offset_ms;
        for (int i = 0; i < cs->count; i++) {
            if (t >= cs->cards[i].start_ms && t < cs->cards[i].end_ms) {
                text(200, 80, 0.9f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 360, "%s", cs->cards[i].text);
                break;
            }
        }
        text(200, 212, 0.5f, COL_TEXT, C2D_AlignCenter, 0, "%s  %s", pi->dial, pi->channel);
    } else if (player_sound_only()) {
        // SOUND ONLY: classic TV colour bars, a plaque saying why, and a little
        // handheld with a music note - the show goes on, just without the picture.
        static const u32 BARS[7] = { 0xFFC0C0C0, 0xFF00C0C0, 0xFFC0C000, 0xFF00C000, 0xFFC000C0, 0xFF0000C0, 0xFFC00000 };
        for (int k = 0; k < 7; k++) rect(k * 400.0f / 7, 0, 400.0f / 7 + 1, 150, BARS[k]);
        static const u32 LOW[7] = { 0xFFC00000, 0xFF131313, 0xFFC000C0, 0xFF131313, 0xFFC0C000, 0xFF131313, 0xFFC0C0C0 };
        for (int k = 0; k < 7; k++) rect(k * 400.0f / 7, 150, 400.0f / 7 + 1, 16, LOW[k]);
        rect(0, 166, 400, 74, C2D_Color32(0x13, 0x13, 0x18, 0xFF));
        // plaque
        rect(60, 34, 280, 96, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
        rect(63, 37, 274, 90, C2D_Color32(0x10, 0x18, 0x3A, 0xFF));
        text(228, 44, 0.72f, C2D_Color32(0xFF, 0xF4, 0xD0, 0xFF), C2D_AlignCenter, 0, "SOUND ONLY");
        text(228, 74, 0.38f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 196, "%s", player_sound_only());
        // a little handheld with a music note on its screen
        float hx = 76, hy = 50;
        rect(hx, hy, 36, 30, C2D_Color32(0x2A, 0x2A, 0x32, 0xFF)); rect(hx + 4, hy + 4, 28, 20, C2D_Color32(0x7C, 0xD3, 0xFF, 0xFF));
        rect(hx, hy + 31, 36, 32, C2D_Color32(0x33, 0x33, 0x3C, 0xFF)); rect(hx + 7, hy + 36, 22, 18, C2D_Color32(0x55, 0x58, 0x60, 0xFF));
        C2D_DrawCircleSolid(hx + 14, hy + 19, 0.5f, 3.2f, C2D_Color32(0x10, 0x18, 0x3A, 0xFF));
        rect(hx + 16.5f, hy + 8, 1.8f, 11, C2D_Color32(0x10, 0x18, 0x3A, 0xFF));
        rect(hx + 16.5f, hy + 8, 6, 2.2f, C2D_Color32(0x10, 0x18, 0x3A, 0xFF));
        // what's playing
        if (shown) text(200, 176, 0.55f, COL_TEXT, C2D_AlignCenter, 0, "CH %s  %s", shown->dial, fit(shown->name, 26));
        if (pi) text(200, 202, 0.45f, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF), C2D_AlignCenter, 0, "%s", fit(pi->title, 46));
    } else {
        rect(0, 0, 400, 240, COL_PANEL);
        // SPELUNKR in big letters, half-lost in the snow (drawn first, the snow over
        // it), and a big "Tuning..." riding on top of the static.
        rtext(200, 62, 1.55f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
        text(200, atlas_usable("SPELUNKR") ? 122 : 112, 0.38f, COL_DIM, C2D_AlignCenter, 0, "unofficial for 3DS - watch at spelunkr.tv");   // (below the taller VCR logo)
        float zs = zlayer; zlayer = 0.1f;
        static u32 xs = 0x2545F491;                          // xorshift (rand()'s low bits streak diagonally)
        for (int i = 0; i < 230; i++) {
            xs ^= xs << 13; xs ^= xs >> 17; xs ^= xs << 5;
            u8 g = 60 + (xs >> 24) % 140;
            float sz = (xs & 1) ? 3 : 2;
            rect((float)((xs >> 3) % 400), (float)((xs >> 12) % 240), sz, sz, C2D_Color32(g, g, (u8)(g + 20 > 255 ? 255 : g + 20), 0xB8));
        }
        static float roll;                                   // a faint rolling band, like an old set
        roll += 0.6f; if (roll > 260) roll = -20;
        rect(0, roll, 400, 14, C2D_Color32(0xFF, 0xFF, 0xFF, 0x0C));
        zlayer = 0.2f;
        const char* msg = player_message();
        bool tuning_now = false;
        if (!guide_loaded) msg = guide_failed ? "Can't reach spelunkr.tv - check your Wi-Fi.\nPress A to try again." : "Loading the guide...";
        else if (!msg || !*msg || !strncmp(msg, "Tuning", 6) || !strncmp(msg, "Buffering", 9)) tuning_now = true;
        if (tuning_now) {
            // dots grow then shrink: "", ".", "..", "...", "..", "."; the word stays put
            static const int DOTS[6] = { 0, 1, 2, 3, 2, 1 };
            int nd = DOTS[(osGetTime() / 380) % 6];
            float full = rtext_width(0.85f, "Tuning...");
            float x0 = 200 - full / 2;
            rtext(x0 + 2, 150, 0.85f, C2D_Color32(0, 0, 0, 0xC0), 0, 0, "Tuning%.*s", nd, "...");   // shadow
            rtext(x0, 148, 0.85f, COL_TEXT, 0, 0, "Tuning%.*s", nd, "...");
        } else {
            text(200, 150, 0.5f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 360, "%s", msg);
        }
        zlayer = zs;
    }

    if (osGetTime() < surf_until) {                   // channels flicking past: TV snow
        static u32 xs2 = 0x1234567;
        rect(0, 0, 400, 240, C2D_Color32(0x18, 0x18, 0x20, 0xC0));
        for (int i = 0; i < 260; i++) {
            xs2 ^= xs2 << 13; xs2 ^= xs2 >> 17; xs2 ^= xs2 << 5;
            u8 g = 90 + (xs2 >> 24) % 150;
            rect((float)((xs2 >> 3) % 400), (float)((xs2 >> 12) % 240), 3, 2, C2D_Color32(g, g, g, 0xE0));
        }
    }
    if (sleep_ended) {
        rect(0, 0, 400, 240, C2D_Color32(0, 0, 0, 0xFF));
        text(200, 96, 0.9f, COL_ACCENT, C2D_AlignCenter, 0, "Goodnight");
        text(200, 130, 0.45f, COL_DIM, C2D_AlignCenter, 0, "The sleep timer stopped playback. Press A on a channel to watch again.");
    }
    if (0) {   // clock + battery (removed: didn't look good)
        u64 lm = unix_ms_local() / 60000;
        int mins = (int)(lm % 1440);
        char bars[16] = "";
        for (int b = 0; b < 5; b++) strcat(bars, b < batt_lvl ? "|" : ".");
        rect(300, 4, 96, 18, COL_OSD);
        text(348, 6, 0.42f, batt_lvl <= 1 && !batt_chg ? C2D_Color32(0xFF, 0x7A, 0x6A, 0xFF) : COL_TEXT, C2D_AlignCenter, 0,
             "%d:%02d%c  [%s]%s", (mins / 60) % 12 ? (mins / 60) % 12 : 12, mins % 60, mins < 720 ? 'a' : 'p', bars, batt_chg ? "+" : "");
    }
    // ---- Broadcast-style overlays: VCR on-screen text, a bulletin crawl, title cards.
    // All drawn above the picture / tuning snow and its rolling scan line.
    float z_over = zlayer; zlayer = 0.3f;
    if (player_paused()) {                                       // VCR pause
        vcr_text(14, 12, 0.8f, 0, "PAUSE");
        float px = 14 + text_width(0.8f, "PAUSE") + 10;
        for (int k = 0; k < 2; k++) {
            rect(px + k * 9 + 2, 16, 5, 18, C2D_Color32(0, 0, 0, 0xC0));
            rect(px + k * 9, 14, 5, 18, VCR_GREEN);
        }
    }
    if (!wifi_ok) vcr_text(14, player_paused() ? 40 : 12, 0.6f, 0, "NO SIGNAL");
    if (cfg_stats) {                                  // stats mode: how long this load / stall has taken
        static u64 wait_since;
        static u32 timer_for = 0xFFFFFFFF;
        PlayerState ps = player_state();
        bool waiting = ps == PLAYER_CONNECTING || ps == PLAYER_BUFFERING;
        if (timer_for != tune_seq) { timer_for = tune_seq; wait_since = 0; }   // any tune (refresh too): from 0
        if (waiting && !wait_since) wait_since = osGetTime();
        if (!waiting) wait_since = 0;
        if (wait_since) {
            u64 ms = osGetTime() - wait_since;
            vcr_text(390, 191, 0.5f, C2D_AlignRight, "%llu:%02llu.%llu", ms / 60000, (ms / 1000) % 60, (ms / 100) % 10);   // inside the lower third, right side
        }
    }
    if (player_slideshow() && player_state() == PLAYER_PLAYING) vcr_text(14, 12, 0.5f, 0, "SLIDESHOW");
    bool osd_on = shown && osGetTime() < osd_until;              // the big "CH 12": its usual few seconds
    // The lower-third banner stays while a channel is tuning, then 3 s more once
    // the picture is up - the big CH number has gone by then, so nothing doubles up.
    static u64 banner_hold;
    static PlayerState last_st = PLAYER_IDLE;
    bool tuning_in = (st == PLAYER_CONNECTING || st == PLAYER_BUFFERING) && !player_rebuffering();
    if (st == PLAYER_PLAYING && last_st != PLAYER_PLAYING) banner_hold = osGetTime() + 3000;
    last_st = st;
    bool banner_on = shown && (osd_on || tuning_in || osGetTime() < banner_hold);
    float crawl_y = banner_on ? 158 : 206;                       // above the (slimmer) lower third when it's up
    {   // a long tune: say so (briefly), so it doesn't look stuck
        static u64 since; static char for_id[48];
        PlayerState ps = player_state();
        bool tuning = ps == PLAYER_CONNECTING || (ps == PLAYER_BUFFERING && !player_program());
        if (strcmp(for_id, tuned_id)) { snprintf(for_id, sizeof(for_id), "%s", tuned_id); since = 0; }
        if (tuning && !since) since = osGetTime();
        if (!tuning) since = 0;
        if (since && osGetTime() - since > 15000 && !player_notice())
            bulletin(crawl_y, "STILL TUNING IN - big tape or slow server. Hang tight!");
    }
    static char bq_show[160];
    const char* nt = player_notice();                 // slow server, slideshow...
    if (nt && !sleep_ended) bulletin(crawl_y, nt);
    else if (tuning_in && tune_t0 && osGetTime() - tune_t0 > 20000 && tuner_index_large())   // slow AND a bigger-than-average tape
        bulletin(crawl_y, "A long tape - this one takes a little longer to tune in.");
    else if (upd_state == UPD_AVAILABLE && st == PLAYER_PLAYING && (!upd_seen_at || osGetTime() - upd_seen_at < 25000)) {
        if (!upd_seen_at) upd_seen_at = osGetTime();   // a new version: say so for 25 s, once per launch
        char m[120];
        if (upd_is_cia()) snprintf(m, sizeof(m), "UPDATE: SPELUNKR %s is out - press SELECT to install it.", upd_rel.tag);
        else snprintf(m, sizeof(m), "UPDATE: SPELUNKR %s is out - get it at " UPD_PAGE, upd_rel.tag);
        bulletin(crawl_y, m);
    }
    else if (bulletin_current(bq_show, sizeof(bq_show))) bulletin(crawl_y, bq_show);   // Wi-Fi, new channels...
    else {                                            // battery low (1 bar or less, not charging): a bulletin now and then
        static u64 batt_shown;
        bool low = batt_lvl <= 1 && !batt_chg;
        if (low && (!batt_shown || osGetTime() - batt_shown > 300000)) batt_shown = osGetTime();
        if (low && osGetTime() - batt_shown < 12000) bulletin(crawl_y, "LOW BATTERY - plug in soon to keep watching.");
    }
    draw_captions(banner_on ? (crawl_drawn ? 154 : 186) : (crawl_drawn ? 202 : 236));
    if (osGetTime() < toast_until) title_card(200, 116, toast);   // below the SPELUNKR logo on the tuning screen
    if (st == PLAYER_BUFFERING && player_rebuffering() && (osGetTime() / 500) % 2)
        vcr_text(386, 12, 0.55f, C2D_AlignRight, "BUFFERING");

    if (osGetTime() < sync_osd_until) {
        int o = player_av_offset();
        vcr_text(200, 96, 0.6f, C2D_AlignCenter, "SYNC  %s%d ms", o > 0 ? "+" : "", o);
        vcr_text(200, 122, 0.4f, C2D_AlignCenter, "picture %s", o >= 0 ? "earlier" : "later");
    }
    if (osGetTime() < zoom_osd_until) vcr_text(200, 100, 0.65f, C2D_AlignCenter, "ZOOM %.1fx", cur_zoom);
    if (osGetTime() < vol_osd_until) {                           // VCR volume bar
        float v = player_volume();
        int bars = (int)(v * 4 + 0.5f);                          // 1x..4x -> 4..16 bars
        vcr_text(80, 134, 0.6f, 0, "VOLUME");
        for (int k = 0; k < 16; k++) {
            float bx = 186 + k * 8;
            rect(bx + 2, 140, 5, 14, C2D_Color32(0, 0, 0, 0xB0));
            if (k < bars) rect(bx, 138, 5, 14, VCR_GREEN);
            else rect(bx, 144, 5, 4, VCR_GREEN);
        }
    }

    // Channel: a big VCR "CH 12" up top (briefly), and a broadcast lower third with the name.
    // (VCR font: its glyphs carry more space above them, so the CH number moves up and right, nearer the corner)
    float chx = atlas_usable("CH") ? 394 : 386, chy = atlas_usable("CH") ? 0 : 10;
    if (rc_digits[0]) {                                            // typing a channel number: VCR-style, with a blinking cursor
        vcr_text(chx, chy, 1.1f, C2D_AlignRight, "CH %s%s", rc_digits, (osGetTime() / 400) % 2 ? "_" : " ");
    } else if (osd_on) vcr_text(chx, chy, 1.1f, C2D_AlignRight, "CH %s", shown->dial);
    if (banner_on) {
        // A slim lower third that floats above the bottom edge (the picture shows
        // underneath it): gold rule, 36 px navy bar, red tab, name in the retro font.
        rect(0, 188, 400, 2, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
        rect(0, 190, 400, 36, C2D_Color32(0x10, 0x18, 0x3A, 0xE8));
        rect(0, 190, 6, 36, C2D_Color32(0xC8, 0x2A, 0x2A, 0xFF));
        rtext(14, 190, 0.5f, COL_TEXT, 0, 0, "%s", fit(shown->name, 34));
        // While tuning: the tuner's title as soon as it has one (straight from the timetable
        // row being tuned - what the NOW tab shows), the guide's until then.
        const char* title = (pi && (!tuning_in || pi->title[0])) ? pi->title : shown->now;
        if (tuning_in && title == shown->now && !strcmp(title, "Station break")) title = "";   // (wait the second for the tuner's word)
        dtext(14, 210, 0.42f, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF), "%s", fit(title, 54));
    }
    zlayer = z_over;

}

// ---------------------------------------------------------------------------
// Bottom screen

static void draw_lock_tag(void) {
    if (!ctl_locked) return;
    float z = zlayer; zlayer = 0.45f;                  // (0.5 put its text right at the GPU's depth limit)
    rect(262, 28, 56, 14, C2D_Color32(0xC8, 0x22, 0x22, 0xF0));
    text(290, 28, 0.38f, C2D_Color32(0xFF, 0xF4, 0xD0, 0xFF), C2D_AlignCenter, 0, "LOCKED");
    zlayer = z;
}
static void draw_tabs(void) {
    rect(0, 0, 320, 26, COL_PANEL);
    for (int i = 0; i < TAB_COUNT; i++) {
        float x = i * (320.0f / TAB_COUNT);
        if (i == tab) rect(x, 22, 320.0f / TAB_COUNT, 4, COL_ACCENT);
        text(x + 160.0f / TAB_COUNT, 5, TAB_COUNT > 4 ? 0.44f : 0.5f, i == tab ? COL_ACCENT : COL_DIM, C2D_AlignCenter, 0, "%s", tab_name(i));
    }
}

#define ROW_H 38
#define LIST_Y 28
#define VISIBLE_ROWS 5

// Refresh every guide row (and the lineup) now: the REFRESH button, and when
// Wi-Fi comes back or the console wakes up.
static void guide_refresh_all(const char* why) {
    LightLock_Lock(&dlock);
    for (int i = 0; i < guide_n; i++) guide[i].end_ms = 0;          // all stale: the worker redoes them
    LightLock_Unlock(&dlock);
    want_guide = true;
    log_printf("guide: refresh all (%s)", why);
}

static void draw_guide(void) {
    // Auto-scroll: after 6 s without input, the list rolls by slowly, pauses at
    // the bottom, then starts over from the top - like the old cable guide.
    if (cfg_autoscroll && guide_loaded && guide_n > VISIBLE_ROWS && osGetTime() - last_input > 6000) {
        static u64 hold_until;
        scroll_free = true;
        if (osGetTime() > hold_until) {
            guide_frac += 0.45f;
            if (guide_frac >= ROW_H) { guide_frac -= ROW_H; guide_scroll++; }
            if (guide_scroll >= guide_n - VISIBLE_ROWS) { guide_scroll = guide_n - VISIBLE_ROWS; guide_frac = 0; hold_until = osGetTime() + 2500; }
        } else if (guide_scroll >= guide_n - VISIBLE_ROWS && osGetTime() + 100 > hold_until) { guide_scroll = 0; guide_frac = 0; hold_until = osGetTime() + 1500; }
    }
    if (!guide_loaded) {
        text(160, 110, 0.5f, COL_DIM, C2D_AlignCenter, 0, guide_failed ? "Guide unavailable" : "Loading guide...");
        return;
    }
    int focus = cursor >= 0 ? cursor : tuned;
    if (!scroll_free) {
        if (focus < guide_scroll) guide_scroll = focus;
        if (focus >= guide_scroll + VISIBLE_ROWS) guide_scroll = focus - VISIBLE_ROWS + 1;
    }
    if (guide_scroll > guide_n - VISIBLE_ROWS) guide_scroll = guide_n - VISIBLE_ROWS;
    if (guide_scroll < 0) guide_scroll = 0;

    u64 now = server_now();
    if (!scroll_free) guide_frac = 0;
    for (int r = 0; r <= VISIBLE_ROWS; r++) {
        int i = guide_scroll + r;
        Channel* ch = chan_at(i);
        if (!ch) break;
        float y = LIST_Y + r * ROW_H - guide_frac;
        if (y >= 218) break;                          // the bars drawn on top hide any overflow
        if (y + ROW_H <= LIST_Y) continue;
        rect(0, y, 320, ROW_H - 2, i == focus ? COL_ROW : COL_PANEL);
        rect(0, y, 5, ROW_H - 2, ch->color);
        text(12, y + 6, 0.75f, i == tuned ? COL_ACCENT : COL_TEXT, 0, 0, "%s", ch->dial);
        if (i == tuned) rect(12, y + 30, 32, 2, COL_ACCENT);         // the channel that's on
        bool fav = chan_fav(ch->id);
        text(52, y + 3, 0.5f, COL_TEXT, 0, 0, "%s%s", fav ? "\xE2\x98\x85 " : "", fit(ch->name, fav ? 23 : 26));
        if (guide_view == 0) {
            // (an end time in the past or more than a day away is a bad value: show nothing)
            int mins = (ch->end_ms > now && ch->end_ms - now < 24ULL * 3600 * 1000) ? (int)((ch->end_ms - now) / 60000) : -1;
            char left[16] = "";
            if (mins >= 0) snprintf(left, sizeof(left), "  %dm", mins);
            if (ch->watching > 0) text(314, y + 3, 0.42f, COL_DIM, C2D_AlignRight, 0, "%d watching%s", ch->watching, left);
            else if (mins >= 0) text(314, y + 3, 0.42f, COL_DIM, C2D_AlignRight, 0, "%dm left", mins);
            bool fs = fav_is(ch->now);                       // a favorite show: starred in gold
            text(52, y + 19, 0.45f, fs ? COL_ACCENT : COL_DIM, 0, 0, "%s%s", fs ? "\xE2\x98\x85 " : "", fit(ch->now, fs ? 38 : 40));
        } else {
            char at[24] = "next";
            if (ch->next_at > now) {
                s64 loc = (s64)ch->next_at - ((s64)now - (s64)unix_ms_local());    // to the 3DS's clock
                int mins = (int)((loc / 60000) % 1440); if (mins < 0) mins += 1440;
                snprintf(at, sizeof(at), "at %d:%02d%c", (mins / 60) % 12 ? (mins / 60) % 12 : 12, mins % 60, mins < 720 ? 'a' : 'p');
            }
            text(314, y + 3, 0.42f, COL_ACCENT, C2D_AlignRight, 0, "%s", at);
            bool fs = ch->next[0] && fav_is(ch->next);
            text(52, y + 19, 0.45f, fs ? COL_ACCENT : COL_DIM, 0, 0, "%s%s", fs ? "\xE2\x98\x85 " : "", ch->next[0] ? fit(ch->next, fs ? 38 : 40) : "-");
        }
    }
    zlayer = 0.3f;                                       // bars above the list
    rect(0, 218, 320, 22, COL_PANEL);
    rect(4, 220, 72, 17, COL_ROW);                       // NOW | NEXT switch (or swipe sideways)
    rect(guide_view ? 40 : 4, 220, 36, 17, COL_ACCENT);
    text(22, 222, 0.38f, guide_view ? COL_DIM : COL_BG, C2D_AlignCenter, 0, "NOW");
    text(58, 222, 0.38f, guide_view ? COL_BG : COL_DIM, C2D_AlignCenter, 0, "NEXT");
    text(172, 222, 0.34f, COL_DIM, C2D_AlignCenter, 0, "A watch  X fav/hide  B last  Y pause");
    rect(262, 220, 54, 17, COL_ROW);                     // REFRESH: reload the whole guide now
    text(289, 222, 0.36f, COL_ACCENT, C2D_AlignCenter, 0, "REFRESH");
    draw_tabs();
    zlayer = 0;
}

static void draw_now(void) {
    bool preview = now_sel >= 0 && now_sel != tuned;
    Channel* ch = chan_at(preview ? now_sel : tuned);
    const ProgramInfo* pi = preview ? NULL : player_program();
    if (!ch) { text(160, 110, 0.5f, COL_DIM, C2D_AlignCenter, 0, "Nothing tuned yet"); return; }

    // About this channel: a box that slowly scrolls down and back up when the
    // text doesn't fit. Drawn first; everything else covers its overflow.
    const float DY = 120, DH = 66;
    if (ch->desc[0]) {
        float tw = text_width(0.42f, ch->desc);
        float lines = ceilf(tw * 1.03f / 296.0f);                  // (wrapping wastes a little per line)
        float th = lines * 12.6f, over = th - DH;
        if (over <= 6) over = 0;                                  // fits (or nearly): no scrolling
        float off = 0;
        if (over > 0) {
            float run = over / 10.0f;                                 // 10 px per second
            float cycle = 3.0f + run + 3.0f + run;                    // hold, down, hold, up
            float t = fmodf((osGetTime() % 3600000) / 1000.0f, cycle);
            off = t < 3 ? 0 : t < 3 + run ? (t - 3) * 10 : t < 6 + run ? over : over - (t - 6 - run) * 10;
        }
        text(12, DY + 2 - off, 0.42f, COL_DIM, C2D_WordWrap, 296, "%s", ch->desc);
    }
    zlayer = 0.25f;
    rect(0, 26, 320, DY - 26, COL_BG);                               // cover what scrolled out
    rect(0, DY + DH, 320, 240 - DY - DH, COL_BG);
    zlayer = 0.3f;

    rect(0, 28, 320, 4, ch->color);
    text(10, 36, 0.8f, COL_ACCENT, 0, 0, "%s", ch->dial);
    text(56, 40, 0.55f, COL_TEXT, 0, 0, "%s", fit(ch->name, 20));
    if (cfg_mode == 0 && ch->watching > 0) text(310, 36, 0.42f, COL_DIM, C2D_AlignRight, 0, "%d watching", ch->watching);
    if (sleep_at) {
        u64 left = sleep_at > osGetTime() ? sleep_at - osGetTime() : 0;
        text(310, 50, 0.4f, COL_ACCENT, C2D_AlignRight, 0, "Sleep in %llu min", (unsigned long long)(left / 60000 + 1));
    }
    const char* title = pi ? pi->title : ch->now;
    const char* year = pi ? pi->year : ch->year;
    text(10, 64, 0.55f, COL_TEXT, C2D_WordWrap, 300, "%s%s%s%s", fit(title, 80), *year ? " (" : "", year, *year ? ")" : "");
    if (pi && pi->dur_ms > 0) {
        // The bar is the whole program, not just the part since tuning in: into_ms is
        // how far into the program it already was when this channel started playing.
        u32 el = player_clock_ms() - pi->start_pts;
        if (el > pi->dur_ms) el = pi->dur_ms;
        u32 total = pi->into_ms + pi->dur_ms, at = pi->into_ms + el;
        float frac = total ? at / (float)total : 0.0f;
        rect(10, 101, 300, 5, COL_ROW);
        rect(10, 101, 300 * frac, 5, COL_ACCENT);
        u64 sn = server_now();
        char ends[24] = "";
        if (ch->end_ms > sn && ch->end_ms - sn < 24ULL * 3600 * 1000) { char c[16]; clock_str(ch->end_ms, c, sizeof(c)); snprintf(ends, sizeof(ends), " - ends %s", c); }
        text(310, 107, 0.4f, COL_DIM, C2D_AlignRight, 0, "%lu of %lu min%s", (unsigned long)(at / 60000),
             (unsigned long)((total + 30000) / 60000), ends);
    }
    if (cfg_mode == 0 && !preview) {
        double kbs; u16 w, h; bool vok; u32 buf;
        player_stats(&kbs, &w, &h, &vok, &buf);
        (void)kbs; (void)buf; (void)h;
        if (w && !vok) text(10, 107, 0.38f, COL_DIM, 0, 0, "Picture too big for the 3DS - sound only");
    }
    if (ch->next[0]) {                               // what's on after this, at the bottom
        u64 now = server_now();
        rect(6, 190, 308, 30, COL_PANEL);
        text(12, 191, 0.38f, COL_ACCENT, 0, 0, "UP NEXT");
        if (ch->next_at > now) text(308, 191, 0.38f, COL_DIM, C2D_AlignRight, 0, "in %d min", (int)((ch->next_at - now) / 60000) + 1);
        text(12, 204, 0.45f, COL_TEXT, 0, 0, "%s", fit(ch->next, 42));
    }
    if (preview) {                                   // browsing with Up/Down
        rect(0, 224, 320, 16, COL_ACCENT);
        text(160, 225, 0.4f, COL_BG, C2D_AlignCenter, 0, "PREVIEW - press A to watch CH %s", ch->dial);
    }
    zlayer = 0;
}

static void draw_chat_direct(void) {
    Channel* ch = chan_at(tuned);
    text(160, 60, 0.6f, COL_ACCENT, C2D_AlignCenter, 0, "Spelunkr chat lives on Discord");
    text(160, 90, 0.48f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 290,
         "Every channel has its own room (#%s%s%s). Reading it on the 3DS is next on the list; for now you can see what people are reacting to right on the picture.",
         ch ? ch->dial : "", ch ? "-" : "", ch ? ch->id : "");
    if (ch && ch->watching > 0) text(160, 170, 0.55f, COL_DIM, C2D_AlignCenter, 0, "%d watching %s right now", ch->watching, fit(ch->name, 24));
}

// Live numbers about the stream (SELECT > Stats tab).
// Stats tab: are there captions for the tape on screen?
static void caption_status(char* out, size_t n) {
    const ProgramInfo* pi = player_program();
    if (!cfg_captions) { snprintf(out, n, "off (Settings > SOUND)"); return; }
    if (!pi || !pi->tape_url[0]) { snprintf(out, n, "-"); return; }
    LightLock_Lock(&cap_lock);
    if (strcmp(cap_for, pi->tape_url)) snprintf(out, n, "checking...");
    else snprintf(out, n, "%s", cap_status);
    LightLock_Unlock(&cap_lock);
}

static void draw_stats(void) {
    double kbs; u16 w, h; bool vok; u32 buf;
    player_stats(&kbs, &w, &h, &vok, &buf);
    float dfps, sfps, dms; u32 late;
    player_video_stats(&dfps, &sfps, &late, &dms);
    u32 gmax, hic, cj, cf, lmax;
    player_pace_stats(&gmax, &hic, &cj, &cf, &lmax);
    s64 lag = guide_server_ms && player_state() == PLAYER_PLAYING ? player_live_lag_ms((double)server_now()) : 0;   // (needs the synced clock)
    const ProgramInfo* pi = player_program();
    static const char* ST[] = { "idle", "connecting", "buffering", "playing", "error" };
    float y = 32;
    #define LINE(...) do { text(10, y, 0.44f, COL_TEXT, 0, 0, __VA_ARGS__); y += 17; } while (0)
    LINE("State: %s%s", ST[player_state() % 5], player_paused() ? " (paused)" : "");
    static u64 meter_at, meter_bytes; static float live_kbs;     // live meter: also while tuning
    u64 tnow = osGetTime();
    if (tnow - meter_at >= 500) {
        u64 b = http_total_bytes;
        if (meter_at) live_kbs = (float)(b - meter_bytes) / 1024.0f / ((tnow - meter_at) / 1000.0f);
        meter_at = tnow; meter_bytes = b;
    }
    if (live_kbs < 1 && buf > 15000) LINE("Network: idle (buffer full)");
    else LINE("Network: %.0f KB/s right now", live_kbs);
    LINE("  %.0f KB/s when downloading, %.1f s buffered", kbs, buf / 1000.0);
    LINE("Picture: %ux%u%s", w, h, vok ? "" : " (sound only)");
    LINE("Video: %.1f fps decoded, %.1f shown, %u skipped", dfps, sfps, late);
    LINE("Decoder: %.1f ms per frame", dms);
    LINE("Pacing: gap max %u ms, %u hiccups, loop %u ms", gmax, hic, lmax);
    LINE("Behind live: %.1f s", lag / 1000.0);
    LINE("Sync nudge %+d ms   volume %.1fx", player_av_offset(), player_volume());
    LINE("Tape: %s", pi ? fit(pi->video_key, 34) : "-");
    { char cs[96]; caption_status(cs, sizeof(cs)); LINE("Captions: %s", cs); }
    LINE("Wi-Fi: %s   v%s build %s", wifi_ok ? "ok" : "offline", APP_VERSION, BUILD_ID);
    #undef LINE
}

static void draw_chat(void) {
    if (cfg_mode == 0) {                             // react to this moment of the tape
        const ProgramInfo* rp = player_program();
        bool can = link_active() ? link_opt_can_react() : (rp && rp->video_key[0]);
        for (int i = 0; i < 7; i++) {
            float x = 6 + i * 44.5f;
            bool lit = react_flash == i && osGetTime() < react_flash_until;
            rect(x, 175, 41, 29, lit ? COL_ACCENT : COL_ROW);
            draw_react_icon(i, x + 20.5f, 189.5f, 10.5f, can ? 255 : 90);
        }
    }
    rect(0, 206, 320, 34, COL_PANEL);
    if (cfg_mode == 0) {
        Channel* ch = chan_at(tuned);
        text(160, 210, 0.42f, COL_ACCENT, C2D_AlignCenter, 0, "#%s%s%s  (live from Discord)", ch ? ch->dial : "", ch ? "-" : "", ch ? ch->id : "");
        u64 ago = chat_updated ? (osGetTime() - chat_updated) / 1000 : 0;
        char watch[24] = "";
        if (ch && ch->watching > 0) snprintf(watch, sizeof(watch), "%d watching - ", ch->watching);
        if (chat_refresh) text(160, 224, 0.36f, COL_ACCENT, C2D_AlignCenter, 0, "%sRefreshing...", watch);
        else text(160, 224, 0.36f, COL_DIM, C2D_AlignCenter, 0, "%sUpdated %llus ago - X refresh", watch, (unsigned long long)ago);
    } else text(160, 214, 0.5f, COL_ACCENT, C2D_AlignCenter, 0, "Tap here or press Y to chat");

    const u32 name_cols[6] = {      // C2D_Color32 is a function, so this table is built at run time
        C2D_Color32(0xFF, 0xD7, 0x40, 0xFF), C2D_Color32(0x7F, 0xD8, 0xFF, 0xFF), C2D_Color32(0xFF, 0x8F, 0xB5, 0xFF),
        C2D_Color32(0x9C, 0xF0, 0x8A, 0xFF), C2D_Color32(0xFF, 0xB0, 0x60, 0xFF), C2D_Color32(0xC6, 0xA8, 0xFF, 0xFF) };
    LightLock_Lock(&dlock);
    if (chat_scroll > chat_n - 1) chat_scroll = chat_n > 0 ? chat_n - 1 : 0;
    // Newest at the bottom, walking upward: name on its own line, message below.
    float y = 172;
    int start = chat_n - 1 - chat_scroll;
    for (int i = start; i >= 0 && y > 30; i--) {
        ChatMsg* m = &chat[i];
        int lines = (int)strlen(m->text) / 46 + 1;
        float h = 13 + lines * 13 + 6;
        y -= h;
        if (y < 28) break;
        u32 hsh = 5381;
        for (const char* c = m->user; *c; c++) hsh = hsh * 33 + (u8)*c;
        text(8, y, 0.42f, name_cols[hsh % 6], 0, 0, "%s", m->user);
        if (m->when[0]) text(312, y, 0.38f, COL_DIM, C2D_AlignRight, 0, "%s", m->when);
        text(8, y + 13, 0.44f, COL_TEXT, C2D_WordWrap, 304, "%s", m->text);
        rect(8, y + h - 3, 304, 1, COL_ROW);
    }
    if (chat_scroll > 0) text(312, 30, 0.38f, COL_DIM, C2D_AlignRight, 0, "older messages - Down for newest");
    if (chat_n == 0) text(160, 110, 0.5f, COL_DIM, C2D_AlignCenter, 0, "%s", cfg_mode == 0 ? (chat_status[0] ? chat_status : "Loading chat...") : "No messages yet");
    LightLock_Unlock(&dlock);
}

// ---------------------------------------------------------------------------
// Input

static void open_chat_keyboard(void) {
    if (tuned < 0 || cfg_mode == 0) return;
    if (!cfg_name[0]) {
        if (!keyboard("Pick a chat name", "", cfg_name, sizeof(cfg_name), 24)) return;
        config_save();
    }
    char msg[280];
    if (!keyboard("Say something...", "", msg, sizeof(msg), 200)) return;
    LightLock_Lock(&dlock);
    snprintf(post_text, sizeof(post_text), "%s", msg);
    post_pending = true;
    LightLock_Unlock(&dlock);
}

// ===================================================================== remote
// Shared actions (REMOTE tab, buttons, and keys use the same ones).

static int chan_index(const char* id) {
    for (int i = 0; i < guide_n; i++) if (!strcmp(guide[i].id, id)) return i;
    return -1;
}
static void chan_step(int d) {                       // channel up / down in guide order
    if (guide_n == 0) return;
    int base = tuned >= 0 ? tuned : 0;
    int i = ((base + d) % guide_n + guide_n) % guide_n;
    tune_now(i);
}
static void spelunk(void) {                          // random channel (not the one you're on)
    if (guide_n < 2) return;
    int i;
    do i = (int)(rand() % (unsigned)guide_n); while (i == tuned);
    snprintf(toast, sizeof(toast), "Spelunking... CH %s", guide[i].dial);
    toast_until = osGetTime() + 2000;
    tune_now(i);
}
static void last_channel(void) {
    int i = prev_id[0] ? chan_index(prev_id) : -1;
    if (i >= 0) tune_now(i);
    else { snprintf(toast, sizeof(toast), "No previous channel yet"); toast_until = osGetTime() + 1500; }
}
static void volume_step(int d) {
    if (link_active()) {                                // TV remote: the TV's volume
        link_cmd("VOL", d > 0 ? "+1" : "-1");
        snprintf(toast, sizeof(toast), "TV volume %s", d > 0 ? "up" : "down");
        toast_until = osGetTime() + 1200;
        return;
    }
    if (muted) { muted = false; }
    cfg_volume += d * 0.5f;
    if (cfg_volume < 1.0f) cfg_volume = 1.0f;
    if (cfg_volume > 4.0f) cfg_volume = 4.0f;
    player_set_volume(cfg_volume);
    vol_osd_until = osGetTime() + 1500;
    save_at = osGetTime() + 2000;
}
static void mute_toggle(void) {
    if (link_active()) {
        bool m = !link_host_muted();
        link_cmd("MUTE", m ? "1" : "0");
        snprintf(toast, sizeof(toast), m ? "TV muted" : "TV sound on");
        toast_until = osGetTime() + 1500;
        return;
    }
    muted = !muted;
    player_set_volume(muted ? 0.0f : cfg_volume);
    snprintf(toast, sizeof(toast), muted ? "Muted" : "Sound on");
    toast_until = osGetTime() + 1500;
}
static void sleep_cycle(void) {
    static const int SL[] = { 0, 15, 30, 60, 90 };
    int k = 0;
    for (int i = 0; i < 5; i++) if (SL[i] == cfg_sleep_min) k = i;
    cfg_sleep_min = SL[(k + 1) % 5];
    sleep_at = cfg_sleep_min ? osGetTime() + (u64)cfg_sleep_min * 60000 : 0;
    if (cfg_sleep_min) snprintf(toast, sizeof(toast), "Sleep timer: %d min", cfg_sleep_min);
    else snprintf(toast, sizeof(toast), "Sleep timer off");
    toast_until = osGetTime() + 1800;
}
// Brightness: real backlight levels 5..1 (gsp::Lcd opened just for the call),
// then darker software dim below the backlight's minimum.
static u32 orig_top_raw;
static bool bright_touched;
static void apply_brightness(void) {
    if (R_FAILED(gspLcdInit())) return;
    if (!bright_touched && cfg_bright < 0) { gspLcdExit(); return; }
    if (cfg_bright < 0) { if (orig_top_raw) GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_TOP, orig_top_raw); cfg_top = 0; }
    else {
        u32 hw = cfg_bright <= 4 ? (u32)(5 - cfg_bright) : 1;
        GSPLCD_SetBrightness(GSPLCD_SCREEN_TOP, hw);
        cfg_top = cfg_bright >= 5 ? cfg_bright - 4 : 0;
    }
    gspLcdExit();
    bright_touched = true;
}
static void bright_step(int d) {                    // d = +1 brighter, -1 dimmer
    int b = cfg_bright < 0 ? 2 : cfg_bright;        // from "system", start in the middle
    b -= d;
    if (b < 0) b = 0;
    if (b > 8) b = 8;
    cfg_bright = b;
    apply_brightness();
    if (b <= 4) snprintf(toast, sizeof(toast), "Brightness %d of 5", 5 - b);
    else snprintf(toast, sizeof(toast), "Extra dim %d of 4", b - 4);
    toast_until = osGetTime() + 1500;
    save_at = osGetTime() + 2000;
}
static const char* bright_label(void) {
    static char b[24];
    if (cfg_bright < 0) snprintf(b, sizeof(b), "System");
    else if (cfg_bright <= 4) snprintf(b, sizeof(b), "%d of 5", 5 - cfg_bright);
    else snprintf(b, sizeof(b), "Extra dim %d", cfg_bright - 4);
    return b;
}

// ---- remote-control look
typedef struct { float x, y, w, h; const char* label; int id; } RcButton;
enum { RC_0 = 0, RC_9 = 9, RC_LAST = 10, RC_OK, RC_CHUP, RC_CHDN, RC_VOLUP, RC_VOLDN, RC_SPELUNK, RC_FAV, RC_MUTE, RC_SLEEP, RC_BRDN, RC_BRUP, RC_STYLE };
static const RcButton RC[] = {
    { 8, 58, 56, 38, "1", 1 }, { 68, 58, 56, 38, "2", 2 }, { 128, 58, 56, 38, "3", 3 },
    { 8, 100, 56, 38, "4", 4 }, { 68, 100, 56, 38, "5", 5 }, { 128, 100, 56, 38, "6", 6 },
    { 8, 142, 56, 38, "7", 7 }, { 68, 142, 56, 38, "8", 8 }, { 128, 142, 56, 38, "9", 9 },
    { 8, 184, 56, 38, "LAST", RC_LAST }, { 68, 184, 56, 38, "0", 0 }, { 128, 184, 56, 38, "OK", RC_OK },
    { 194, 58, 58, 38, "CH +", RC_CHUP }, { 256, 58, 58, 38, "VOL +", RC_VOLUP },
    { 194, 100, 58, 38, "CH -", RC_CHDN }, { 256, 100, 58, 38, "VOL -", RC_VOLDN },
    { 194, 142, 120, 38, "SPELUNK", RC_SPELUNK },
    { 194, 184, 38, 38, "CC", RC_FAV }, { 235, 184, 38, 38, "MUTE", RC_MUTE }, { 276, 184, 38, 38, "SLP", RC_SLEEP },
    { 194, 30, 38, 24, "-", RC_BRDN }, { 235, 30, 38, 24, "+", RC_BRUP }, { 276, 30, 38, 24, "DIAL", RC_STYLE },
};
static u64 rc_digit_at;
static int rc_lit = -1;
static u64 rc_lit_until;

static void rc_enter(void) {                         // tune the typed channel number
    if (!rc_digits[0]) return;
    int found = -1;
    for (int i = 0; i < guide_n; i++) if (!strcmp(guide[i].dial, rc_digits)) found = i;
    if (found >= 0) tune_now(found);
    else { snprintf(toast, sizeof(toast), "No channel %s", rc_digits); toast_until = osGetTime() + 1800; }
    rc_digits[0] = 0;
}
static void rc_press(int id) {
    rc_lit = id; rc_lit_until = osGetTime() + 180;
    sfx_play(SFX_CLICK);
    if (id >= 0 && id <= 9) {
        size_t n = strlen(rc_digits);
        if (n >= 3) n = 0, rc_digits[0] = 0;
        rc_digits[n] = (char)('0' + id); rc_digits[n + 1] = 0;
        rc_digit_at = osGetTime();
        return;
    }
    switch (id) {
    case RC_OK:
        if (rc_digits[0]) rc_enter();
        else if (tuned >= 0) { snprintf(toast, sizeof(toast), "Refreshing CH %s", guide[tuned].dial); toast_until = osGetTime() + 1500; tune_now(tuned); }
        break;
    case RC_LAST: last_channel(); break;
    case RC_CHUP: chan_step(+1); break;              // CH + = next channel number
    case RC_CHDN: chan_step(-1); break;
    case RC_VOLUP: volume_step(+1); break;
    case RC_VOLDN: volume_step(-1); break;
    case RC_SPELUNK: spelunk(); break;
    case RC_FAV: // CC: captions on/off (profiles stay in Settings > APP > Profile)
        if (link_active()) {                          // TV remote: the TV's captions
            bool on = !link_opt_captions();
            link_cmd("CC", on ? "1" : "0");
            snprintf(toast, sizeof(toast), "TV captions %s", on ? "on" : "off");
            toast_until = osGetTime() + 1500;
            break;
        }
        cfg_captions = !cfg_captions;
        log_printf("settings: captions %s (remote)", cfg_captions ? "on" : "off");
        snprintf(toast, sizeof(toast), "Captions %s", cfg_captions ? "on" : "off");
        toast_until = osGetTime() + 1500;
        save_at = osGetTime() + 2000;                   // (the worker saves it)
        break;
    case RC_MUTE: mute_toggle(); break;
    case RC_SLEEP: sleep_cycle(); break;
    case RC_BRDN: bright_step(-1); break;
    case RC_BRUP: bright_step(+1); break;
    case RC_STYLE: cfg_remote = !cfg_remote; save_at = osGetTime() + 500; break;
    }
}

// ---- rotary-dial look
static float dial_angle;            // knob angle (radians), turned by dragging
static int dial_sel = -1;           // channel the dial points at
static u64 dial_release_at;         // tune shortly after you let go
static bool dial_dragging;
#define DIAL_CX 112
#define DIAL_CY 137
#define DIAL_R 76          // number ring (touch area)
#define DIAL_HUB 13        // knob center: SPELUNK
#define KNOB_R 40
#define DIAL_SLOTS 20      // numbers printed around the knob, fixed in place
#define SLOT_ANG 0.314159f // 18 degrees
static float knob_vis;     // drawn knob angle (eases toward the selected slot)
static int dial_group = -1; // which 20 channels the ring shows (-1: the group holding the current channel)
static int dial_group_of(int ch) { return ch < 0 ? 0 : ch / DIAL_SLOTS; }
static int dial_groups(void) { return guide_n ? (guide_n + DIAL_SLOTS - 1) / DIAL_SLOTS : 1; }

static void wood(float x, float y, float w, float h, u32 base) {
    rect(x, y, w, h, base);
    u8 r = (u8)(base & 0xFF), g = (u8)((base >> 8) & 0xFF), b = (u8)((base >> 16) & 0xFF);
    for (int i = 0; i < (int)(w / 7); i++) {                       // planks of slightly different tone
        int d = ((i * 37) % 11) - 5;
        rect(x + i * 7, y, 7, h, C2D_Color32((u8)(r + d), (u8)(g + d / 2), (u8)(b + d / 3), 0x30));
    }
    for (int k = 0; k < (int)(h / 9); k++) {                       // grain: wavy dark streaks
        float gy = y + 4 + k * 9;
        for (float gx = x; gx < x + w; gx += 10) {
            float off = sinf((gx + k * 31) * 0.045f) * 2.5f;
            rect(gx, gy + off, 10, 1, C2D_Color32((u8)(r * 0.72f), (u8)(g * 0.68f), (u8)(b * 0.65f), 0x70));
        }
    }
}
static void metal_button(float x, float y, float w, float h, const char* label, bool lit) {
    rect(x - 1, y - 1, w + 2, h + 2, C2D_Color32(0x22, 0x22, 0x26, 0xFF));          // dark rim
    for (int i = 0; i < (int)h; i++) {                                             // brushed metal, light at the top
        float t = i / h;
        u8 c = (u8)(lit ? 150 - t * 40 : 235 - t * 95);
        rect(x, y + i, w, 1, C2D_Color32(c, c, (u8)(c + 6 > 255 ? 255 : c + 6), 0xFF));
    }
    rect(x + 2, y + 1, w - 4, 1, C2D_Color32(0xFF, 0xFF, 0xFF, 0xB0));               // shine
    text(x + w / 2, y + h / 2 - 6, 0.34f, C2D_Color32(0x26, 0x26, 0x2C, 0xFF), C2D_AlignCenter, 0, "%s", label);
}

// Text that's too long for its box scrolls slowly, so you can read all of it.
// The parts outside the box are covered with the box's color (bg).
static void marquee(float x, float y, float w, float size, u32 color, u32 bg, const char* str) {
    float tw = text_width(size, str);
    if (tw <= w) { text(x, y, size, color, 0, 0, "%s", str); return; }
    float gap = 40, period = tw + gap;
    float secs = (osGetTime() - marquee_t0) / 1000.0f - 1.5f;   // from the start each channel change, after a pause
    float off = secs <= 0 ? 0 : fmodf(secs * 28.0f, period);
    text(x - off, y, size, color, 0, 0, "%s", str);
    text(x - off + period, y, size, color, 0, 0, "%s", str);
    float z = zlayer; zlayer = 0.2f;
    rect(x - tw - gap - 4, y - 2, tw + gap + 4, size * 34, bg);     // left of the box
    rect(x + w, y - 2, tw + gap + 4, size * 34, bg);                // right of the box
    zlayer = z;
}

static void draw_remote(void) {
    Channel* ch = chan_at(tuned);
    if (cfg_remote == 0) {
        // number display
        rect(8, 30, 176, 24, COL_PANEL);
        if (rc_digits[0]) text(16, 32, 0.6f, COL_ACCENT, 0, 0, "CH %s_", rc_digits);
        else if (ch) {
            char line[260];
            snprintf(line, sizeof(line), "CH %s  %s - %s", ch->dial, ch->name, ch->now);
            marquee(14, 33, 166, 0.5f, COL_TEXT, COL_BG, line);
        }
        for (size_t i = 0; i < sizeof(RC) / sizeof(RC[0]); i++) {
            const RcButton* b = &RC[i];
            bool lit = rc_lit == b->id && osGetTime() < rc_lit_until;
            u32 bg = b->id == RC_SPELUNK ? C2D_Color32(0xC8, 0x3A, 0x7A, 0xFF) : (b->id <= 9 ? COL_ROW : COL_PANEL);
            if (b->id == RC_MUTE && muted) bg = COL_ACCENT;
            if (b->id == RC_SLEEP && cfg_sleep_min) bg = COL_ACCENT;
            float zb = zlayer; zlayer = 0.3f;              // above the scrolling text
            rect(b->x, b->y, b->w, b->h, lit ? COL_ACCENT : bg);
            float sz = b->id <= 9 ? 0.75f : (b->w < 40 ? 0.4f : 0.5f);
            if (b->id == RC_BRDN || b->id == RC_BRUP) {      // a little sun + the sign
                float cx = b->x + 13, cy = b->y + b->h / 2, r = b->id == RC_BRUP ? 4.5f : 3.0f;
                u32 sc = lit ? COL_BG : C2D_Color32(0xFF, 0xD2, 0x3C, 0xFF);
                for (int k = 0; k < 8; k++) {
                    float a = k * 0.7854f;
                    C2D_DrawCircleSolid(cx + cosf(a) * (r + 3.5f), cy + sinf(a) * (r + 3.5f), 0.5f + zlayer, 1.2f, sc);
                }
                C2D_DrawCircleSolid(cx, cy, 0.5f + zlayer, r, sc);
                text(b->x + 29, b->y + b->h / 2 - 8, 0.5f, lit ? COL_BG : COL_TEXT, C2D_AlignCenter, 0, "%s", b->label);
            } else
            text(b->x + b->w / 2, b->y + b->h / 2 - sz * 15, sz, lit ? COL_BG : COL_TEXT, C2D_AlignCenter, 0, "%s", b->label);
            zlayer = zb;
        }
    } else {
        // Like the old wood-cabinet TV: wood paneling, channel numbers printed in a
        // ring around a turning chrome knob, a speaker grille and metal buttons.
        wood(0, 26, 320, 196, C2D_Color32(0x7A, 0x45, 0x22, 0xFF));
        rect(6, 54, 214, 164, C2D_Color32(0xC9, 0xA2, 0x5A, 0xFF));                  // gold trim
        wood(7, 55, 212, 162, C2D_Color32(0x5E, 0x33, 0x18, 0xFF));                  // inset panel
        int sel = dial_sel >= 0 ? dial_sel : (tuned >= 0 ? tuned : 0);
        if (dial_resync) { dial_resync = 0; dial_group = -1; dial_sel = -1; sel = tuned; }   // follow RAND / guide changes
        if (dial_group < 0 || dial_group >= dial_groups()) dial_group = dial_group_of(sel);
        int band = dial_group * DIAL_SLOTS;
        int in_band = guide_n - band < DIAL_SLOTS ? guide_n - band : DIAL_SLOTS;
        for (int k = 0; k < in_band; k++) {                                          // fixed numbers
            int ci = band + k;
            float a = -1.5708f + k * SLOT_ANG;
            float lx = DIAL_CX + cosf(a) * (DIAL_R - 10), ly = DIAL_CY + sinf(a) * (DIAL_R - 10);
            bool on = ci == sel;
            C2D_DrawCircleSolid(DIAL_CX + cosf(a) * (KNOB_R + 5), DIAL_CY + sinf(a) * (KNOB_R + 5), 0.45f, 1.2f, C2D_Color32(0xE8, 0xD8, 0xB0, 0xFF));
            text(lx, ly - 6, on ? 0.42f : 0.34f, on ? C2D_Color32(0xFF, 0xE0, 0x70, 0xFF) : C2D_Color32(0xF0, 0xE4, 0xC8, 0xFF), C2D_AlignCenter, 0, "%s", guide[ci].dial);
        }
        // knob: follows your finger while you turn it, else settles on the selected number
        float target = (sel >= band && sel < band + in_band) ? -1.5708f + (sel - band) * SLOT_ANG : knob_vis;
        if (dial_dragging) knob_vis = dial_angle;
        else { float d = target - knob_vis; while (d > 3.14159f) d -= 6.28318f; while (d < -3.14159f) d += 6.28318f; knob_vis += d * 0.3f; dial_angle = knob_vis; }
        for (int k = 0; k < 5; k++) {                                                 // chrome rim
            u8 g = (u8)(240 - k * 26);
            C2D_DrawCircleSolid(DIAL_CX, DIAL_CY, 0.46f + k * 0.001f, KNOB_R - k * 2.2f, C2D_Color32(g, g, (u8)(g + 6 > 255 ? 255 : g + 6), 0xFF));
        }
        C2D_DrawCircleSolid(DIAL_CX, DIAL_CY, 0.47f, KNOB_R - 12, C2D_Color32(0x2A, 0x2A, 0x2E, 0xFF));   // dark center
        {   // the grip bar across the knob, turned with it
            float ca = cosf(knob_vis), sa = sinf(knob_vis), L = KNOB_R - 6, W = 6;
            float x1 = DIAL_CX + ca * L, y1 = DIAL_CY + sa * L, x2 = DIAL_CX - ca * L, y2 = DIAL_CY - sa * L;
            float nx = -sa * W, ny = ca * W;
            u32 c1 = C2D_Color32(0xE4, 0xE4, 0xE8, 0xFF), c2 = C2D_Color32(0x9A, 0x9A, 0xA2, 0xFF);
            C2D_DrawTriangle(x1 + nx, y1 + ny, c1, x2 + nx, y2 + ny, c1, x1 - nx, y1 - ny, c2, 0.48f);
            C2D_DrawTriangle(x2 + nx, y2 + ny, c1, x2 - nx, y2 - ny, c2, x1 - nx, y1 - ny, c2, 0.48f);
            C2D_DrawCircleSolid(x1 - ca * 6, y1 - sa * 6, 0.49f, 3.2f, C2D_Color32(0xE0, 0x22, 0x22, 0xFF));   // pointer end
        }
        C2D_DrawCircleSolid(DIAL_CX, DIAL_CY, 0.495f, DIAL_HUB - 4, C2D_Color32(0xC8, 0x3A, 0x7A, 0xFF));    // spelunk hub
        // right side: channel plaque, speaker grille, metal buttons
        Channel* sc = chan_at(sel);
        rect(228, 58, 86, 50, C2D_Color32(0x2A, 0x18, 0x0C, 0xFF));
        if (sc) {
            text(271, 59, 0.55f, C2D_Color32(0xFF, 0xE0, 0x70, 0xFF), C2D_AlignCenter, 0, "%s", sc->dial);
            text(271, 79, 0.34f, C2D_Color32(0xF0, 0xE4, 0xC8, 0xFF), C2D_AlignCenter | C2D_WordWrap, 82, "%s", fit(sc->name, 26));
        }
        if (dial_groups() > 1) {                                                      // previous / next group of numbers
            metal_button(228, 114, 40, 22, "< GRP", false);
            metal_button(274, 114, 40, 22, "GRP >", false);
        }
        for (int k = 0; k < 6; k++) rect(232, 144 + k * 6, 78, 3, C2D_Color32(0x33, 0x1C, 0x0D, 0xFF));   // grille
        metal_button(228, 184, 36, 22, "RAND", false);
        metal_button(268, 184, 46, 22, "REMOTE", false);
        if (sel >= 0 && sel < guide_n) {
            rect(0, 30, 320, 20, C2D_Color32(0x2A, 0x18, 0x0C, 0xFF));
            char line[260];
            snprintf(line, sizeof(line), "CH %s  %s - %s", guide[sel].dial, guide[sel].name, guide[sel].now);
            marquee(6, 32, 308, 0.5f, dial_sel >= 0 && dial_sel != tuned ? COL_ACCENT : COL_TEXT, C2D_Color32(0x7A, 0x45, 0x22, 0xFF), line);
        }
    }
    zlayer = 0.3f;
    rect(0, 222, 320, 18, COL_PANEL);
    Channel* wch = chan_at(tuned);
    char hint[96];
    snprintf(hint, sizeof(hint), "%s%s", (wch && wch->watching > 0) ? "" : "", cfg_remote ? "Turn the knob, or tap a number" : "Up/Down channel - Left/Right volume - B last");
    if (wch && wch->watching > 0) text(160, 224, 0.36f, COL_DIM, C2D_AlignCenter, 0, "%d watching - %s", wch->watching, hint);
    else text(160, 224, 0.36f, COL_DIM, C2D_AlignCenter, 0, "%s", hint);
    zlayer = 0;
}

// touch on the REMOTE tab: down / drag / up
static u64 dial_tip_since;                     // when the tip first showed (it goes away after 10 s)
static void draw_dial_tip(void) {
    if (cfg_dialtip || cfg_remote != 1 || dial_groups() < 2) return;
    if (!dial_tip_since) dial_tip_since = osGetTime();
    if (osGetTime() - dial_tip_since > 10000) { cfg_dialtip = 1; save_at = osGetTime() + 500; return; }
    // (Text is drawn at depth 0.5 + layer: the GPU drops anything past 1.0, so the
    // layer stays at 0.45 - the first version used 0.6 and its words never showed.)
    float z = zlayer; zlayer = 0.45f;
    float pulse = 0.5f + 0.5f * sinf(osGetTime() / 220.0f);
    u8 a = (u8)(150 + 105 * pulse);
    u32 gold = C2D_Color32(0xE8, 0xC4, 0x5A, a);
    rect(224, 110, 94, 2, gold); rect(224, 138, 94, 2, gold);                 // ring around < GRP  GRP >
    rect(224, 110, 2, 30, gold); rect(316, 110, 2, 30, gold);
    // the bubble, below the buttons, with a little pointer up to them
    rect(150, 150, 166, 50, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
    rect(152, 152, 162, 46, C2D_Color32(0x10, 0x18, 0x3A, 0xFF));
    for (int k = 0; k < 8; k++) rect(266 - k, 142 + k, 2 * k + 1, 1, C2D_Color32(0xE8, 0xC4, 0x5A, 0xFF));
    text(233, 156, 0.44f, C2D_Color32(0xFF, 0xF4, 0xD0, 0xFF), C2D_AlignCenter, 0, "< GRP >  shows the next 20");
    text(233, 176, 0.36f, COL_TEXT, C2D_AlignCenter, 0, "then turn the knob - tap to close");
    zlayer = z;
}

static void remote_touch(touchPosition t, int phase) {   // phase 0 down, 1 drag, 2 up
    if (cfg_remote == 0) {
        if (phase != 0) return;
        for (size_t i = 0; i < sizeof(RC) / sizeof(RC[0]); i++) {
            const RcButton* b = &RC[i];
            if (t.px >= b->x && t.px < b->x + b->w && t.py >= b->y && t.py < b->y + b->h) { rc_press(b->id); return; }
        }
        return;
    }
    if (!cfg_dialtip && dial_groups() > 1 && phase == 0) { cfg_dialtip = 1; save_at = osGetTime() + 500; }   // the tip: any tap closes it (and still works)
    if (phase == 0 && t.px >= 268 && t.py >= 184 && t.py < 206) { sfx_play(SFX_CLICK); cfg_remote = 0; save_at = osGetTime() + 500; return; }   // REMOTE
    if (phase == 0 && t.px >= 228 && t.px < 266 && t.py >= 184 && t.py < 206) { sfx_play(SFX_CLICK); spelunk(); return; }                       // RAND
    if (phase == 0 && t.py >= 114 && t.py < 136 && t.px >= 228 && dial_groups() > 1) {                                                         // < GRP / GRP >
        int g = (dial_group < 0 ? dial_group_of(dial_sel >= 0 ? dial_sel : tuned) : dial_group) + (t.px >= 271 ? 1 : -1);
        dial_group = (g + dial_groups()) % dial_groups();
        sfx_play(SFX_CLICK);
        return;
    }
    float dx = t.px - DIAL_CX, dy = t.py - DIAL_CY;
    float r = sqrtf(dx * dx + dy * dy);
    static float last_a;
    float a = atan2f(dy, dx);
    if (phase == 0) {                                // a tap (on release)
        if (r < DIAL_HUB) { spelunk(); dial_dragging = false; return; }
        if (r > KNOB_R + 2 && r <= DIAL_R + 6 && guide_n) {     // a printed number: go straight to it
            int band = (dial_group < 0 ? 0 : dial_group) * DIAL_SLOTS;
            float rel = a + 1.5708f; while (rel < 0) rel += 6.28318f;
            int k = (int)(rel / SLOT_ANG + 0.5f) % DIAL_SLOTS;
            if (band + k < guide_n) { dial_sel = band + k; dial_release_at = osGetTime(); sfx_surf(); surf_until = osGetTime() + 260; }
        }
        return;
    }
    if (phase == 3) {                                // touch-down on the knob: grab it
        if (r >= DIAL_HUB && r <= KNOB_R + 2) {
            dial_dragging = true; last_a = a; if (dial_sel < 0) dial_sel = tuned; dial_angle = knob_vis;
            if (dial_group < 0) dial_group = dial_group_of(dial_sel);
        }
        return;
    }
    if (!dial_dragging) return;
    if (phase == 1) {
        float d = a - last_a;
        if (d > 3.14159f) d -= 6.28318f;
        if (d < -3.14159f) d += 6.28318f;
        dial_angle += d; last_a = a;
        // The knob's angle IS the selection: the number it points at in this group
        // (wrapping around the ring), so turning never drifts or fights you.
        int band = (dial_group < 0 ? 0 : dial_group) * DIAL_SLOTS;
        int in_band = guide_n - band < DIAL_SLOTS ? guide_n - band : DIAL_SLOTS;
        if (in_band > 0) {
            float rel = dial_angle + 1.5708f;
            while (rel < 0) rel += 6.28318f;
            while (rel >= 6.28318f) rel -= 6.28318f;
            int k = (int)(rel / SLOT_ANG + 0.5f) % DIAL_SLOTS;
            if (k >= in_band) k = (rel > 3.14159f) ? in_band - 1 : 0;   // the empty part of a short ring
            if (band + k != dial_sel) { dial_sel = band + k; sfx_surf(); surf_until = osGetTime() + 260; }
        }
    } else {
        dial_dragging = false;
        dial_release_at = osGetTime();
    }
}

// called every frame: typed numbers tune after a pause, the dial tunes after you let go
static void remote_tick(void) {
    if (rc_digits[0] && osGetTime() - rc_digit_at > 1600) rc_enter();
    if (dial_release_at && osGetTime() - dial_release_at > 700) {
        dial_release_at = 0;
        if (dial_sel >= 0 && dial_sel != tuned) tune_now(dial_sel);
        dial_sel = -1;
        dial_group = -1;
    }
}

// ---- TV remote (link.c): the 3DS drives SPELUNKR on a PC / Switch
static bool ask_code(const char* hint, char* out) {    // the 4-digit pairing code (shown, unlike the kid PIN)
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NUMPAD, 2, 4);
    swkbdSetHintText(&kb, hint);
    swkbdSetValidation(&kb, SWKBD_FIXEDLEN, 0, 0);
    char buf[8] = { 0 };
    if (swkbdInputText(&kb, buf, sizeof(buf)) != SWKBD_BUTTON_CONFIRM || strlen(buf) != 4) return false;
    snprintf(out, 8, "%s", buf);
    return true;
}
// The TV asked for the pairing code: open the number pad right away (also from inside
// Settings, where the main loop - and so link_tick - isn't running).
static void link_code_check(void) {
    if (!link_code_wanted()) return;
    char c[8];
    if (ask_code("Type the 4-digit code shown on the TV", c)) link_send_code(c);
    else { cfg_link = 0; link_enable(false); save_at = osGetTime() + 500; }   // cancelled: remote off
}
static void link_tick(void) {
    static bool was;
    bool on = link_active();
    if (on && !was) {                                   // linked: this 3DS stops playing and becomes the remote
        player_stop();
        snprintf(toast, sizeof(toast), "TV remote: %s", link_host_name());
        toast_until = osGetTime() + 2500;
    }
    if (!on && was) {
        if (!cfg_link && tuned >= 0) tune_now(tuned);  // turned off: watch here again
        else { snprintf(toast, sizeof(toast), "Lost the TV - looking for it"); toast_until = osGetTime() + 2500; }
    }
    was = on;
    char hc[64];
    if (link_take_channel(hc, sizeof(hc))) {            // the TV's channel (changed from either side)
        LightLock_Lock(&dlock);
        int i = chan_index(hc);
        if (i >= 0) { tuned = cursor = i; snprintf(tuned_id, sizeof(tuned_id), "%s", hc); }
        LightLock_Unlock(&dlock);
        if (i >= 0) {
            dial_resync = 1;
            chat_set_channel(hc);
            snprintf(cfg_last, sizeof(cfg_last), "%s", hc);
            osd_until = osGetTime() + OSD_MS;
        }
    }
    if (link_take_saved(cfg_link_tok, sizeof(cfg_link_tok), cfg_link_ip, sizeof(cfg_link_ip))) save_at = osGetTime() + 500;
    link_code_check();
    if (!on && tab == TAB_STATS && !cfg_stats) tab = TAB_NOW;   // (the TV tab went away)
}
// Top screen while linked: what the TV is showing (the host's NOW, else this 3DS's guide),
// a progress bar, and facts about the show (Wikipedia / archive.org), slowly scrolling.
static void draw_link_card(void) {
    rect(0, 0, 400, 240, COL_BG);
    LinkNow ln; bool have = link_now(&ln);
    Channel* ch = chan_at(tuned);
    rect(0, 0, 400, 22, COL_PANEL);
    text(8, 3, 0.45f, COL_ACCENT, 0, 0, "TV REMOTE");
    int v = link_host_volume();
    char st[64] = "";
    if (v >= 0) snprintf(st, sizeof(st), "%s - vol %d%s%s", link_host_name(), v, link_host_muted() ? " - muted" : "", link_host_paused() ? " - paused" : "");
    else snprintf(st, sizeof(st), "%s", link_host_name());
    text(392, 4, 0.42f, COL_DIM, C2D_AlignRight, 0, "%s", st);
    const char* chname = have && ln.chan_name[0] ? ln.chan_name : ch ? ch->name : "";
    bool brk = have && !strcmp(ln.kind, "break");
    const char* title = brk ? "Station break" : have && ln.title[0] ? ln.title : ch ? ch->now : "";
    const char* year = have && !brk ? ln.year : ch ? ch->year : "";
    if (ch) rect(0, 22, 400, 3, ch->color);
    rtext(10, 30, 0.7f, COL_ACCENT, 0, 0, "%s%s%s", ch ? ch->dial : "", ch ? "  " : "", chname);
    text(10, 58, 0.62f, COL_TEXT, C2D_WordWrap, 380, "%s%s%s%s", fit(title, 90), year[0] ? " (" : "", year, year[0] ? ")" : "");
    // progress: the schedule's start and end from NOW (else the guide's end time)
    u64 sn = server_now();
    if (have && ln.end_ms > ln.start_ms && ln.start_ms > 0) {
        double f = (double)((s64)sn - ln.start_ms) / (double)(ln.end_ms - ln.start_ms);
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        rect(10, 100, 380, 5, COL_ROW);
        rect(10, 100, (float)(380 * f), 5, COL_ACCENT);
        char a[16], b[16];
        clock_str((u64)ln.start_ms, a, sizeof(a)); clock_str((u64)ln.end_ms, b, sizeof(b));
        text(10, 106, 0.4f, COL_DIM, 0, 0, "%s", a);
        text(390, 106, 0.4f, COL_DIM, C2D_AlignRight, 0, "%s - %d min left", b, (int)(((s64)ln.end_ms - (s64)sn) / 60000 + 1 > 0 ? ((s64)ln.end_ms - (s64)sn) / 60000 + 1 : 0));
    }
    // facts (or, in a break, what's next)
    char d[160], x[700], src[24];                  // (draw_top runs with dlock already held: never take it twice)
    snprintf(d, sizeof(d), "%s", fact_desc); snprintf(x, sizeof(x), "%s", fact_text);
    snprintf(src, sizeof(src), "%s", fact_src);
    const float FY = 124, FH = 92;
    if (brk) {
        if (ch && ch->next[0]) { text(10, FY, 0.45f, COL_ACCENT, 0, 0, "UP NEXT"); text(10, FY + 16, 0.55f, COL_TEXT, C2D_WordWrap, 380, "%s", fit(ch->next, 80)); }
    } else if (x[0]) {
        if (d[0]) text(10, FY, 0.45f, COL_ACCENT, 0, 0, "%s", fit(d, 60));
        float ty = FY + (d[0] ? 17 : 0), th_box = FH - (d[0] ? 17 : 0);
        float tw = text_width(0.44f, x);
        float lines = ceilf(tw * 1.04f / 380.0f), th = lines * 13.2f, over = th - th_box;
        float off = 0;
        if (over > 4) {                                   // longer than the box: hold, scroll down, hold, back up
            float run = over / 8.0f, cycle = 6.0f + run + 4.0f + run;
            float t = fmodf((osGetTime() % 3600000) / 1000.0f, cycle);
            off = t < 6 ? 0 : t < 6 + run ? (t - 6) * 8 : t < 10 + run ? over : over - (t - 10 - run) * 8;
        }
        text(10, ty - off, 0.44f, COL_TEXT, C2D_WordWrap, 380, "%s", x);
        float z = zlayer; zlayer = 0.3f;                 // cover what scrolled outside the box
        rect(0, 25, 400, ty - 25, COL_BG);
        rect(0, FY + FH, 400, 240 - FY - FH, COL_BG);
        // (redraw what the cover hid)
        if (ch) rect(0, 22, 400, 3, ch->color);
        rtext(10, 30, 0.7f, COL_ACCENT, 0, 0, "%s%s%s", ch ? ch->dial : "", ch ? "  " : "", chname);
        text(10, 58, 0.62f, COL_TEXT, C2D_WordWrap, 380, "%s%s%s%s", fit(title, 90), year[0] ? " (" : "", year, year[0] ? ")" : "");
        if (have && ln.end_ms > ln.start_ms && ln.start_ms > 0) {
            double f = (double)((s64)sn - ln.start_ms) / (double)(ln.end_ms - ln.start_ms);
            if (f < 0) f = 0;
        if (f > 1) f = 1;
            rect(10, 100, 380, 5, COL_ROW);
            rect(10, 100, (float)(380 * f), 5, COL_ACCENT);
            char a[16], b[16];
            clock_str((u64)ln.start_ms, a, sizeof(a)); clock_str((u64)ln.end_ms, b, sizeof(b));
            text(10, 106, 0.4f, COL_DIM, 0, 0, "%s", a);
            text(390, 106, 0.4f, COL_DIM, C2D_AlignRight, 0, "%s", b);
        }
        if (d[0]) text(10, FY, 0.45f, COL_ACCENT, 0, 0, "%s", fit(d, 60));
        text(390, 222, 0.36f, COL_DIM, C2D_AlignRight, 0, "from %s", src);
        text(10, 222, 0.36f, COL_DIM, 0, 0, "TV tab: sets & rooms - circle pad: zoom - CC: captions");
        zlayer = z;
    } else if (ch && ch->desc[0]) {
        text(10, FY, 0.44f, COL_DIM, C2D_WordWrap, 380, "%s", fit(ch->desc, 300));
    }
    text(10, 222, 0.36f, COL_DIM, 0, 0, "TV tab: sets & rooms - circle pad: zoom - CC: captions");
}

static void draw_tv(void) {
    char vn[LINK_MAX_VIEWS][40]; int cur = 0;
    int nv = link_views(vn, LINK_MAX_VIEWS, &cur);
    if (!nv) { text(160, 110, 0.5f, COL_DIM, C2D_AlignCenter, 0, "Waiting for the TV's sets and rooms..."); draw_tabs(); return; }
    if (tv_sel < 0 || tv_sel >= nv) tv_sel = cur;
    if (tv_sel < tv_scroll) tv_scroll = tv_sel;
    if (tv_sel >= tv_scroll + 6) tv_scroll = tv_sel - 5;
    for (int r = 0; r < 6 && tv_scroll + r < nv; r++) {
        int i = tv_scroll + r;
        float y = 30 + r * 31;
        rect(8, y, 304, 28, i == tv_sel ? COL_ROW : COL_PANEL);
        if (i == cur) rect(8, y, 4, 28, COL_ACCENT);
        text(20, y + 5, 0.52f, i == cur ? COL_ACCENT : COL_TEXT, 0, 0, "%s", vn[i]);
        if (i == cur) text(304, y + 7, 0.42f, COL_ACCENT, C2D_AlignRight, 0, "ON THE TV");
        else if (i == 0) text(304, y + 7, 0.42f, COL_DIM, C2D_AlignRight, 0, "no set");
        else if (i <= 4) text(304, y + 7, 0.42f, COL_DIM, C2D_AlignRight, 0, "TV set");
        else text(304, y + 7, 0.42f, COL_DIM, C2D_AlignRight, 0, "room");
    }
    zlayer = 0.3f;
    rect(0, 218, 320, 22, COL_PANEL);
    text(160, 222, 0.38f, COL_DIM, C2D_AlignCenter, 0, "Up/Down choose - A or tap: show it on the TV");
    draw_tabs();
    zlayer = 0;
}

static void handle_touch(touchPosition t) {
    if (tab == TAB_CHAT && cfg_mode == 0 && t.py >= 175 && t.py < 204 && t.px >= 6 && link_active()) {   // TV remote: react on the TV
        int i = (int)((t.px - 6) / 44.5f);
        if (i >= 0 && i < 7 && link_opt_can_react() && osGetTime() - react_last > 500) {
            char a[4]; snprintf(a, sizeof(a), "%d", i);
            link_cmd("REACT", a);
            react_last = osGetTime();
            react_flash = i; react_flash_until = osGetTime() + 600;
        }
        return;
    }
    if (tab == TAB_CHAT && cfg_mode == 0 && t.py >= 175 && t.py < 204 && t.px >= 6) {
        int i = (int)((t.px - 6) / 44.5f);
        const ProgramInfo* pi = player_program();
        if (i >= 0 && i < 7 && pi && pi->video_key[0] && osGetTime() - react_last > 500 && react_n < 16) {
            double pos = pi->seek_start + ((double)player_clock_ms() - pi->start_pts) / 1000.0;   // seconds into the tape
            PendingReaction* r = &react_q[react_n];
            snprintf(r->video, sizeof(r->video), "%s", pi->video_key);
            r->t = pos; r->emoji = i;
            react_n++;
            react_last = osGetTime();
            react_flash = i; react_flash_until = osGetTime() + 600;
            LightLock_Lock(&dlock);                    // show it on our own picture right away
            if (strcmp(reactions_key, pi->video_key)) { reaction_n = 0; snprintf(reactions_key, sizeof(reactions_key), "%s", pi->video_key); }
            if (reaction_n < MAX_REACTIONS) {
                Reaction* own = &reactions[reaction_n++];
                own->t = (float)pos;
                snprintf(own->emoji, sizeof(own->emoji), "!%s", REACT_IDS[i]);
            }
            LightLock_Unlock(&dlock);
        }
        return;
    }
    if (t.py < 26) { tab = t.px * TAB_COUNT / 320; return; }
    if (tab == TAB_GUIDE && t.py >= 218 && t.px < 80) { guide_view = t.px >= 40; return; }   // NOW | NEXT
    if (tab == TAB_GUIDE && t.py >= 218 && t.px >= 262) {                                      // REFRESH
        guide_refresh_all("button");
        snprintf(toast, sizeof(toast), "Refreshing the guide...");
        toast_until = osGetTime() + 1800;
        sfx_play(SFX_CLICK);
        return;
    }
    if (tab == TAB_REMOTE) { remote_touch(t, 0); return; }
    if (TAB_IS_TV && t.py >= 30 && t.py < 218) {                   // TV tab: tap a set / room
        char vn[LINK_MAX_VIEWS][40]; int cur = 0;
        int nv = link_views(vn, LINK_MAX_VIEWS, &cur);
        int i = tv_scroll + (int)((t.py - 30) / 31);
        if (i >= 0 && i < nv) { tv_sel = i; char a[8]; snprintf(a, sizeof(a), "%d", i); link_cmd("VIEW", a); sfx_play(SFX_FLIP); }
        return;
    }
    if (tab == TAB_GUIDE && t.py >= LIST_Y && t.py < LIST_Y + VISIBLE_ROWS * ROW_H) {
        int i = guide_scroll + (int)((t.py - LIST_Y + guide_frac) / ROW_H);   // (the list may be part-scrolled)
        if (i < guide_n) { if (i == cursor) tune_now(i); else cursor = i; }
    } else if (tab == TAB_CHAT && t.py >= 206) {
        open_chat_keyboard();
    }
}

static int find_channel(const char* id) {
    for (int i = 0; i < guide_n; i++) if (!strcmp(guide[i].id, id)) return i;
    return 0;
}

// ---------------------------------------------------------------------------

// Simple full-screen choice: returns the key pressed among A / X / B.
static void dim_frame(C3D_RenderTarget* top, C3D_RenderTarget* bot);   // (defined below)
static u32 choose(C3D_RenderTarget* top, C3D_RenderTarget* bot, const char* title, const char* body,
                  const char* a_label, const char* x_label, const char* b_label) {
    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown();
        if (down & KEY_A) return KEY_A;
        if (x_label && (down & KEY_X)) return KEY_X;
        if (b_label && (down & KEY_B)) return KEY_B;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 40, 1.0f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
        text(200, 90, 0.6f, COL_TEXT, C2D_AlignCenter, 0, "%s", title);
        text(200, 125, 0.45f, COL_DIM, C2D_AlignCenter | C2D_WordWrap, 360, "%s", body);
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        text(160, 70, 0.55f, COL_ACCENT, C2D_AlignCenter, 0, "A: %s", a_label);
        if (x_label) text(160, 110, 0.55f, COL_TEXT, C2D_AlignCenter, 0, "X: %s", x_label);
        if (b_label) text(160, 150, 0.55f, COL_DIM, C2D_AlignCenter, 0, "B: %s", b_label);
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    return 0;
}


// Every 30 s: has a favorite show come on on another channel? Say so once on the crawl
// (like the Switch / PC app's "is on CH x" notice). Each channel + title is told once.
static bool fav_hush;                                  // a show was just starred: what's on now is no news
static void check_favorite_starts(void) {
    static u64 next_check;
    static u32 told[48]; static int ntold;
    if (fav_hush) next_check = 0;
    if (osGetTime() < next_check || !guide_loaded || !fav_count()) return;
    next_check = osGetTime() + 30000;
    char msg[160] = "", logt[120] = "";
    bool hush = fav_hush; fav_hush = false;
    LightLock_Lock(&dlock);
    for (int i = 0; i < guide_n && (hush || !msg[0]); i++) {
        const Channel* c = &guide[i];
        if (!strcmp(c->id, tuned_id) || !c->now[0] || !fav_is(c->now)) continue;
        u32 h = 2166136261u;                          // (FNV-1a of channel id + title)
        for (const char* q = c->id; *q; q++) h = (h ^ (u8)*q) * 16777619u;
        for (const char* q = c->now; *q; q++) h = (h ^ (u8)*q) * 16777619u;
        bool seen = false;
        for (int k = 0; k < ntold; k++) if (told[k] == h) seen = true;
        if (seen) continue;
        told[ntold < 48 ? ntold++ : (int)(h % 48)] = h;
        if (hush) continue;                           // (just starred: remember it, say nothing)
        snprintf(msg, sizeof(msg), "FAVORITE ON NOW: %s on CH %s %s", fit(c->now, 60), c->dial, fit(c->name, 24));
        snprintf(logt, sizeof(logt), "%s on %s", fit(c->now, 60), c->id);
    }
    LightLock_Unlock(&dlock);
    if (msg[0]) { bulletin_post(msg, 15000); log_printf("favorites: %s", logt); }
}

// A short list to pick from (the guide's X menu): Up/Down + A, or tap a row; B cancels.
// Returns the row picked, or -1.
static int pick_menu(C3D_RenderTarget* top, C3D_RenderTarget* bot, const char* title, const char* sub,
                     const char* const* rows, int n) {
    int sel = 0;
    bool was_touching = true;                         // (wait for a fresh tap)
    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown(), held = hidKeysHeld();
        if (down & KEY_B) return -1;
        if (down & KEY_DUP) sel = (sel + n - 1) % n;
        if (down & KEY_DDOWN) sel = (sel + 1) % n;
        if (down & KEY_A) return sel;
        if (held & KEY_TOUCH) {
            touchPosition tp; hidTouchRead(&tp);
            if (!was_touching) for (int r = 0; r < n; r++) if (tp.py >= 40 + r * 44 && tp.py < 76 + r * 44) { sel = r; return r; }
            was_touching = true;
        } else was_touching = false;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 40, 1.0f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
        text(200, 95, 0.6f, COL_TEXT, C2D_AlignCenter, 0, "%s", title);
        text(200, 125, 0.45f, COL_DIM, C2D_AlignCenter | C2D_WordWrap, 360, "%s", sub);
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        for (int r = 0; r < n; r++) {
            float y = 40 + r * 44;
            rect(16, y, 288, 36, r == sel ? COL_ACCENT : COL_ROW);
            text(30, y + 9, 0.5f, r == sel ? COL_BG : COL_TEXT, 0, 0, "%s", rows[r]);
        }
        text(160, 214, 0.42f, COL_DIM, C2D_AlignCenter, 0, "A: choose    B: cancel");
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    return -1;
}

// Settings > APP > Updates: confirm, then download + install with a progress bar.
static void tune_now(int i);
static void update_run(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    char body[260];
    if (!upd_is_cia()) {
        snprintf(body, sizeof(body), "SPELUNKR %s is out. This copy runs from the Homebrew Launcher, so it can't update itself: get the new version at " UPD_PAGE " (the .cia installs with FBI).", upd_rel.tag);
        choose(top, bot, "Update available", body, "OK", NULL, NULL);
        return;
    }
    snprintf(body, sizeof(body), "Download and install SPELUNKR %s (%.1f MB)? The channel stops while it installs, then SPELUNKR restarts on its own with the new version.", upd_rel.tag, upd_rel.size / 1048576.0);
    if (choose(top, bot, "Install update", body, "Install", NULL, "Not now") != KEY_A) return;
    log_printf("ui: installing update %s", upd_rel.tag);
    player_stop();                                   // the whole connection goes to the download
    upd_done = 0;
    upd_go = 1;
    while (aptMainLoop() && (upd_go || upd_state == UPD_INSTALLING)) {
        hidScanInput();                               // (nothing to press: it finishes on its own)
        float f = upd_rel.size ? (float)upd_done / upd_rel.size : 0;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 40, 1.0f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
        text(200, 90, 0.6f, COL_TEXT, C2D_AlignCenter, 0, "Installing %s", upd_rel.tag);
        rect(50, 130, 300, 18, COL_PANEL);
        rect(52, 132, 296 * f, 14, COL_ACCENT);
        text(200, 158, 0.45f, COL_DIM, C2D_AlignCenter, 0, "%.1f of %.1f MB", upd_done / 1048576.0, upd_rel.size / 1048576.0);
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        text(160, 100, 0.5f, COL_TEXT, C2D_AlignCenter, 0, "Keep the power on until it's done.");
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    if (upd_state == UPD_DONE) {
        // v1.2.2: restart into the new version on our own (like other apps' in-app updates):
        // a short countdown, then the app closes and libctru's aptExit jumps straight back
        // to this title (aptSetChainloaderToSelf), which now runs the version just installed.
        // A or START restarts at once. If the jump doesn't happen the app just closes, as before.
        log_printf("update: %s installed - restarting into it", upd_rel.tag);
        u64 until = osGetTime() + 5000;
        while (aptMainLoop()) {
            hidScanInput();
            u64 now = osGetTime();
            if (now >= until || (hidKeysDown() & (KEY_A | KEY_START))) break;
            int secs = (int)((until - now + 999) / 1000);
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C2D_TextBufClear(tbuf);
            C2D_TargetClear(top, COL_BG);
            scene_top(top);
            text(200, 40, 1.0f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
            text(200, 90, 0.6f, COL_TEXT, C2D_AlignCenter, 0, "%s is installed", upd_rel.tag);
            text(200, 130, 0.9f, COL_ACCENT, C2D_AlignCenter, 0, "Restarting in %d", secs);
            rect(50, 170, 300, 8, COL_PANEL);
            rect(52, 172, 296 * (float)(until - now) / 5000.0f, 4, COL_ACCENT);
            C2D_TargetClear(bot, COL_PANEL);
            scene_bot(bot);
            text(160, 100, 0.5f, COL_TEXT, C2D_AlignCenter, 0, "A: restart now");
            dim_frame(top, bot);
            C3D_FrameEnd(0);
        }
        aptSetChainloaderToSelf();
        upd_exit = 1;
    } else {
        choose(top, bot, "The update didn't install", upd_err ? upd_err : "Something went wrong. Try again later.", "OK", NULL, NULL);
        if (tuned >= 0) tune_now(tuned);              // back to the channel
    }
}

static long long log_clock_ms(void) { return (long long)osGetTime(); }

// Backlights: bottom on / dim / auto-off, top brightness level.
// The backlight can't go below the system's minimum (raw 16 - the LCD service
// clamps anything lower), so "dim" is a dark layer drawn over the screen.
static const u8 DIM_ALPHA[5] = { 0, 80, 130, 170, 205 };
static void dim_screen(float w, float h, u8 alpha) {
    if (alpha) C2D_DrawRectSolid(0, 0, 0.99f, w, h, C2D_Color32(0, 0, 0, alpha));
}
// Bottom backlight on/off. The gsp::Lcd service is opened only for the call and
// closed straight away: holding it open for the app's whole life (from build
// 3748ef5 on) left the HOME Menu waiting for it - the HOME freeze.
static void bottom_backlight(bool on) {
    if (R_FAILED(gspLcdInit())) return;
    if (on) GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTTOM); else GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTTOM);
    gspLcdExit();
}
// Sleep timer: both screens dark, then back on at the first button or touch (and
// always before HOME, exit or anything else that hands the screens to the system).
static void screens_off(void) {
    if (R_FAILED(gspLcdInit())) return;
    GSPLCD_PowerOffBacklight(GSPLCD_SCREEN_BOTH);
    gspLcdExit();
    screens_dark = true;
    bottom_lit = false;
}
static void screens_on(void) {
    if (!screens_dark) return;
    if (R_SUCCEEDED(gspLcdInit())) { GSPLCD_PowerOnBacklight(GSPLCD_SCREEN_BOTH); gspLcdExit(); }
    screens_dark = false;
    bottom_lit = true;
    last_input = osGetTime();                    // (so "bottom off when idle" starts counting again)
}

// Dims whatever was just drawn on both screens (call right before C3D_FrameEnd).
static void dim_frame(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    if (cfg_top) { scene_top(top); dim_screen(400, 240, DIM_ALPHA[cfg_top]); }
    if (cfg_bottom >= 1) { scene_bot(bot); dim_screen(320, 240, 150); }   // Dim, and Off-when-idle while it's on
}
static void apply_screens(void) {
    if (cfg_top > 4) cfg_top = 4;
    screens_on();
    if (!bottom_lit) { bottom_backlight(true); bottom_lit = true; }
    last_input = osGetTime();
}
static void restore_screens(void) {
    screens_on();
    if (!bottom_lit) { bottom_backlight(true); bottom_lit = true; }
}

// Lid closed (sleep) or HOME menu: Wi-Fi drops and the stream goes stale.
static volatile u64 away_since;
static volatile int came_back;
static volatile int stopped_for_away;
static aptHookCookie apt_cookie;
static void apt_event(APT_HookType type, void* param) {
    (void)param;
    // Only note the time here: stopping playback inside this hook froze the
    // console when pressing HOME. The main loop restarts things on return.
    if (type == APTHOOK_ONSLEEP || type == APTHOOK_ONSUSPEND) {
        away_since = osGetTime();
        player_hold(true);                           // video thread steps back from the decoder / GPU
    }
    else if ((type == APTHOOK_ONWAKEUP || type == APTHOOK_ONRESTORE) && away_since) { came_back = 1; http_net_epoch++; player_note_wake(); }   // woke up: no reusing dead connections
}

// Waiting-room music on its own audio channel: fades in about a second after
// nothing is playing (guide loading, tuning, buffering) and out when a show starts.
#define MZ_CH 1
#define MZ_BUFS 8          // ~0.75 s queued: rides out the busy moment of a channel change
#define MZ_SAMPLES 2048
static s16* mz_data[MZ_BUFS];
static ndspWaveBuf mz_wb[MZ_BUFS];
static bool mz_ready, mz_active;
static float mz_gain;
static u64 mz_want_since;

static void muzak_start(void) {
    for (int i = 0; i < MZ_BUFS; i++) if (!(mz_data[i] = linearAlloc(MZ_SAMPLES * 2))) return;
    ndspChnReset(MZ_CH);
    ndspChnSetInterp(MZ_CH, NDSP_INTERP_LINEAR);
    ndspChnSetRate(MZ_CH, 22050.0f);
    ndspChnSetFormat(MZ_CH, NDSP_FORMAT_MONO_PCM16);
    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = 0.8f;
    ndspChnSetMix(MZ_CH, mix);
    memset(mz_wb, 0, sizeof(mz_wb));
    muzak_reset((unsigned)osGetTime());
    muzak_set_level(cfg_mzvol / 10.0f);
    if (cfg_muzak) muzak_set_style(cfg_muzak - 1);
    muzak_set_static(cfg_static ? cfg_stvol / 10.0f : 0.0f);
    mz_ready = true;
}

// After sleep the DSP comes back without our queued buffers: start the channel over.
static void muzak_rearm(void) {
    if (!mz_ready) return;
    ndspChnWaveBufClear(MZ_CH);
    ndspChnReset(MZ_CH);
    ndspChnSetInterp(MZ_CH, NDSP_INTERP_LINEAR);
    ndspChnSetRate(MZ_CH, 22050.0f);
    ndspChnSetFormat(MZ_CH, NDSP_FORMAT_MONO_PCM16);
    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = 0.8f;
    ndspChnSetMix(MZ_CH, mix);
    memset(mz_wb, 0, sizeof(mz_wb));
    mz_active = false;
    mz_gain = 0;
}

// want: nothing watchable on screen. music: false = soft static only (a short
// buffering pause while watching).
static void muzak_update(bool want, bool music) {
    if (!mz_ready) return;
    u64 now = osGetTime();
    static u64 last_want;
    muzak_set_music(music ? 1.0f : 0.0f);
    bool on = want && (music ? cfg_muzak : cfg_static);
    if (on) { last_want = now; if (!mz_want_since) mz_want_since = now; }
    else if (now - last_want > 1500) mz_want_since = 0;   // a brief "playing" blip between stalls doesn't restart the fade
    float target = (mz_want_since && now - mz_want_since > 1200 && now - last_want <= 1500) ? 1.0f : 0.0f;
    if (!mz_active && target == 0.0f) return;
    mz_active = true;
    const float up = 1.0f / (1.5f * 22050), down = 1.0f / (0.6f * 22050);
    for (int i = 0; i < MZ_BUFS; i++) {
        if (mz_wb[i].status != NDSP_WBUF_FREE && mz_wb[i].status != NDSP_WBUF_DONE) continue;
        muzak_render(mz_data[i], MZ_SAMPLES);
        for (int k = 0; k < MZ_SAMPLES; k++) {           // smooth fade in / out
            mz_gain += mz_gain < target ? up : -down;
            if (mz_gain < 0) mz_gain = 0;
            if (mz_gain > 1) mz_gain = 1;
            mz_data[i][k] = (s16)(mz_data[i][k] * mz_gain);
        }
        DSP_FlushDataCache(mz_data[i], MZ_SAMPLES * 2);
        memset(&mz_wb[i], 0, sizeof(mz_wb[i]));
        mz_wb[i].data_vaddr = mz_data[i];
        mz_wb[i].nsamples = MZ_SAMPLES;
        ndspChnWaveBufAdd(MZ_CH, &mz_wb[i]);
    }
    if (target == 0.0f && mz_gain <= 0.0f) {             // faded out: stop rendering
        ndspChnWaveBufClear(MZ_CH);
        memset(mz_wb, 0, sizeof(mz_wb));
        mz_active = false;
    }
}

// The music runs on its own thread: the UI loop can stall (it did, up to
// 0.8 s), and the music must not stall with it.
static volatile bool mz_req_want, mz_req_music, mz_quit, mz_pause;
static Thread mz_thread;
static LightLock mz_lock;
// Wi-Fi status, checked here every 2 s rather than on the UI loop: opening the
// ac:u service and asking can take 100+ ms, which made the picture hitch.
static void wifi_check(void) {
    static u64 last;
    if (osGetTime() - last < 2000) return;
    last = osGetTime();
    u32 ws = 0;
    bool assoc = true;
    if (R_SUCCEEDED(acInit())) { if (R_SUCCEEDED(ACU_GetWifiStatus(&ws))) assoc = ws != 0; acExit(); }
    const char* pm = player_message();
    int was = wifi_ok;
    wifi_ok = assoc && gethostid() != 0 && !(pm && strstr(pm, "Wi-Fi"));
    if (!was && wifi_ok) wifi_came_back = 1;
    // Bulletins: only once it's been gone ~6 s (waking up drops Wi-Fi for a moment).
    static int off_checks;
    static bool told_lost;
    if (!wifi_ok) {
        if (++off_checks == 3) {
            bulletin_post("NO SIGNAL - the Wi-Fi connection dropped. The channel comes back on its own when Wi-Fi returns.", 15000);
            told_lost = true;
        }
    } else {
        if (told_lost) bulletin_post("SIGNAL RESTORED - Wi-Fi is back. Tuning in again...", 8000);
        told_lost = false;
        off_checks = 0;
    }
}

// Battery: the ptm:u service opened just for the reading (never held - see the HOME lesson).
static void battery_check(void) {
    static u64 last;
    if (last && osGetTime() - last < 30000) return;
    last = osGetTime();
    if (R_FAILED(ptmuInit())) return;
    u8 l = 5, c = 0;
    if (R_SUCCEEDED(PTMU_GetBatteryLevel(&l))) batt_lvl = l;
    if (R_SUCCEEDED(PTMU_GetBatteryChargeState(&c))) batt_chg = c;
    ptmuExit();
}

// Status lights: Settings > WATCH > Status lights. "Off" fades the power light and turns
// the Wi-Fi light off while SPELUNKR runs (nice in a dark room); quitting puts them back.
// mcu::HWC is opened just for each call and closed again (the HOME lesson: never hold a
// system service). Commands 6 (power light state: 0 normal, 3 off) and 7 (Wi-Fi light
// on/off) are sent by hand so we don't depend on libctru's changing enum names.
// The system turns the power light back on after sleep, so the worker re-applies "off"
// every 10 s. With the battery nearly flat (and not charging) the lights go back to
// normal so the red low-battery warning can show.
static volatile int leds_dirty = 1;
static bool leds_are_off;
static u8 led_bright_orig; static bool led_bright_saved;
// Register 0x28 (status-light brightness, as Luma's Rosalina "toggle LEDs" uses): 0 darkens the
// power and Wi-Fi lights for good - the system flashes the Wi-Fi light on with network traffic
// (1.2.2 test: yellow blinks every few seconds), but only switches it on/off, never the brightness.
static Result mcu_reg(bool write, u8 reg, u8* v) {
    Handle h = 0;
    Result r = srvGetServiceHandle(&h, "mcu::HWC");
    if (R_FAILED(r)) return r;
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(write ? 2 : 1, 2, 2);
    c[1] = reg;
    c[2] = 1;
    c[3] = IPC_Desc_Buffer(1, write ? IPC_BUFFER_R : IPC_BUFFER_W);
    c[4] = (u32)v;
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)c[1];
    svcCloseHandle(h);
    return r;
}
static Result mcu_cmd(u32 cmd, u32 arg) {
    Handle h = 0;
    Result r = srvGetServiceHandle(&h, "mcu::HWC");
    if (R_FAILED(r)) return r;
    u32* c = getThreadCommandBuffer();
    c[0] = IPC_MakeHeader(cmd, 1, 0);
    c[1] = arg;
    r = svcSendSyncRequest(h);
    if (R_SUCCEEDED(r)) r = (Result)c[1];
    svcCloseHandle(h);
    return r;
}
static void leds_set(bool off) {
    Result a = mcu_cmd(6, off ? 3 : 0);              // power light: fade off / back to normal
    Result b = mcu_cmd(7, off ? 0 : 1);              // Wi-Fi light
    if (off && !led_bright_saved) {
        u8 v = 0;
        Result rr = mcu_reg(false, 0x28, &v);
        if (R_SUCCEEDED(rr) && v) { led_bright_orig = v; led_bright_saved = true; log_printf("leds: light brightness was %u", (unsigned)v); }
        else if (R_SUCCEEDED(rr)) log_printf("leds: light brightness already 0 - leaving it alone");
        else log_printf("leds: couldn't read the light brightness (%08lX)", (unsigned long)rr);
    }
    if (led_bright_saved) {
        u8 v = off ? 0 : led_bright_orig;
        Result rw = mcu_reg(true, 0x28, &v);
        if (R_FAILED(rw)) log_printf("leds: brightness write failed (%08lX)", (unsigned long)rw);
    }
    if (off != leds_are_off || R_FAILED(a) || R_FAILED(b)) {
        if (R_FAILED(a) || R_FAILED(b)) log_printf("leds: %s failed (power %08lX, Wi-Fi %08lX)", off ? "off" : "on", (unsigned long)a, (unsigned long)b);
        else log_printf("leds: status lights %s", off ? "off" : "back on");
    }
    leds_are_off = off && R_SUCCEEDED(a);
}
static void leds_step(void) {                        // worker thread
    static u64 last;
    static bool failed;
    if (away_since || failed) return;               // asleep / in the HOME Menu: leave the lights alone
    u64 now = osGetTime();
    if (!leds_dirty && now - last < 10000) return;
    leds_dirty = 0; last = now;
    bool low = batt_lvl <= 1 && !batt_chg;
    bool want_off = !cfg_leds && !low;
    if (!want_off && !leds_are_off) return;           // nothing of ours to undo
    leds_set(want_off);
    if (want_off && !leds_are_off) failed = true;     // no access to mcu::HWC (old .3dsx loader?): stop trying
}

static void muzak_main(void* arg) {
    (void)arg;
    while (!mz_quit) {
        // (The Wi-Fi check moved to the guide worker: asking the network service
        // can block for hundreds of ms while a channel loads, and the music ran dry.)
        LightLock_Lock(&mz_lock);
        if (!mz_pause) muzak_update(mz_req_want, mz_req_music);
        LightLock_Unlock(&mz_lock);
        svcSleepThread(15 * 1000000LL);
    }
}
static void muzak_request(bool want, bool music) { mz_req_want = want; mz_req_music = music; }

static void muzak_stop(void) {
    if (!mz_ready) return;
    ndspChnWaveBufClear(MZ_CH);
    for (int i = 0; i < MZ_BUFS; i++) if (mz_data[i]) linearFree(mz_data[i]);
    mz_ready = false;
}

// ---------------------------------------------------------------- kid mode
// A parent picks which channels show up; a 4-digit PIN is needed to leave.

static bool ask_pin(const char* hint, char* out) {
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NUMPAD, 2, 4);
    swkbdSetHintText(&kb, hint);
    swkbdSetPasswordMode(&kb, SWKBD_PASSWORD_HIDE_DELAY);
    swkbdSetValidation(&kb, SWKBD_FIXEDLEN, 0, 0);
    char buf[8] = { 0 };
    if (swkbdInputText(&kb, buf, sizeof(buf)) != SWKBD_BUTTON_CONFIRM || strlen(buf) != 4) return false;
    snprintf(out, 8, "%s", buf);
    return true;
}

// Checklist of channels for kid mode. Returns false if cancelled.
static bool kid_pick_channels(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    static bool on[MAX_CHANNELS];
    LightLock_Lock(&dlock);
    int n = all_n;
    ChanLite list[MAX_CHANNELS];
    memcpy(list, all_ch, sizeof(ChanLite) * (size_t)n);
    LightLock_Unlock(&dlock);
    if (n == 0) return false;
    for (int i = 0; i < n; i++) { char k[56]; snprintf(k, sizeof(k), ",%s,", list[i].id); on[i] = strstr(cfg_kidlist, k) != NULL; }
    int sel = 0, scroll = 0;
    const int ROWS = 7;
    while (aptMainLoop()) {
        hidScanInput();
        u32 d = hidKeysDownRepeat();
        if (d & KEY_B) return false;
        if (d & (KEY_START | KEY_X)) break;
        if (d & KEY_DUP) sel = (sel + n - 1) % n;
        if (d & KEY_DDOWN) sel = (sel + 1) % n;
        if (d & KEY_A) on[sel] = !on[sel];
        if (d & KEY_TOUCH) {
            touchPosition t; hidTouchRead(&t);
            int r = ((int)t.py - 30) / 26;
            if (r >= 0 && r < ROWS && scroll + r < n) { sel = scroll + r; on[sel] = !on[sel]; }
        }
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + ROWS) scroll = sel - ROWS + 1;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 60, 0.9f, COL_ACCENT, C2D_AlignCenter, 0, "KID MODE");
        text(200, 100, 0.5f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 360, "Pick the channels kids can watch.\nA: tick or untick - X or START: done - B: cancel");
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        int count = 0; for (int i = 0; i < n; i++) count += on[i];
        text(160, 6, 0.5f, COL_ACCENT, C2D_AlignCenter, 0, "%d channel%s picked", count, count == 1 ? "" : "s");
        for (int r = 0; r < ROWS && scroll + r < n; r++) {
            int i = scroll + r;
            float y = 30 + r * 26;
            rect(8, y, 304, 23, i == sel ? COL_ACCENT : COL_ROW);
            u32 fg = i == sel ? COL_BG : COL_TEXT;
            text(14, y + 3, 0.5f, fg, 0, 0, "%s", on[i] ? "[x]" : "[  ]");
            text(50, y + 3, 0.5f, fg, 0, 0, "%s  %s", list[i].dial, fit(list[i].name, 26));
        }
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    size_t o = 0;
    cfg_kidlist[0] = ',';
    cfg_kidlist[1] = 0;
    o = 1;
    for (int i = 0; i < n; i++)
        if (on[i] && o + strlen(list[i].id) + 2 < sizeof(cfg_kidlist)) o += (size_t)snprintf(cfg_kidlist + o, sizeof(cfg_kidlist) - o, "%s,", list[i].id);
    return true;
}

// Turn kid mode on (pick channels, set a PIN) or off (PIN required).
static void kid_mode_toggle(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    char pin[8], again[8];
    if (cfg_kids) {
        if (!ask_pin("Enter the kid mode PIN", pin)) return;
        if (strcmp(pin, cfg_kidpin)) { snprintf(toast, sizeof(toast), "Wrong PIN"); toast_until = osGetTime() + 2500; return; }
        cfg_kids = 0;
    } else {
        if (!kid_pick_channels(top, bot)) return;
        if (strlen(cfg_kidlist) < 3) { snprintf(toast, sizeof(toast), "Pick at least one channel"); toast_until = osGetTime() + 2500; return; }
        if (!ask_pin("Choose a 4-digit PIN", pin) || !ask_pin("Enter the PIN again", again)) return;
        if (strcmp(pin, again)) { snprintf(toast, sizeof(toast), "PINs didn't match - kid mode is off"); toast_until = osGetTime() + 3000; return; }
        snprintf(cfg_kidpin, sizeof(cfg_kidpin), "%s", pin);
        cfg_kids = 1;
    }
    config_save();
    guide_rebuild = 1;
    snprintf(toast, sizeof(toast), cfg_kids ? "Kid mode on" : "Kid mode off");
    toast_until = osGetTime() + 2500;
}

// Channel checklist for a profile: ticked = shown on this profile.
static bool profile_pick_channels(C3D_RenderTarget* top, C3D_RenderTarget* bot, UserProfile* pr) {
    static bool on[MAX_CHANNELS];
    LightLock_Lock(&dlock);
    int n = all_n;
    ChanLite list[MAX_CHANNELS];
    memcpy(list, all_ch, sizeof(ChanLite) * (size_t)n);
    LightLock_Unlock(&dlock);
    if (n == 0) return false;
    for (int i = 0; i < n; i++) on[i] = pr->kid ? listed_in(pr, list[i].id) : !listed_in(pr, list[i].id);
    int sel = 0, scroll = 0;
    const int ROWS = 7;
    u64 need_one_until = 0;
    bool armed = false;                               // the X that opened this list mustn't close it
    while (aptMainLoop()) {
        hidScanInput();
        u32 d = hidKeysDownRepeat();
        if (!(hidKeysHeld() & (KEY_X | KEY_START))) armed = true;
        if (!armed) d &= ~(KEY_X | KEY_START);
        if (d & KEY_B) return false;
        if (d & (KEY_START | KEY_X)) {
            int cnt = 0; for (int i = 0; i < n; i++) cnt += on[i];
            if (cnt > 0) break;
            need_one_until = osGetTime() + 2000;                  // an empty guide would leave nothing to watch
        }
        if (d & KEY_DUP) sel = (sel + n - 1) % n;
        if (d & KEY_DDOWN) sel = (sel + 1) % n;
        if (d & KEY_A) on[sel] = !on[sel];
        if (d & KEY_TOUCH) {
            touchPosition t; hidTouchRead(&t);
            int r = ((int)t.py - 30) / 26;
            if (r >= 0 && r < ROWS && scroll + r < n) { sel = scroll + r; on[sel] = !on[sel]; }
        }
        if (sel < scroll) scroll = sel;
        if (sel >= scroll + ROWS) scroll = sel - ROWS + 1;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 54, 0.85f, COL_ACCENT, C2D_AlignCenter, 0, "%s", pr->name);
        text(200, 92, 0.5f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 360, pr->kid ?
             "Tick the channels this kid profile can watch.\nNew channels stay hidden until you add them.\nA: tick or untick - X or START: done - B: cancel" :
             "Untick the channels you don't want to see.\nA: tick or untick - X or START: done - B: cancel");
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        int count = 0; for (int i = 0; i < n; i++) count += on[i];
        if (osGetTime() < need_one_until) text(160, 6, 0.5f, C2D_Color32(0xFF, 0x7A, 0x6A, 0xFF), C2D_AlignCenter, 0, "Pick at least one channel");
        else text(160, 6, 0.5f, COL_ACCENT, C2D_AlignCenter, 0, "%d of %d channels shown", count, n);
        for (int r = 0; r < ROWS && scroll + r < n; r++) {
            int i = scroll + r;
            float y = 30 + r * 26;
            rect(8, y, 304, 23, i == sel ? COL_ACCENT : COL_ROW);
            u32 fg = i == sel ? COL_BG : COL_TEXT;
            text(14, y + 3, 0.5f, fg, 0, 0, "%s", on[i] ? "[x]" : "[  ]");
            text(50, y + 3, 0.5f, fg, 0, 0, "%s  %s", list[i].dial, fit(list[i].name, 26));
        }
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    pr->list[0] = ','; pr->list[1] = 0;
    for (int i = 0; i < n; i++) if (pr->kid ? on[i] : !on[i]) list_set(pr, list[i].id, true);
    return true;
}

// The PIN guards kid profiles (switching away, editing). Set it when the first one is made.
static bool pin_ok(void) {
    char pin[8];
    if (!cfg_kidpin[0]) return true;
    if (!ask_pin("Enter the PIN", pin)) return false;
    if (strcmp(pin, cfg_kidpin)) { snprintf(toast, sizeof(toast), "Wrong PIN"); toast_until = osGetTime() + 2500; return false; }
    return true;
}
static bool pin_set_if_needed(void) {
    char pin[8], again[8];
    if (cfg_kidpin[0]) return true;
    if (!ask_pin("Choose a 4-digit PIN for kid profiles", pin) || !ask_pin("Enter the PIN again", again)) return false;
    if (strcmp(pin, again)) { snprintf(toast, sizeof(toast), "PINs didn't match"); toast_until = osGetTime() + 2500; return false; }
    snprintf(cfg_kidpin, sizeof(cfg_kidpin), "%s", pin);
    return true;
}
static bool ask_name(const char* hint, char* out, size_t cap) {
    SwkbdState kb;
    swkbdInit(&kb, SWKBD_TYPE_NORMAL, 2, 12);
    swkbdSetHintText(&kb, hint);
    swkbdSetValidation(&kb, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    char buf[16] = { 0 };
    if (swkbdInputText(&kb, buf, sizeof(buf)) != SWKBD_BUTTON_CONFIRM || !buf[0]) return false;
    for (char* c = buf; *c; c++) if (*c == '|' || *c == '\n') *c = ' ';         // (the settings file uses '|')
    snprintf(out, cap, "%s", buf);
    return true;
}
// Switch a profile between normal (hidden list) and kid (allowed list), keeping what's shown.
static void profile_flip_kid(UserProfile* pr) {
    LightLock_Lock(&dlock);
    int n = all_n;
    static ChanLite list[MAX_CHANNELS];
    memcpy(list, all_ch, sizeof(ChanLite) * (size_t)n);
    LightLock_Unlock(&dlock);
    static char out[1600];
    out[0] = ','; out[1] = 0;
    UserProfile tmp = *pr;
    for (int i = 0; i < n; i++) {
        bool shown = tmp.kid ? listed_in(&tmp, list[i].id) : !listed_in(&tmp, list[i].id);
        bool keep = tmp.kid ? !shown : shown;                // the new list: kid -> hidden ones, normal -> allowed ones
        if (keep && strlen(out) + strlen(list[i].id) + 2 < sizeof(out)) { strcat(out, list[i].id); strcat(out, ","); }
    }
    pr->kid = !pr->kid;
    snprintf(pr->list, sizeof(pr->list), "%s", out);
}

// Profiles: switch, edit channels, new, rename, kid on/off, delete.
static void profile_menu(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    if (profiles[prof_cur].kid && !pin_ok()) return;          // a kid profile: grown-ups only
    int sel = prof_cur;
    bool changed = false;
    while (aptMainLoop()) {
        hidScanInput();
        u32 d = hidKeysDown();
        int rows = prof_n + (prof_n < MAX_PROFILES ? 1 : 0);    // + "New profile"
        if (d & (KEY_B | KEY_START | KEY_SELECT)) break;
        if (d & KEY_DUP) sel = (sel + rows - 1) % rows;
        if (d & KEY_DDOWN) sel = (sel + 1) % rows;
        if (d & KEY_TOUCH) { touchPosition t; hidTouchRead(&t); int r = ((int)t.py - 40) / 32; if (r >= 0 && r < rows) { sel = r; d |= KEY_A; } }
        bool on_new = sel == prof_n;
        if ((d & KEY_A) && on_new) {
            char nm[16];
            if (ask_name("Name for the new profile", nm, sizeof(nm))) {
                UserProfile* pr = &profiles[prof_n];
                memset(pr, 0, sizeof(*pr));
                snprintf(pr->name, sizeof(pr->name), "%s", nm);
                pr->list[0] = ','; pr->list[1] = 0;
                prof_n++; changed = true;
            }
        } else if (d & KEY_A) {                                    // switch to it
            if (sel != prof_cur) { prof_cur = sel; changed = true; guide_rebuild = 1; }
            snprintf(toast, sizeof(toast), "Profile: %s", profiles[prof_cur].name); toast_until = osGetTime() + 2000;
            break;
        } else if (!on_new && (d & KEY_X)) {                       // which channels it shows
            if (profile_pick_channels(top, bot, &profiles[sel])) { changed = true; guide_rebuild = 1; }
        } else if (!on_new && (d & KEY_Y)) {
            char nm[16];
            if (ask_name("New name", nm, sizeof(nm))) { snprintf(profiles[sel].name, sizeof(profiles[sel].name), "%s", nm); changed = true; }
        } else if (!on_new && (d & KEY_L)) {                       // kid profile on / off
            if (!profiles[sel].kid && !pin_set_if_needed()) continue;
            profile_flip_kid(&profiles[sel]); changed = true; guide_rebuild = 1;
        } else if (!on_new && (d & KEY_R) && prof_n > 1) {         // delete (never the last one)
            if (choose(top, bot, "Delete profile?", profiles[sel].name, "Delete", NULL, "Keep") == KEY_A) {
                for (int i = sel; i < prof_n - 1; i++) profiles[i] = profiles[i + 1];
                prof_n--;
                if (prof_cur == sel) { prof_cur = 0; guide_rebuild = 1; } else if (prof_cur > sel) prof_cur--;
                if (sel >= prof_n) sel = prof_n - 1;
                changed = true;
            }
        }
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        text(200, 40, 0.9f, COL_ACCENT, C2D_AlignCenter, 0, "PROFILES");
        text(200, 84, 0.46f, COL_TEXT, C2D_AlignCenter | C2D_WordWrap, 370,
             "Each profile shows its own channels. A kid profile only shows the channels you pick, and needs the PIN to leave or change.");
        text(200, 150, 0.44f, COL_DIM, C2D_AlignCenter | C2D_WordWrap, 370, "A switch - X channels - Y rename - L kid on/off - R delete - B back");
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        text(160, 8, 0.5f, COL_ACCENT, C2D_AlignCenter, 0, "Now: %s", profiles[prof_cur].name);
        for (int r = 0; r < rows; r++) {
            float y = 40 + r * 32;
            rect(8, y, 304, 28, r == sel ? COL_ACCENT : COL_ROW);
            u32 fg = r == sel ? COL_BG : COL_TEXT;
            if (r == prof_n) { text(160, y + 6, 0.5f, fg, C2D_AlignCenter, 0, "+ New profile"); continue; }
            text(16, y + 5, 0.52f, fg, 0, 0, "%s%s", r == prof_cur ? "> " : "", profiles[r].name);
            text(304, y + 7, 0.42f, r == sel ? COL_BG : COL_DIM, C2D_AlignRight, 0, "%s", profiles[r].kid ? "KID" : "");
        }
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
    if (changed) config_save();
}

// First-launch tips (also in Settings > Show tips).
static void show_tips(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    static const char* T[][2] = {
        { "Welcome to SPELUNKR", "Free, always-on TV from the Internet Archive. Pick a channel in the GUIDE with Up/Down, press A to watch." },
        { "Flipping channels", "B jumps back to the last channel. The REMOTE tab has a number pad, CH +/-, and SPELUNK for a random channel - or switch it to a rotary dial." },
        { "Profiles & what's next", "Press X on a channel to favorite the show or the channel, or hide it. Settings > APP > Profile gives each person their own channels - or a kid profile behind a PIN. Swipe the guide sideways (or tap NOW | NEXT) to see what's on next." },
        { "Lock & zoom", "L + R + Y locks the controls (no changing channels) - handy for little hands. Push the circle pad up or down to zoom a tape; it's remembered for that tape." },
        { "Sound & picture", "Left/Right: volume. Y: pause. ZL/ZR: nudge picture vs. sound (remembered for that video). C-stick: screenshot. CHAT has live chat and reactions." },
        { "Settings", "SELECT opens Settings: sleep timer, brightness, waiting music, kid mode and more. START quits." },
    };
    int n = (int)(sizeof(T) / sizeof(T[0]));
    for (int i = 0; i < n; i++) {
        char title[48];
        snprintf(title, sizeof(title), "%s  (%d/%d)", T[i][0], i + 1, n);
        if (choose(top, bot, title, T[i][1], i + 1 < n ? "Next" : "Start watching", NULL, i + 1 < n ? "Skip" : NULL) == KEY_B) break;
    }
}

// SELECT: screens, sound, extras and about.
static void settings_menu(C3D_RenderTarget* top, C3D_RenderTarget* bot) {
    static const char* BOT[] = { "On", "Dim", "Off when idle" };
    static const char* MUS[] = { "Off", "Smooth jazz", "Chill chiptune", "Elevator muzak" };
    enum { S_BOTTOM, S_TOP, S_SLEEP, S_AUTOVOL, S_MUSIC, S_MZVOL, S_STATIC, S_SFX, S_SCROLL, S_NET, S_KIDS, S_STATS, S_TIPS, S_ABOUT, S_REACTS, S_FONT, S_UPDATE, S_CAPS, S_HDSLIDE, S_LINK, S_LEDS, S_N };
    // Four pages (L/R or tap a page name). The top screen explains whichever setting is
    // highlighted, so nothing needs guessing.
    #define S_PAGES 4
    static const char* PAGE_NAMES[S_PAGES] = { "PICTURE", "SOUND", "WATCH", "APP" };
    static const int PAGES[S_PAGES][6] = {                  // (-1 ends a shorter page)
        { S_TOP, S_BOTTOM, S_FONT, S_CAPS, S_REACTS, S_HDSLIDE },
        { S_AUTOVOL, S_MUSIC, S_MZVOL, S_STATIC, S_SFX, -1 },
        { S_SLEEP, S_LEDS, S_SCROLL, S_KIDS, S_STATS, S_NET },
        { S_LINK, S_UPDATE, S_TIPS, S_ABOUT, -1, -1 },
    };
    static const char* HELP[S_N] = {
        /* S_BOTTOM  */ "The touch screen's light: always on, dimmed, or off after a few seconds without a touch (any touch or button wakes it).",
        /* S_TOP     */ "How bright the top screen is while SPELUNKR runs. \"System\" leaves the HOME Menu's setting alone; yours comes back when you quit.",
        /* S_SLEEP   */ "Turn the TV off by itself: sound stops and both screens go dark. Press any button to wake it.",
        /* S_AUTOVOL */ "Evens out loud and quiet tapes so you don't reach for the volume every show. The volume slider still works on top of it.",
        /* S_MUSIC   */ "Music while a channel tunes in, during breaks, and in menus.",
        /* S_MZVOL   */ "How loud the waiting music plays.",
        /* S_STATIC  */ "The TV-static hiss between channels, like an old set. Off, or 1 to 10.",
        /* S_SFX     */ "Clicks and the channel-flip sound.",
        /* S_SCROLL  */ "When you leave the guide alone for a few seconds, it rolls by slowly like an old cable-TV guide channel.",
        /* S_NET     */ "Download connections for each tape. More is faster on good Wi-Fi; drop to 1 if channels stall on a weak signal.",
        /* S_KIDS    */ "Profiles: each keeps its own favorites and hidden channels. A kid profile only shows the channels a grown-up picks, with a PIN to leave.",
        /* S_STATS   */ "Adds a STATS tab with the network, picture and sound details. Handy when sending a bug report.",
        /* S_TIPS    */ "Show the quick tour of the buttons and tabs again.",
        /* S_ABOUT   */ "Version, credits and where to send bug reports.",
        /* S_REACTS  */ "Other viewers' reactions float up over the picture at the moment they were sent.",
        /* S_FONT    */ "VCR: the retro TV lettering. Classic: the 3DS's own font (easier to read in long lists).",
        /* S_UPDATE  */ "SPELUNKR checks for a new version each time it starts. When one is out, press A here to install it (the app closes when it's done).",
        /* S_CAPS    */ "Subtitles from the tape's archive.org page when it has them (about 1 in 3 tapes). Speech-to-text ones can be rough.",
        /* S_HDSLIDE */ "Some HD tapes are too big for the 3DS to play smoothly. On: show a new picture every few seconds. Off: play just their sound.",
        /* S_LINK    */ "Use this 3DS as the remote for SPELUNKR on your PC or Switch (same Wi-Fi). The first time, type the code the TV shows. While linked, this 3DS doesn't play.",
        /* S_LEDS    */ "Off: the blue power light and the Wi-Fi light go dark while SPELUNKR runs, for watching in a dark room. They come back when you quit, or when the battery runs low.",
    };
    int page = 0, row_sel = 0, sel = PAGES[0][0];
    // An update is out: SELECT goes straight to its install question (A installs). "Not now"
    // carries on into Settings with APP > Updates highlighted, so it's one press away later.
    if (upd_state == UPD_AVAILABLE && upd_is_cia()) {
        update_run(top, bot);
        if (upd_exit) return;
        page = 3; row_sel = 1;                                  // APP page: TV remote, Updates, ...
        hidScanInput();                                         // (the B that answered "Not now" doesn't close Settings too)
    }
    if (!bottom_lit) { bottom_backlight(true); bottom_lit = true; }
    while (aptMainLoop()) {
        hidScanInput();
        u32 d = hidKeysDown();
        if ((d & (KEY_B | KEY_SELECT | KEY_START)) || upd_exit) break;
        muzak_request(true, true);                    // a little music while you browse settings
        link_code_check();                            // the TV asked for its pairing code: ask right away (not after B)
        if (d & (KEY_L | KEY_R)) { page = (page + ((d & KEY_R) ? 1 : S_PAGES - 1)) % S_PAGES; row_sel = 0; sfx_play(SFX_CLICK); }
        int n_rows = 0; while (n_rows < 6 && PAGES[page][n_rows] >= 0) n_rows++;
        if (d & KEY_DUP) row_sel = (row_sel + n_rows - 1) % n_rows;
        if (d & KEY_DDOWN) row_sel = (row_sel + 1) % n_rows;
        int dir = (d & (KEY_DRIGHT | KEY_A)) ? 1 : (d & KEY_DLEFT) ? -1 : 0;
        if (d & KEY_TOUCH) {
            touchPosition t; hidTouchRead(&t);
            if (t.py < 30) { int pg = t.px / 80; if (pg > S_PAGES - 1) pg = S_PAGES - 1; if (pg != page) { page = pg; row_sel = 0; sfx_play(SFX_CLICK); } dir = 0; }
            else {
                n_rows = 0; while (n_rows < 6 && PAGES[page][n_rows] >= 0) n_rows++;
                int row = ((int)t.py - 36) / 31;
                if (row >= 0 && row < n_rows) { row_sel = row; dir = 1; }
            }
        }
        n_rows = 0; while (n_rows < 6 && PAGES[page][n_rows] >= 0) n_rows++;
        if (row_sel >= n_rows) row_sel = n_rows - 1;
        sel = PAGES[page][row_sel];
        if (dir) {
            if (sel == S_BOTTOM) cfg_bottom = (cfg_bottom + 3 + dir) % 3;
            else if (sel == S_TOP) { int b = cfg_bright + dir; if (b < -1) b = 8; if (b > 8) b = -1; cfg_bright = b; apply_brightness(); }
            else if (sel == S_SLEEP) sleep_cycle();
            else if (sel == S_SFX) { cfg_sfx = !cfg_sfx; sfx_play(SFX_CLICK); }
            else if (sel == S_SCROLL) cfg_autoscroll = !cfg_autoscroll;
            else if (sel == S_REACTS) cfg_reacts = !cfg_reacts;
            else if (sel == S_FONT) cfg_vcrfont = !cfg_vcrfont;
            else if (sel == S_CAPS) { cfg_captions = !cfg_captions; log_printf("settings: captions %s", cfg_captions ? "on" : "off"); }
            else if (sel == S_HDSLIDE) { cfg_hdslides = !cfg_hdslides; player_set_hd_slideshow(cfg_hdslides); }
            else if (sel == S_LEDS) { cfg_leds = !cfg_leds; leds_dirty = 1; log_printf("settings: status lights %s", cfg_leds ? "on" : "off"); }
            else if (sel == S_LINK && (d & (KEY_A | KEY_TOUCH | KEY_DLEFT | KEY_DRIGHT))) { cfg_link = !cfg_link; link_enable(cfg_link); }
            else if (sel == S_TIPS && (d & (KEY_A | KEY_TOUCH))) show_tips(top, bot);
            else if (sel == S_NET) { cfg_dual = (cfg_dual + 3 + dir) % 3; player_set_two_connections(cfg_dual); log_printf("settings: downloads now %d connection%s", cfg_dual + 1, cfg_dual ? "s" : ""); }
            else if (sel == S_KIDS && (d & (KEY_A | KEY_TOUCH))) profile_menu(top, bot);
            else if (sel == S_AUTOVOL) { cfg_autovol = !cfg_autovol; player_set_auto_volume(cfg_autovol); }
            else if (sel == S_MUSIC) { cfg_muzak = (cfg_muzak + 4 + dir) % 4; if (cfg_muzak) muzak_set_style(cfg_muzak - 1); }
            else if (sel == S_MZVOL) { cfg_mzvol += dir; if (cfg_mzvol < 1) cfg_mzvol = 1; if (cfg_mzvol > 10) cfg_mzvol = 10; muzak_set_level(cfg_mzvol / 10.0f); }
            else if (sel == S_STATIC) {                   // Off, then 1..10
                int lvl = cfg_static ? cfg_stvol : 0;
                lvl += dir; if (lvl < 0) lvl = 0; if (lvl > 10) lvl = 10;
                cfg_static = lvl > 0; if (lvl > 0) cfg_stvol = lvl;
                muzak_set_static(cfg_static ? cfg_stvol / 10.0f : 0.0f);
            }
            else if (sel == S_STATS) { cfg_stats = !cfg_stats; if (!cfg_stats && tab == TAB_STATS && !link_active()) tab = TAB_NOW; }
            else if (sel == S_ABOUT && (d & (KEY_A | KEY_TOUCH))) {
                choose(top, bot, "SPELUNKR for New 3DS",
                       "An unofficial client for spelunkr.tv - free TV built from the Internet Archive.\n"
                       "Up/Down browse - A watch - Y pause - Left/Right volume - ZL/ZR picture sync - C-stick screenshot - L/R tabs - START quit\n"
                       "SPELUNKR for 3DS (unofficial) - a fan-made app, not made by spelunkr. Watch it on the web at spelunkr.tv. Version " APP_VERSION " (build " BUILD_ID ") by The Logical Shaman. Reaction art: Twemoji (CC-BY 4.0). Bug reports: send the newest log from /3ds/spelunkr3ds/logs/",
                       "Back", NULL, NULL);
            }
            else if (sel == S_UPDATE && (d & (KEY_A | KEY_TOUCH))) {
                if (upd_state == UPD_AVAILABLE) update_run(top, bot);
                else if (upd_state == UPD_FAILED || upd_state == UPD_ERROR) upd_recheck = 1;   // check again
                else if (upd_state == UPD_CURRENT) choose(top, bot, "Updates", "You have the newest version of SPELUNKR (v" APP_VERSION "). New versions are checked for each time the app starts.", "OK", NULL, NULL);
            }
            if (sel != S_ABOUT && sel != S_KIDS && sel != S_TIPS && sel != S_SLEEP && sel != S_UPDATE) { apply_screens(); config_save(); }
        }
        char topv[24];
        snprintf(topv, sizeof(topv), "%s", bright_label());
        char slv[16];
        if (cfg_sleep_min) snprintf(slv, sizeof(slv), "%d min", cfg_sleep_min); else snprintf(slv, sizeof(slv), "Off");
        char mzv[16], stv[16], prof_label[24], updv[32], linkv[48];
        if (cfg_link) link_status(linkv, sizeof(linkv)); else snprintf(linkv, sizeof(linkv), "Off");
        switch (upd_state) {
            case UPD_CURRENT:   snprintf(updv, sizeof(updv), "Up to date"); break;
            case UPD_AVAILABLE: snprintf(updv, sizeof(updv), "%s - press A", upd_rel.tag); break;
            case UPD_FAILED:
            case UPD_ERROR:     snprintf(updv, sizeof(updv), "Couldn't check - A retries"); break;
            default:            snprintf(updv, sizeof(updv), "%s", upd_version_cmp(APP_VERSION, "0.0.0") == -2 ? "Test build" : "Checking..."); break;
        }
        snprintf(prof_label, sizeof(prof_label), "%s%s", profiles[prof_cur].name, profiles[prof_cur].kid ? " (kid)" : "");
        snprintf(mzv, sizeof(mzv), "%d of 10", cfg_mzvol);
        if (cfg_static) snprintf(stv, sizeof(stv), "%d of 10", cfg_stvol); else snprintf(stv, sizeof(stv), "Off");
        const char* labels[S_N] = { "Bottom screen", "Top brightness", "Sleep timer", "Auto volume", "Waiting music", "Music volume", "TV static",
                                    "Sound effects", "Guide auto-scroll", "Downloads", "Profile", "Stats tab", "Show tips", "About SPELUNKR", "Reactions on screen", "Font", "Updates", "Captions", "HD slideshow", "TV remote", "Status lights" };
        const char* vals[S_N] = { BOT[cfg_bottom % 3], topv, slv, cfg_autovol ? "On" : "Off", MUS[cfg_muzak % 4], mzv, stv,
                                  cfg_sfx ? "On" : "Off", cfg_autoscroll ? "On" : "Off", cfg_dual == 2 ? "3 connections" : cfg_dual == 1 ? "2 connections" : "1 connection",
                                  prof_label, cfg_stats ? "On" : "Off", "A to open", "A to open", cfg_reacts ? "On" : "Off", cfg_vcrfont ? "VCR" : "Classic", updv, cfg_captions ? "On" : "Off", cfg_hdslides ? "On" : "Off (sound only)", linkv, cfg_leds ? "On" : "Off while watching" };
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, COL_BG);
        scene_top(top);
        // Top screen: the highlighted setting, its value, and what it does.
        rtext(200, 14, 0.7f, COL_ACCENT, C2D_AlignCenter, 0, "SETTINGS");
        text(200, 44, 0.42f, COL_DIM, C2D_AlignCenter, 0, "%s", PAGE_NAMES[page]);
        rect(40, 64, 320, 1, COL_ROW);
        text(200, 74, 0.75f, COL_TEXT, C2D_AlignCenter, 0, "%s", labels[sel]);
        if (vals[sel][0]) text(200, 104, 0.6f, COL_ACCENT, C2D_AlignCenter, 0, "%s", vals[sel]);
        text(48, 138, 0.48f, COL_DIM, C2D_WordWrap, 304, "%s", HELP[sel]);
        text(200, 218, 0.4f, COL_DIM, C2D_AlignCenter, 0, "Up/Down choose - Left/Right or A change - L/R page - B back");
        C2D_TargetClear(bot, COL_PANEL);
        scene_bot(bot);
        for (int pg = 0; pg < S_PAGES; pg++) {                             // page tabs
            float x = pg * 80.0f;
            rect(x + 2, 2, 76, 26, pg == page ? COL_ACCENT : COL_ROW);
            text(x + 40, 6, 0.48f, pg == page ? COL_BG : COL_DIM, C2D_AlignCenter, 0, "%s", PAGE_NAMES[pg]);
        }
        for (int r = 0; r < 6 && PAGES[page][r] >= 0; r++) {
            int i = PAGES[page][r];
            float y = 36 + r * 31;
            rect(8, y, 304, 28, i == sel ? COL_ACCENT : COL_ROW);
            u32 fg = i == sel ? COL_BG : COL_TEXT;
            text(16, y + 5, 0.52f, fg, 0, 0, "%s", labels[i]);
            text(304, y + 7, 0.44f, i == sel ? COL_BG : COL_DIM, C2D_AlignRight, 0, "%s", vals[i]);
        }
        text(160, 226, 0.36f, COL_DIM, C2D_AlignCenter, 0, "L/R page - Up/Down choose - Left/Right/A change - B back");
        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }
}

int main(void) {
    gfxInitDefault();
    bool is_new = false;
    APT_CheckNew3DS(&is_new);
    if (is_new) osSetSpeedupEnable(true);
    if (is_new) { gfxSet3D(false); gfxSetWide(true); top_wide = true; }   // 800px top screen (see scene_top)

    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    C3D_RenderTarget* top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    C3D_RenderTarget* bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tbuf = C2D_TextBufNew(4096);

    mkdir("sdmc:/3ds", 0777);
    mkdir(CONFIG_DIR, 0777);
    log_set_clock(log_clock_ms);
    {   // One log per session, named so testers' logs never collide:
        // logs/<date>_<time>_<console id>_<build>.txt (the id is random, made once, anonymous)
        char cid[8] = "";
        FILE* f = fopen(CONFIG_DIR "/console-id.txt", "r");
        if (f) { if (fgets(cid, sizeof(cid), f)) cid[strcspn(cid, "\r\n")] = 0; fclose(f); }
        if (strlen(cid) != 4) {
            static const char A[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
            u64 r = svcGetSystemTick() ^ osGetTime();
            for (int i = 0; i < 4; i++) { cid[i] = A[r % 32]; r = r / 32 * 2654435761u + 12345; }
            cid[4] = 0;
            if ((f = fopen(CONFIG_DIR "/console-id.txt", "w"))) { fprintf(f, "%s\n", cid); fclose(f); }
        }
        time_t now = (time_t)(osGetTime() / 1000 - 2208988800ULL);       // 3DS clock (local), as a date
        struct tm tmv; gmtime_r(&now, &tmv);
        char stamp[32];
        snprintf(stamp, sizeof(stamp), "%04d-%02d-%02d_%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
        log_open_session(CONFIG_DIR "/logs", stamp, cid, BUILD_ID);
        log_printf("SPELUNKR 3DS starting (v%s, build %s, console %s, %s)", APP_VERSION, BUILD_ID, cid, stamp);
        log_printf("screen: top screen %s", top_wide ? "800x240 (sharp mode: tapes keep twice the detail across)" : "400x240");
        LightLock_Init(&log_lk);
        log_set_lock(log_lock_fn, log_unlock_fn);
        s32 lp = 0x30;
        svcGetThreadPriority(&lp, CUR_THREAD_HANDLE);
        log_set_async(1);
        // Above the screen thread: it only sleeps or waits on the SD card, but at low
        // priority it could be stuck holding the log lock while a busy thread ran,
        // and the screen waited on it (an 8.3 s freeze while a schedule was worked out).
        log_thread = threadCreate(log_thread_main, NULL, 8 * 1024, lp - 1, -2, false);
        if (!log_thread) log_set_async(0);             // (couldn't start it: write directly, as before)
    }


    const char* fatal = NULL;
    bool ndsp_ok = false, net_ok = false, player_ok = false;
    if (!(ndsp_ok = R_SUCCEEDED(ndspInit()))) fatal = "Audio unavailable.\nDump your DSP firmware (run DSP1 from the\nHomebrew Launcher), then try again.";
    else if (!(net_ok = net_init())) fatal = "Network init failed.";
    hidScanInput();
    if (hidKeysHeld() & KEY_L) {                     // hold L at launch: HOME diagnostic (no decoder, no auto-tune)
        diag_home = 1;
        player_defer_decoder();
        log_printf("diag: HOME test mode - the video decoder won't start unless you tune a channel");
    }
    if (!fatal && !(player_ok = player_init())) fatal = is_new ? "Couldn't start the video decoder." : "SPELUNKR needs a New 3DS / New 2DS\n(it uses the hardware video decoder).";

    LightLock_Init(&dlock);
    LightLock_Init(&bq_lock);
    LightLock_Init(&cap_lock);
    config_load();
    romfsInit();
    atlas_load();                                     // the VCR fonts (64 KB glyph atlas)
    react_atlas_load();                               // Twemoji reactions (32 KB)
    log_printf("mem: %lu MB for the app - %lu MB heap, %lu MB linear (video)", (unsigned long)(osGetMemRegionSize(MEMREGION_APPLICATION) >> 20),
               (unsigned long)(__ctru_heap_size >> 20), (unsigned long)(__ctru_linear_heap_size >> 20));
    log_mem(" after start-up");
    fav_init();
    js_engine_src = strdup("");                       // (no scheduler copy ships: the schedule comes from spelunkr's timetable)
    js_glue_src = slurp_file("romfs:/glue.js");
    js_rooms_src = slurp_file("romfs:/chat-rooms.json");
    mkdir(CACHE_DIR, 0777);
    if (!fatal && (!js_engine_src || !js_glue_src)) fatal = "App files are missing (romfs).\nReinstall the CIA.";
    cfg_mode = 0;                                    // public builds: direct only (companion server not shipped yet)
    if (!fatal && cfg_mode == 1 && !cfg_host[0] && !ask_server()) fatal = "A server address is required.\nRun the companion server on your PC first.";
    if (!fatal && cfg_mode == 0) player_set_direct(js_engine_src, js_glue_src, CA_PATH, CACHE_DIR);
    sync_load();
    if (!fatal) { player_set_volume(cfg_volume); player_set_av_offset(0); player_set_auto_volume(cfg_autovol); player_set_two_connections(cfg_dual); player_set_hd_slideshow(cfg_hdslides); }
    log_printf("settings: downloads %d connection%s, auto volume %s, music %d, static %d", cfg_dual + 1, cfg_dual ? "s" : "", cfg_autovol ? "on" : "off", cfg_muzak, cfg_static);
    apply_screens();
    if (R_SUCCEEDED(gspLcdInit())) { GSPLCD_GetBrightness(GSPLCD_SCREEN_TOP, &orig_top_raw); gspLcdExit(); }   // to restore on exit
    if (cfg_bright >= 0) apply_brightness();
    if (!fatal && cfg_mode == 0) guide_load_snapshot();   // last guide shows instantly
    if (!fatal && net_ok) { link_start(cfg_name[0] ? cfg_name : "3DS", cfg_link_tok, cfg_link_ip); link_enable(cfg_link); }
    if (!fatal && cfg_tips < 1) { show_tips(top, bot); cfg_tips = 1; config_save(); }
    LightLock_Init(&mz_lock);
    if (!fatal && ndsp_ok) {
        sfx_init();
        muzak_start();
        s32 mzprio = 0x30;
        svcGetThreadPriority(&mzprio, CUR_THREAD_HANDLE);
        mz_thread = threadCreate(muzak_main, NULL, 16 * 1024, mzprio - 1, -2, false);   // above the UI: never starved
    }

    if (!fatal) {
        s32 prio = 0x30;
        svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
        if (cfg_mode == 0) react_thread = threadCreate(react_main, NULL, 32 * 1024, prio + 1, -2, false);
        // Direct mode runs QuickJS + curl here: give it a roomy stack.
        size_t stack = cfg_mode == 0 ? 1024 * 1024 : 32 * 1024;
        // Run the guide builder on the system core (time-sliced) so parsing
        // schedules never steals time from video decoding on the main core.
        // Not on core 1 (the system core): the HOME Menu needs it, and a busy app
        // thread there froze the console. New 3DS extra core first, else our own core.
        worker_thread = threadCreate(worker_main, NULL, stack, prio + 2, -2, false);   // background: below the UI on core 0
        want_guide = true;
    }

    bool started = false;
    hidSetRepeatParameters(18, 5);                   // repeat after ~0.3 s, then every ~80 ms
    aptHook(&apt_cookie, apt_event, NULL);
    aptSetHomeAllowed(false);                        // HOME is handled by the app (see the main loop)
    while (aptMainLoop()) {
        hidScanInput();
        u32 down = hidKeysDown();
        u32 repeat = hidKeysDownRepeat();               // includes auto-repeat while held
        if (screens_dark && (down || (hidKeysHeld() & KEY_TOUCH))) {   // dark after the sleep timer: the first press only wakes the screens
            screens_on();
            log_printf("ui: screens back on after the sleep timer");
            down = repeat = 0;
        }
        {   // L + R + Y together: lock / unlock the controls (hand it to the kids)
            const u32 COMBO = KEY_L | KEY_R | KEY_Y;
            if ((hidKeysHeld() & COMBO) == COMBO && (down & COMBO)) {
                ctl_locked = !ctl_locked;
                snprintf(toast, sizeof(toast), ctl_locked ? "Controls locked - L + R + Y to unlock" : "Controls unlocked");
                toast_until = osGetTime() + 2500;
                sfx_play(SFX_CLICK);
                log_printf("ui: controls %s", ctl_locked ? "locked" : "unlocked");
                down &= ~COMBO; repeat &= ~COMBO;
            }
        }
        if (down & (KEY_CSTICK_UP | KEY_CSTICK_DOWN | KEY_CSTICK_LEFT | KEY_CSTICK_RIGHT)) {   // C-stick: screenshot of both screens
            gspWaitForVBlank();                          // (the last frame is complete and on screen)
            bool ok = shot_take();
            snprintf(toast, sizeof(toast), ok ? "Screenshot!" : "Still saving the last screenshot...");
            toast_until = osGetTime() + 1500;
            if (ok) sfx_play(SFX_CLICK);
        }
        {
            char sm[120];
            if (shot_poll(sm, sizeof(sm))) { snprintf(toast, sizeof(toast), "%s", sm); toast_until = osGetTime() + 3000; }
        }
        if ((down & KEY_START) && !ctl_locked) break;   // (locked: no quitting)
        if (upd_exit) break;                             // an update was just installed: close so it can start fresh

        if (fatal) {
            C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
            C2D_TextBufClear(tbuf);
            C2D_TargetClear(top, COL_BG);
            scene_top(top);
            text(200, 60, 1.0f, COL_ACCENT, C2D_AlignCenter, 0, "SPELUNKR");
            text(200, 110, 0.5f, COL_TEXT, C2D_AlignCenter, 0, "%s", fatal);
            text(200, 210, 0.45f, COL_DIM, C2D_AlignCenter, 0, "Press START to exit");
            C2D_TargetClear(bot, COL_PANEL);
            scene_bot(bot);
            C3D_FrameEnd(0);
            continue;
        }

        // First guide load -> tune the last-watched channel.
        LightLock_Lock(&dlock);
        if (guide_loaded && !started && !diag_home) {   // (diagnostic launch: no auto-tune)
            started = true;
            int i = cfg_last[0] ? find_channel(cfg_last) : 0;
            LightLock_Unlock(&dlock);
            tune_now(i);
            LightLock_Lock(&dlock);
        }
        LightLock_Unlock(&dlock);

        if (!guide_loaded && (down & KEY_A)) { guide_failed = false; want_guide = true; }
        if ((down & KEY_SELECT) && !ctl_locked) { settings_menu(top, bot); last_input = osGetTime(); }
        if (want_profiles) { want_profiles = 0; profile_menu(top, bot); last_input = osGetTime(); }
        // The channel on now isn't in this profile (just switched, or just hidden):
        // move to the profile's first channel - a kid profile never keeps playing a hidden one.
        if (guide_loaded && started && !guide_rebuild && guide_n > 0 && tuned_id[0] && !ctl_locked && !channel_visible(tuned_id) && channel_visible(guide[0].id)) {   // (guide already rebuilt)
            log_printf("ui: CH %s isn't in profile %s - switching", tuned_id, profiles[prof_cur].name);
            tune_now(0);
        }
        // Bottom screen auto-off: dark after 6 s without input; any touch or button wakes it.
        if (down || (hidKeysHeld() & KEY_TOUCH)) {
            last_input = osGetTime();
            if (!bottom_lit) { bottom_backlight(true); bottom_lit = true; down &= ~KEY_TOUCH; repeat &= ~KEY_TOUCH; }
        }
        if (cfg_bottom == 2 && bottom_lit && osGetTime() - last_input > 6000) { bottom_backlight(false); bottom_lit = false; }
        if ((down & (KEY_DLEFT | KEY_DRIGHT)) && link_active()) { volume_step((down & KEY_DRIGHT) ? 1 : -1); down &= ~(KEY_DLEFT | KEY_DRIGHT); }
        if (down & (KEY_DLEFT | KEY_DRIGHT)) {
            cfg_volume += (down & KEY_DRIGHT) ? 0.5f : -0.5f;
            if (cfg_volume < 1.0f) cfg_volume = 1.0f;
            if (cfg_volume > 4.0f) cfg_volume = 4.0f;
            player_set_volume(cfg_volume);
            vol_osd_until = osGetTime() + 1500;
            save_at = osGetTime() + 2000;            // save once you've stopped pressing
        }
        if (down & (KEY_ZL | KEY_ZR)) {              // nudge picture vs. sound for THIS tape (20 ms steps)
            int o = player_av_offset() + ((down & KEY_ZR) ? 20 : -20);
            if (o > 300) o = 300;
            if (o < -300) o = -300;
            player_set_av_offset(o);
            sync_set(cur_tape_key, o);
            sync_osd_until = osGetTime() + 1500;
            sync_dirty = osGetTime() + 2000;
        }
        if (sync_dirty && osGetTime() > sync_dirty) { sync_dirty = 0; sync_save(); }
        if (link_active()) {   // TV remote: circle pad up / down = one zoom step on the TV per push
            static int pad_dir;
            circlePosition cp; hidCircleRead(&cp);
            int d = cp.dy > 60 ? 1 : cp.dy < -60 ? -1 : 0;
            if (d && d != pad_dir && tab != TAB_CHAT) {
                link_cmd("ZOOM", d > 0 ? "+1" : "-1");
                int z = link_opt_zoom();
                if (z > 0) snprintf(toast, sizeof(toast), "TV zoom %d.%dx", (z + 10 * d) / 100, ((z + 10 * d) % 100) / 10);
                else snprintf(toast, sizeof(toast), "TV zoom %s", d > 0 ? "in" : "out");
                toast_until = osGetTime() + 1000;
            }
            pad_dir = d;
        }
        else {   // Zoom with the circle pad (up = in): very slow with a small push, faster at
            // full push (still gentle: ~2 s from 1x to the 2x limit), remembered per tape.
            circlePosition cp; hidCircleRead(&cp);
            int dy = cp.dy;
            if ((dy > 24 || dy < -24) && player_has_video() && cur_tape_key[0] && tab != TAB_CHAT) {   // (CHAT: the pad scrolls the chat)
                float push = ((dy > 0 ? dy : -dy) - 24) / 132.0f; if (push > 1) push = 1;
                float rate = 0.03f + 0.47f * push * push;           // zoom units per second
                cur_zoom += (dy > 0 ? 1 : -1) * rate / 60.0f;
                if (cur_zoom < 1.0f) cur_zoom = 1.0f;
                if (cur_zoom > 2.0f) cur_zoom = 2.0f;
                zoom_osd_until = osGetTime() + 1200;
                zoom_set(cur_tape_key, cur_zoom);
                sync_dirty = osGetTime() + 2000;
            }
        }
        // (deferred settings saves are written by the guide worker, off the screen thread)
        remote_tick();
        link_tick();
        if (sleep_at) {                                  // sleep timer: fade out over the last 10 s, then stop
            u64 tn = osGetTime();
            if (tn + 10000 > sleep_at && tn < sleep_at && !muted) player_set_volume(cfg_volume * (float)(sleep_at - tn) / 10000.0f);
            if (tn >= sleep_at) {
                log_printf("ui: sleep timer ended");
                sleep_at = 0; cfg_sleep_min = 0;
                player_stop();
                player_set_volume(cfg_volume);
                sleep_ended = true;
                screens_off();                           // both screens dark, no music: just off, like a TV
                log_printf("ui: sleep timer - screens off, music off (any button wakes them)");
            }
        }
        if (wifi_came_back) {                        // (the check runs on the music thread)
            wifi_came_back = 0;
            http_net_epoch++;                        // every thread drops its old connections
            guide_refresh_all("Wi-Fi back");         // what's on may have moved on while we were away
            log_printf("ui: Wi-Fi is back");
            if (!guide_loaded) want_guide = true;
            if (tuned >= 0 && started && (wake_wait_since || player_state() == PLAYER_ERROR || player_buffering_ms() > 3000)) tune_now(tuned);
            wake_wait_since = 0;
        }
        if (wake_wait_since && osGetTime() - wake_wait_since > 15000) {   // Wi-Fi still not back: try anyway
            wake_wait_since = 0;
            log_printf("ui: no Wi-Fi 15 s after waking - tuning in anyway");
            if (tuned >= 0 && started) tune_now(tuned);
        }
        // HOME button: the system's own HOME handling froze the console while
        // the video decoder was busy. HOME is held back; when pressed, the app
        // stops playback and shuts the decoder down, then opens the HOME Menu.
        bool home_pressed = aptCheckHomePressRejected();    // (reading it clears it: read once)
        if (home_pressed) {
            log_printf("ui: HOME pressed - shutting playback down first (decoder used: %s)", player_decoder_used() ? "yes" : "no");
            mz_pause = true;
            LightLock_Lock(&mz_lock);
            ndspChnWaveBufClear(MZ_CH);
            LightLock_Unlock(&mz_lock);
            player_stop();
            player_decoder_off();
            bg_pause = 1;                                // worker + reaction sender finish their step and wait
            for (int w = 0; w < 60 && !((worker_idle || !worker_thread) && (react_idle || !react_thread)); w++) svcSleepThread(50 * 1000000LL);
            log_printf("ui: background threads %s", (worker_idle || !worker_thread) && (react_idle || !react_thread) ? "paused" : "still busy (continuing anyway)");
            restore_screens();
            aptSetHomeAllowed(true);
            aptJumpToHomeMenu();                         // returns when the user comes back
            aptSetHomeAllowed(false);
            bg_pause = 0;
            log_printf("ui: back from the HOME Menu");
            player_hold(false);                          // the suspend hook parked the video thread
            LightLock_Lock(&mz_lock);
            muzak_rearm();
            LightLock_Unlock(&mz_lock);
            mz_pause = false;
            apply_screens();
            leds_dirty = 1;
            came_back = 0; away_since = 0;
            if (tuned >= 0 && started) tune_now(tuned);
            continue;
        }
        if (came_back) {                             // back from sleep / HOME
            u64 away = osGetTime() - away_since;
            came_back = 0;
            away_since = 0;
            log_printf("ui: back after %.1f s away", away / 1000.0);
            if (away > 60000) guide_refresh_all("woke up");   // away a while: what's on has moved on
            player_hold(false);
            LightLock_Lock(&mz_lock);
            muzak_rearm();                               // DSP buffers don't survive sleep
            LightLock_Unlock(&mz_lock);
            // Rejoin live with a fresh decoder + connection - once. Waking drops Wi-Fi for a few
            // seconds; tuning before it's back failed ("Could not resolve host") and the Wi-Fi-back
            // check tuned a second time. So with no Wi-Fi yet, the Wi-Fi-back check does the tune.
            if (tuned >= 0 && started) {
                bool assoc = false;
                u32 ws = 0;
                if (R_SUCCEEDED(acInit())) { if (R_SUCCEEDED(ACU_GetWifiStatus(&ws))) assoc = ws != 0; acExit(); }
                if (assoc && gethostid() != 0) tune_now(tuned);
                else {
                    log_printf("ui: woke up without Wi-Fi - tuning in when it's back");
                    wifi_ok = 0;                         // so the Wi-Fi check reports it coming back
                    wake_wait_since = osGetTime();
                }
            }
            apply_screens();                             // the system resets backlights on wake
            leds_dirty = 1;                              // ...and the power light
        }
        // The guide changed under us (kid mode filter): follow the tuned channel by id,
        // or switch to the first allowed channel if it's no longer listed.
        if (tuned >= 0 && tuned_id[0] && guide_loaded) {
            LightLock_Lock(&dlock);
            int found = -1;
            if (tuned < guide_n && !strcmp(guide[tuned].id, tuned_id)) found = tuned;
            for (int k = 0; k < guide_n && found < 0; k++) if (!strcmp(guide[k].id, tuned_id)) found = k;
            int n = guide_n;
            LightLock_Unlock(&dlock);
            if (found >= 0) tuned = found;
            else if (n > 0) { log_printf("ui: %s isn't in the guide now - switching", tuned_id); cursor = -1; tune_now(0); }
        }
        guide_focus = cursor >= 0 ? cursor : (tuned >= 0 ? tuned : 0);
        {
            const ProgramInfo* pi = player_program();
            const char* k = pi ? pi->video_key : "";
            const char* tu = pi ? pi->tape_url : "";
            if (strcmp(cur_tape_url, tu)) { LightLock_Lock(&dlock); snprintf(cur_tape_url, sizeof(cur_tape_url), "%s", tu); LightLock_Unlock(&dlock); }
            if (strcmp(cur_tape_key, k)) {
                LightLock_Lock(&dlock); snprintf(cur_tape_key, sizeof(cur_tape_key), "%s", k); LightLock_Unlock(&dlock);
                player_set_av_offset(sync_get(k));     // this tape's own nudge (0 unless you set one)
                cur_zoom = zoom_get(k);                // and its own zoom
            }
        }
        if ((tab == TAB_CHAT) && (!chat_open || chat_tuned != tuned)) chat_refresh = 1;   // opened / channel changed
        if (chat_tuned != tuned) chat_prefetch = 1;      // new channel: have its chat ready before you look
        chat_open = tab == TAB_CHAT;
        check_favorite_starts();
        chat_tuned = tuned;
        if (tab == TAB_CHAT && (down & KEY_X)) chat_refresh = 1;   // refresh chat now
        if ((down & KEY_B) && started) last_channel();                // flip back to the previous channel
        if (tab == TAB_GUIDE && (down & KEY_X)) {                      // the highlighted channel's menu: favorite the show or channel, or hide it
            int i = cursor >= 0 ? cursor : tuned;
            UserProfile* pr = &profiles[prof_cur];
            int pick = -1;
            char show[120] = "", cid[48] = "", cdial[8] = "", cname[64] = "";
            if (i >= 0 && i < guide_n) {
                LightLock_Lock(&dlock);
                const char* t = guide_view == 1 ? guide[i].next : guide[i].now;   // the programme shown in that row
                if (t[0] && strcmp(t, "Loading...") && strcmp(t, "-")) snprintf(show, sizeof(show), "%s", t);
                snprintf(cid, sizeof(cid), "%s", guide[i].id); snprintf(cdial, sizeof(cdial), "%s", guide[i].dial);
                snprintf(cname, sizeof(cname), "%s", guide[i].name);
                LightLock_Unlock(&dlock);
                char sh[120]; fav_show_of(show, sh, sizeof(sh));
                bool fs = show[0] && fav_is(show), fc = chan_fav(cid);
                char r0[80], r1[60], sub[200];
                snprintf(r0, sizeof(r0), "\xE2\x98\x85 %s", !show[0] ? "Favorite this show (none on)" : fs ? "Unfavorite this show" : "Favorite this show");
                snprintf(r1, sizeof(r1), "\xE2\x98\x85 %s", fc ? "Unfavorite this channel" : "Favorite this channel");
                const char* rows[3] = { r0, r1, "Hide this channel" };
                snprintf(sub, sizeof(sub), "CH %s %s%s%s", cdial, fit(cname, 24), sh[0] ? "\n" : "", fit(sh, 44));
                pick = pick_menu(top, bot, "In the guide", sub, rows, 3);
                if (pick == 0) {
                    if (!show[0]) snprintf(toast, sizeof(toast), "Nothing to star right now");
                    else {
                        bool on = fav_toggle(show);
                        if (on) fav_hush = true;     // no "on now" notice for the show you just starred
                        snprintf(toast, sizeof(toast), on ? "\xE2\x98\x85 %s added to favorites" : "%s removed from favorites", fit(sh, 30));
                        log_printf("favorites: %s %s", on ? "added" : "removed", sh);
                    }
                    toast_until = osGetTime() + 2500;
                } else if (pick == 1) {
                    bool on = chan_fav_toggle(cid);
                    snprintf(toast, sizeof(toast), on ? "\xE2\x98\x85 CH %s is a favorite channel" : "CH %s is no longer a favorite", cdial);
                    toast_until = osGetTime() + 2500;
                    log_printf("favorites: channel %s %s", cid, on ? "added" : "removed");
                    save_at = osGetTime() + 500;
                }
            }
            if (pick != 2) { /* (favorites done above, or cancelled) */ }
            else if (pr->kid || ctl_locked) { snprintf(toast, sizeof(toast), pr->kid ? "Kid profile - ask a grown-up" : "Controls locked - L + R + Y to unlock"); toast_until = osGetTime() + 1800; }
            else if (guide_n <= 1) { snprintf(toast, sizeof(toast), "That's the last channel - it stays"); toast_until = osGetTime() + 1800; }
            else if (i >= 0 && i < guide_n && !strcmp(guide[i].id, cid)) {
                {
                    snprintf(toast, sizeof(toast), "CH %s hidden - Settings > APP > Profile brings it back", guide[i].dial);
                    toast_until = osGetTime() + 1800;
                    list_set(pr, guide[i].id, true);
                    LightLock_Lock(&dlock);                  // gone from the guide right away (the full rebuild follows)
                    memmove(&guide[i], &guide[i + 1], sizeof(Channel) * (size_t)(guide_n - i - 1));
                    guide_n--;
                    if (cursor >= guide_n) cursor = guide_n - 1;
                    tuned = chan_index(tuned_id);
                    LightLock_Unlock(&dlock);
                    save_at = osGetTime() + 500; guide_rebuild = 1;
                }
            }
            down &= ~KEY_X;                                            // (not the OSD toggle)
        }
        if ((down & KEY_Y) && link_active()) link_cmd("PAUSE", link_host_paused() ? "0" : "1");
        else if ((down & KEY_Y) && cfg_mode == 0) player_set_paused(!player_paused());
        if (tab == TAB_NOW) {                            // NOW: Up/Down preview other channels, A watches
            if (guide_n && (repeat & (KEY_DUP | KEY_DDOWN))) {
                int b = now_sel >= 0 ? now_sel : (tuned >= 0 ? tuned : 0);
                b += (repeat & KEY_DDOWN) ? 1 : -1;          // down = next channel in the list
                now_sel = (b % guide_n + guide_n) % guide_n;
                sfx_play(SFX_CLICK);
            }
        } else if (TAB_IS_TV) {                         // TV tab: Up/Down choose a set or room, A puts the TV on it
            char vn[LINK_MAX_VIEWS][40]; int cur = 0;
            int nv = link_views(vn, LINK_MAX_VIEWS, &cur);
            if (nv) {
                if (tv_sel < 0 || tv_sel >= nv) tv_sel = cur;
                if (repeat & KEY_DUP) { tv_sel = (tv_sel + nv - 1) % nv; sfx_play(SFX_CLICK); }
                if (repeat & KEY_DDOWN) { tv_sel = (tv_sel + 1) % nv; sfx_play(SFX_CLICK); }
                if (down & KEY_A) { char a[8]; snprintf(a, sizeof(a), "%d", tv_sel); link_cmd("VIEW", a); sfx_play(SFX_FLIP); down &= ~KEY_A; }
            }
        } else if (tab == TAB_REMOTE || tab == TAB_STATS) {   // remote and stats: Up/Down change channel
            if (down & KEY_DUP) chan_step(+1);           // up = higher channel, like a TV
            if (down & KEY_DDOWN) chan_step(-1);
        } else if (tab == TAB_CHAT) {                    // in chat, the d-pad scrolls the conversation
            if (repeat & KEY_DUP) chat_scroll++;
            if ((repeat & KEY_DDOWN) && chat_scroll > 0) chat_scroll--;
        } else {
            if (repeat & KEY_DUP) move_cursor(-1);       // hold to scroll through the guide
            if (repeat & KEY_DDOWN) move_cursor(+1);
        }
        if (down & (KEY_L | KEY_R)) now_sel = -1;        // leaving NOW drops the preview
        if (down & KEY_L) tab = (tab + TAB_COUNT - 1) % TAB_COUNT;
        if (down & KEY_R) tab = (tab + 1) % TAB_COUNT;
        if (down & KEY_X) osd_until = osGetTime() < osd_until ? 0 : osGetTime() + OSD_MS;
        if ((down & KEY_A) && guide_loaded) {
            if (tab == TAB_GUIDE && cursor >= 0 && cursor != tuned) tune_now(cursor);       // watch highlighted
            else if ((tab == TAB_GUIDE && cursor == tuned) || (tab == TAB_NOW && (now_sel < 0 || now_sel == tuned))) {
                snprintf(toast, sizeof(toast), "Refreshing CH %s", guide[tuned].dial);   // A on what's playing: reload it
                toast_until = osGetTime() + 1500;
                tune_now(tuned);
            }
            else if (tab == TAB_NOW && now_sel >= 0 && now_sel != tuned) { tune_now(now_sel); now_sel = -1; }   // watch the preview
            else if (player_state() == PLAYER_ERROR) tune_now(tuned);                       // retry
        }
        if ((down & KEY_Y) && tab == TAB_CHAT) open_chat_keyboard();
        if (tab == TAB_CHAT) {
            if (down & KEY_CPAD_UP) chat_scroll++;
            if ((down & KEY_CPAD_DOWN) && chat_scroll > 0) chat_scroll--;
        }

        // Touch: drag to scroll (guide, log, chat); a tap without dragging acts on release.
        {
            static bool touching, dragged;
            static touchPosition t0;
            static int scroll0;
            u32 held = hidKeysHeld();
            if (down & KEY_TOUCH) {
                hidTouchRead(&t0);
                if (tab == TAB_REMOTE && cfg_remote == 1 && t0.py >= 26) remote_touch(t0, 3);   // grab the dial's ring
                touching = true; dragged = false;
                scroll0 = tab == TAB_GUIDE ? guide_scroll * ROW_H + (int)guide_frac : chat_scroll;
            } else if (touching && (held & KEY_TOUCH)) {
                touchPosition t;
                hidTouchRead(&t);
                if (tab == TAB_REMOTE && cfg_remote == 1 && dial_dragging) { remote_touch(t, 1); dragged = true; }   // turning the dial
                int dxs = (int)t.px - (int)t0.px;
                if (tab == TAB_GUIDE && !dragged && (dxs > 50 || dxs < -50)) { guide_view = dxs < 0; dragged = true; }
                int dy = (int)t.py - (int)t0.py;
                // Only the scrolling lists treat movement as a drag; elsewhere (remote
                // buttons like SPELUNK) a slightly moving finger still counts as a tap.
                if ((tab == TAB_GUIDE || tab == TAB_CHAT) && t0.py >= 26 && (dragged || dy > 6 || dy < -6)) {
                    dragged = true;
                    if (tab == TAB_GUIDE) {                  // follow the finger pixel by pixel
                        scroll_free = true;
                        int px = scroll0 - dy, maxpx = (guide_n - VISIBLE_ROWS) * ROW_H;
                        if (px > maxpx) px = maxpx;
                        if (px < 0) px = 0;
                        guide_scroll = px / ROW_H;
                        guide_frac = (float)(px % ROW_H);
                    }
                    else if (tab == TAB_CHAT) { chat_scroll = scroll0 + dy / 16; if (chat_scroll < 0) chat_scroll = 0; }
                }
            } else if (touching) {
                touching = false;
                if (tab == TAB_REMOTE && dial_dragging) remote_touch(t0, 2);      // let go of the dial
                else if (!dragged) handle_touch(t0);                             // a tap: tabs, buttons, hub, switch
            }
        }
        chat_enabled = (tab == TAB_CHAT);

        // Debounced tune after surfing stops, like a real cable box.

        player_update();
        {   // What's actually playing goes back into the guide row: the guide's view of a
            // channel can lag (a break, a refresh still to come) - the tuner knows for sure.
            const ProgramInfo* pi = player_program();
            if (pi && player_state() == PLAYER_PLAYING && !strcmp(pi->type, "video") && pi->title[0] && tuned >= 0) {
                LightLock_Lock(&dlock);
                if (tuned < guide_n && !strcmp(guide[tuned].id, tuned_id) && strcmp(guide[tuned].now, pi->title)) {
                    snprintf(guide[tuned].now, sizeof(guide[tuned].now), "%s", pi->title);
                    snprintf(guide[tuned].year, sizeof(guide[tuned].year), "%s", pi->year);
                }
                LightLock_Unlock(&dlock);
            }
        }
        {   // A channel still tuning after 35 s: retune it (a manual reload fixed the
            // hangs on CH 2 and 9 - a download that stalled without failing). Twice at most.
            static u32 wd_seq = 0xFFFFFFFF;
            static u64 wd_since;
            static int wd_tries;
            static bool wd_retuning;
            PlayerState ps = player_state();
            bool waiting = ps == PLAYER_CONNECTING || ps == PLAYER_BUFFERING;
            bool failed = ps == PLAYER_ERROR;          // "Tuning failed": it used to just sit there (CH SIGNPOST)
            if (wd_seq != tune_seq) { wd_seq = tune_seq; wd_since = osGetTime(); if (!wd_retuning) wd_tries = 0; wd_retuning = false; }
            if ((!waiting && !failed) || player_paused() || !wifi_ok || link_active()) wd_since = osGetTime();
            else if (osGetTime() - wd_since > (failed ? 8000u : 35000u) && wd_tries < (failed ? 3 : 2) && tuned >= 0) {
                wd_tries++;
                wd_retuning = true;
                if (failed) log_printf("ui: tuning failed - trying again on its own (%d of 3)", wd_tries);
                else log_printf("ui: still tuning after 35 s - retuning (%d of 2)", wd_tries);
                tune_now(tuned);
            }
        }
        {   // Music while nothing's on (tuning, guide, paused, long stalls); just soft
            // static for a short buffering pause while you're watching.
            PlayerState ps = player_state();
            bool rebuf = player_rebuffering();
            bool want = !guide_loaded || ps != PLAYER_PLAYING;              // (not while paused)
            bool music = !rebuf || player_buffering_ms() > 10000;
            // A silent tape (vacation slides on CH 600, or any tape quiet for 6 s):
            // let the waiting music and static play over it.
            static u64 quiet_since;
            bool silent_ch = tuned >= 0 && tuned < guide_n && !strcmp(guide[tuned].id, "vacation-slides");
            if (ps == PLAYER_PLAYING && !player_paused() && player_audio_level() < 20) { if (!quiet_since) quiet_since = osGetTime(); }
            else quiet_since = 0;
            if (silent_ch || (quiet_since && osGetTime() - quiet_since > 6000)) { want = true; music = true; }
            if (sleep_ended) want = false;               // the sleep timer ended: silence, not the waiting music on loop
            if (link_active()) want = false;            // TV remote: the TV makes the sound
            muzak_request(want, music);
        }

        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        C2D_TextBufClear(tbuf);
        C2D_TargetClear(top, C2D_Color32(0, 0, 0, 0xFF));
        scene_top(top);
        LightLock_Lock(&dlock);
        draw_top();
        LightLock_Unlock(&dlock);
        C2D_TargetClear(bot, COL_BG);
        scene_bot(bot);
        LightLock_Lock(&dlock);
        draw_tabs();
        draw_lock_tag();
        if (tab == TAB_GUIDE) draw_guide();          // (already under the lock taken above - never lock it twice)
        else if (tab == TAB_NOW) draw_now();
        LightLock_Unlock(&dlock);
        if (tab == TAB_CHAT) draw_chat();
        if (TAB_IS_TV) draw_tv();
        else if (tab == TAB_STATS) draw_stats(); // takes the lock itself
        if (tab == TAB_REMOTE) { LightLock_Lock(&dlock); draw_remote(); draw_dial_tip(); LightLock_Unlock(&dlock); }

        dim_frame(top, bot);
        C3D_FrameEnd(0);
    }

    app_quit = 1;
    log_printf("exiting");
    mz_quit = true;
    if (mz_thread) { threadJoin(mz_thread, U64_MAX); threadFree(mz_thread); }
    muzak_stop();
    aptUnhook(&apt_cookie);
    if (save_at) config_save();
    if (sync_dirty) sync_save();
    if (guide_loaded) guide_save();
    restore_screens();
    if (bright_touched && orig_top_raw && R_SUCCEEDED(gspLcdInit())) { GSPLCD_SetBrightnessRaw(GSPLCD_SCREEN_TOP, orig_top_raw); gspLcdExit(); }   // system brightness back
    if (player_ok) player_stop();                    // cancel the tape download first (instant)
    link_exit();
    if (react_thread) { threadJoin(react_thread, U64_MAX); threadFree(react_thread); }
    if (worker_thread) { threadJoin(worker_thread, U64_MAX); threadFree(worker_thread); }
    if (leds_are_off) leds_set(false);              // status lights back as they were
    if (player_ok) player_exit();
    if (net_ok) net_exit();
    if (ndsp_ok) ndspExit();
    log_quit = true;
    if (log_thread) { threadJoin(log_thread, U64_MAX); threadFree(log_thread); }
    log_set_async(0);                                // writes whatever is still queued
    log_printf("exit");
    log_close();
    romfsExit();
    free(js_engine_src);
    free(js_glue_src);
    free(js_rooms_src);
    C2D_TextBufDelete(tbuf);
    C2D_Fini();
    C3D_Fini();
    gfxExit();
    return 0;
}
