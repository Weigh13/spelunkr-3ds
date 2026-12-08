// Screenshots (see screenshot.h).
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include "screenshot.h"
#include "png_write.h"
#include "player.h"
#include "core/log.h"

#define SHOT_DIR "sdmc:/3ds/spelunkr3ds/screenshots"
#define SHOT_W 400
#define SHOT_H 480

typedef struct { uint8_t* rgb; char name[64]; u64 t0; } ShotJob;
static volatile bool shot_busy;
static volatile bool shot_ready;
static char shot_msg[120];

// Copies one screen's last frame into out (RGB, SHOT_W wide) at (ox, oy).
// The framebuffer is stored rotated: column x of the screen is 240 bytes-per-pixel
// rows, bottom to top.
static void grab(uint8_t* out, int ox, int oy, gfxScreen_t scr, int sw) {
    u16 fw = 0, fh = 0;
    const u8* fb = gfxGetFramebuffer(scr, GFX_LEFT, &fw, &fh);
    GSPGPU_FramebufferFormat fmt = gfxGetScreenFormat(scr);
    int bpp = fmt == GSP_RGBA8_OES ? 4 : fmt == GSP_BGR8_OES ? 3 : 2;
    if (!fb || fw < 240 || fh < sw) return;
    GSPGPU_InvalidateDataCache(fb, (u32)fw * fh * bpp);          // (the GPU wrote it, not the CPU)
    int step = fh >= sw * 2 ? 2 : 1;                              // 800px top screen: every other column
    for (int y = 0; y < 240; y++) {
        uint8_t* o = out + ((size_t)(oy + y) * SHOT_W + ox) * 3;
        for (int x = 0; x < sw; x++, o += 3) {
            const u8* p = fb + ((size_t)x * step * fw + (239 - y)) * bpp;
            if (fmt == GSP_BGR8_OES) { o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; }
            else if (fmt == GSP_RGBA8_OES) { o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; }
            else {                                                // RGB565 (and close enough for the 16-bit others)
                u16 v = (u16)(p[0] | p[1] << 8);
                o[0] = (u8)((v >> 11) << 3); o[1] = (u8)(((v >> 5) & 63) << 2); o[2] = (u8)((v & 31) << 3);
            }
        }
    }
}

static void shot_job(void* arg) {
    ShotJob* j = arg;
    // Compress below the screen thread (it's the CPU-heavy part), write at the writer's own priority.
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    svcSetThreadPriority(CUR_THREAD_HANDLE, prio + 2 > 0x3F ? 0x3F : prio + 2);
    uLongf zl = 0;
    uint8_t* z = png_deflate(j->rgb, SHOT_W, SHOT_H, 6, &zl);
    free(j->rgb);
    u64 t1 = osGetTime();
    svcSetThreadPriority(CUR_THREAD_HANDLE, prio);
    mkdir(SHOT_DIR, 0777);
    char path[128];
    snprintf(path, sizeof(path), SHOT_DIR "/%s.png", j->name);
    // Two shots in the same second got the same name, and the second replaced the first.
    struct stat st;
    size_t base = strlen(j->name);
    for (int k = 2; k < 100 && stat(path, &st) == 0; k++) {
        snprintf(j->name + base, sizeof(j->name) - base, "_%d", k);   // 2026-12-01_22-52-43_2
        snprintf(path, sizeof(path), SHOT_DIR "/%s.png", j->name);
    }
    FILE* f = z ? fopen(path, "wb") : NULL;
    u64 t_open = osGetTime();
    if (f) setvbuf(f, NULL, _IOFBF, 64 * 1024);       // big writes, like the index cache (it saves at 2+ MB/s)
    int ok = f && png_write_file(f, SHOT_W, SHOT_H, z, zl);
    u64 t_write = osGetTime();
    if (f && fclose(f) != 0) ok = 0;
    if (!ok && f) remove(path);
    u64 t2 = osGetTime();
    log_printf("screenshot: %s %s (%lu KB; compress %llu ms, write %llu ms: open %llu, write %llu, close %llu)", ok ? "saved" : "FAILED", path,
               (unsigned long)(zl / 1024), (unsigned long long)(t1 - j->t0), (unsigned long long)(t2 - t1),
               (unsigned long long)(t_open - t1), (unsigned long long)(t_write - t_open), (unsigned long long)(t2 - t_write));
    if (ok) snprintf(shot_msg, sizeof(shot_msg), "Screenshot saved: %s.png", j->name);
    else snprintf(shot_msg, sizeof(shot_msg), "The screenshot couldn't be saved");
    free(z);
    free(j);
    __sync_synchronize();
    shot_ready = true;
    shot_busy = false;
}

bool shot_take(void) {
    if (shot_busy) return false;
    ShotJob* j = calloc(1, sizeof(ShotJob));
    uint8_t* rgb = j ? calloc((size_t)SHOT_W * SHOT_H, 3) : NULL;
    if (!rgb) { free(j); return false; }
    j->t0 = osGetTime();
    grab(rgb, 0, 0, GFX_TOP, 400);
    grab(rgb, 40, 240, GFX_BOTTOM, 320);                          // bottom screen centred under the top one
    time_t now = (time_t)(osGetTime() / 1000 - 2208988800ULL);    // 3DS clock (local time)
    struct tm tmv;
    gmtime_r(&now, &tmv);
    snprintf(j->name, sizeof(j->name), "%04d-%02d-%02d_%02d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    j->rgb = rgb;
    shot_busy = true;
    log_printf("screenshot: grabbed both screens (%llu ms)", (unsigned long long)(osGetTime() - j->t0));
    if (!player_run_later(shot_job, j)) shot_job(j);              // (no writer thread: save it here)
    return true;
}

bool shot_poll(char* msg, size_t n) {
    if (!shot_ready) return false;
    shot_ready = false;
    snprintf(msg, n, "%s", shot_msg);
    return true;
}
