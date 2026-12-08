// 3DS side of the SPELUNKR link (see link.h and core/spklink.h for the protocol).
// One thread: UDP to find the host, then one TCP connection for commands and state.
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "link.h"
#include "core/spklink.h"
#include "core/log.h"

static Thread th;
static volatile bool quit, enabled;
static volatile LinkState state = LINK_OFF;
static LightLock lk;                             // guards everything below that the UI reads or writes

static char my_name[40];
static char token[48], saved_ip[40];
static bool saved_new;                           // token / address changed: main saves it
static char host_name[48], host_ip[40];
static int host_port;
static char code[8];
static bool code_ready, code_asked;
static char chan[64];
static bool chan_new;
static int host_vol = -1;
static bool host_muted, host_paused;
static char outq[16][160];                      // lines waiting to go out (when linked)
static int out_n;
static char last_err[64];
static LinkNow now_info;
static bool now_have;
static bool opt_cc, opt_react; static int opt_zoom = -1;
static char views[LINK_MAX_VIEWS][40];
static int views_n, view_cur;

static u64 now_ms(void) { return osGetTime(); }

static void enqueue(const char* line) {
    LightLock_Lock(&lk);
    if (out_n < 16) { snprintf(outq[out_n], sizeof(outq[0]), "%s\n", line); out_n++; }
    LightLock_Unlock(&lk);
}

static bool send_all(int s, const char* b, size_t n) {
    while (n) {
        ssize_t k = send(s, b, n, 0);
        if (k < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) { svcSleepThread(5 * 1000000LL); continue; } return false; }
        b += k; n -= (size_t)k;
    }
    return true;
}
static bool send_line(int s, const char* line) {
    char b[200];
    int n = snprintf(b, sizeof(b), "%s\n", line);
    return send_all(s, b, (size_t)n);
}

// The 3DS has ONE socket service session per app, and a socket call that waits
// (poll with a timeout, a blocking connect/recv) holds it: every other socket call in
// the app - the tape downloads included - queues behind it. With the TV off, the old
// loop sat in poll() ~100% of the time and downloads fell from ~1 MB/s to ~150 KB/s
// (logs 2026-12-04..06: back to 1.1 MB/s the moment the TV remote was switched off).
// So this thread never waits inside a socket call: it checks (timeout 0) and sleeps.
static int poll_now(struct pollfd* p) { return poll(p, 1, 0); }
static void nap(int ms) { svcSleepThread((s64)ms * 1000000LL); }

// Non-blocking connect with a timeout (a host that went away doesn't hang the thread).
static int tcp_connect(const char* ip, int port, int timeout_ms) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET; a.sin_port = htons((u16)port); a.sin_addr.s_addr = inet_addr(ip);
    int r = connect(s, (struct sockaddr*)&a, sizeof(a));
    if (r < 0 && errno != EINPROGRESS && errno != EALREADY) { close(s); return -1; }
    if (r < 0) {
        int got = 0;
        for (int waited = 0; waited < timeout_ms && !quit; waited += 50) {
            struct pollfd p = { s, POLLOUT, 0 };
            got = poll_now(&p);
            if (got > 0) { if (p.revents & (POLLERR | POLLHUP)) got = -1; break; }
            if (got < 0) break;
            nap(50);
        }
        if (got <= 0) { close(s); return -1; }
    }
    return s;
}

static int udp_open(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    if (u < 0) return -1;
    int one = 1;
    setsockopt(u, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(u, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    struct sockaddr_in a = { 0 };
    a.sin_family = AF_INET; a.sin_port = htons(SPK_LINK_UDP_PORT); a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(u, (struct sockaddr*)&a, sizeof(a)) < 0) { log_printf("link: UDP port %d busy (%d)", SPK_LINK_UDP_PORT, errno); close(u); return -1; }
    fcntl(u, F_SETFL, fcntl(u, F_GETFL, 0) | O_NONBLOCK);
    return u;
}

// One line from the host.
static void handle(int s, char* line) {
    char* f[2 + LINK_MAX_VIEWS];
    int k = spk_link_split(line, f, 2 + LINK_MAX_VIEWS);
    if (!k || !f[0][0]) return;
    if (!strcmp(f[0], "WELCOME") && k >= 4) {
        LightLock_Lock(&lk);
        spk_link_field(host_name, sizeof(host_name), f[2]);
        if (strcmp(token, f[3]) || strcmp(saved_ip, host_ip)) {
            snprintf(token, sizeof(token), "%s", f[3]);
            snprintf(saved_ip, sizeof(saved_ip), "%s", host_ip);
            saved_new = true;
        }
        code_asked = false;
        LightLock_Unlock(&lk);
        state = LINK_LINKED;
        log_printf("link: linked to %s (%s:%d)", host_name, host_ip, host_port);
    } else if (!strcmp(f[0], "PAIR") || !strcmp(f[0], "DENIED")) {
        LightLock_Lock(&lk);
        code_asked = true; code_ready = false;
        snprintf(last_err, sizeof(last_err), "%s", f[0][0] == 'D' ? "Wrong code - try again" : "");
        LightLock_Unlock(&lk);
        state = LINK_NEED_CODE;
        log_printf("link: %s asks for its pairing code%s", host_name, f[0][0] == 'D' ? " (the last one was wrong)" : "");
    } else if (!strcmp(f[0], "STATE") && k >= 5) {
        LightLock_Lock(&lk);
        if (strcmp(chan, f[1])) { snprintf(chan, sizeof(chan), "%s", f[1]); chan_new = true; }
        host_vol = atoi(f[2]); host_muted = atoi(f[3]) != 0; host_paused = atoi(f[4]) != 0;
        LightLock_Unlock(&lk);
    } else if (!strcmp(f[0], "NOW") && k >= 9) {
        LightLock_Lock(&lk);
        LinkNow n = { 0 };
        snprintf(n.chan_id, sizeof(n.chan_id), "%s", f[1]);
        snprintf(n.chan_name, sizeof(n.chan_name), "%s", f[2]);
        snprintf(n.title, sizeof(n.title), "%s", f[3]);
        snprintf(n.year, sizeof(n.year), "%s", f[4]);
        snprintf(n.archive_id, sizeof(n.archive_id), "%s", f[5]);
        snprintf(n.kind, sizeof(n.kind), "%s", f[6]);
        n.start_ms = atoll(f[7]); n.end_ms = atoll(f[8]);
        n.seq = now_info.seq + 1;
        now_info = n; now_have = true;
        LightLock_Unlock(&lk);
    } else if (!strcmp(f[0], "OPTS") && k >= 4) {
        opt_cc = atoi(f[1]) != 0; opt_zoom = atoi(f[2]); opt_react = atoi(f[3]) != 0;
    } else if (!strcmp(f[0], "VIEWS") && k >= 2) {
        LightLock_Lock(&lk);
        view_cur = atoi(f[1]);
        views_n = 0;
        for (int i = 2; i < k && views_n < LINK_MAX_VIEWS; i++) spk_link_field(views[views_n++], sizeof(views[0]), f[i]);
        LightLock_Unlock(&lk);
    }
    (void)s;
}

static void link_main(void* arg) {
    (void)arg;
    int u = -1, s = -1;
    char rb[2048]; size_t rn = 0;
    u64 last_find = 0, last_rx = 0, last_ping = 0, last_saved_try = 0;
    int saved_wait = 6000, saved_fails = 0;            // the last host, tried directly: 6 s, 12, 24 ... 2 min
    while (!quit) {
        if (!enabled) {
            if (s >= 0) { close(s); s = -1; }
            if (u >= 0) { close(u); u = -1; }
            state = LINK_OFF;
            svcSleepThread(200 * 1000000LL);
            continue;
        }
        if (s < 0) {                                         // ---- searching
            if (state != LINK_NEED_CODE) state = LINK_SEARCHING;
            if (u < 0) { u = udp_open(); if (u < 0) { svcSleepThread(2000 * 1000000LL); continue; } }
            u64 t = now_ms();
            if (t - last_find > (saved_fails >= 3 ? 5000u : 2000u)) {   // ask: anyone there?
                last_find = t;
                char m[96];
                snprintf(m, sizeof(m), "SPKFIND\t%d\t%s", SPK_LINK_VERSION, my_name);
                struct sockaddr_in b = { 0 };
                b.sin_family = AF_INET; b.sin_port = htons(SPK_LINK_UDP_PORT); b.sin_addr.s_addr = htonl(INADDR_BROADCAST);
                sendto(u, m, strlen(m), 0, (struct sockaddr*)&b, sizeof(b));
            }
            char ip[40] = ""; int port = 0; char name[48] = "", kind[16] = "";
            struct pollfd p = { u, POLLIN, 0 };
            if (poll_now(&p) > 0) {
                char m[SPK_LINK_LINE_MAX];
                struct sockaddr_in from; socklen_t fl = sizeof(from);
                ssize_t k = recvfrom(u, m, sizeof(m) - 1, 0, (struct sockaddr*)&from, &fl);
                if (k > 0) {
                    m[k] = 0;
                    if (spk_link_parse_beacon(m, &port, kind, sizeof(kind), name, sizeof(name)))
                        snprintf(ip, sizeof(ip), "%s", inet_ntoa(from.sin_addr));
                }
            }
            bool direct = false;
            if (ip[0]) { saved_wait = 6000; saved_fails = 0; }          // a TV answered: back to quick tries
            else if (saved_ip[0] && t - last_saved_try > (u64)saved_wait) {   // nothing heard: try the last host directly
                last_saved_try = t; direct = true;
                snprintf(ip, sizeof(ip), "%s", saved_ip); port = SPK_LINK_TCP_PORT; snprintf(name, sizeof(name), "%s", saved_ip);
            }
            if (!ip[0]) { nap(250); continue; }
            state = state == LINK_NEED_CODE ? LINK_NEED_CODE : LINK_CONNECTING;
            s = tcp_connect(ip, port, 2000);
            if (s < 0) {
                if (direct) {                                // the TV is off: ask less and less often
                    saved_fails++;
                    if (saved_wait < 120000) saved_wait *= 2;
                    if (saved_fails <= 2 || saved_fails % 10 == 0)
                        log_printf("link: no TV at %s (try %d) - next try in %d s", ip, saved_fails, saved_wait / 1000);
                } else log_printf("link: couldn't connect to %s at %s:%d", name, ip, port);
                nap(1000); continue;
            }
            saved_wait = 6000; saved_fails = 0;
            LightLock_Lock(&lk);
            snprintf(host_ip, sizeof(host_ip), "%s", ip); host_port = port;
            if (!host_name[0] || strcmp(host_name, name)) snprintf(host_name, sizeof(host_name), "%s", name);
            char hello[160];
            snprintf(hello, sizeof(hello), "HELLO\t%d\t%s\t%s", SPK_LINK_VERSION, my_name, token[0] ? token : "-");
            out_n = 0;                                       // (nothing old goes to a new connection)
            now_have = false; views_n = 0; opt_zoom = -1; opt_react = false;
            LightLock_Unlock(&lk);
            if (!send_line(s, hello)) { close(s); s = -1; continue; }
            log_printf("link: found %s (%s) at %s:%d - saying hello", name, kind[0] ? kind : "?", ip, port);
            rn = 0; last_rx = last_ping = now_ms();
            if (u >= 0) { close(u); u = -1; }                // (the UDP port isn't needed while connected)
            continue;
        }
        // ---- connected
        struct pollfd p = { s, POLLIN, 0 };
        int pr = poll_now(&p);
        if (pr == 0) nap(50);
        bool drop = false;
        if (pr > 0 && (p.revents & POLLIN)) {
            ssize_t k = recv(s, rb + rn, sizeof(rb) - 1 - rn, 0);
            if (k <= 0) drop = true;
            else {
                rn += (size_t)k; rb[rn] = 0; last_rx = now_ms();
                char* nl;
                while ((nl = memchr(rb, '\n', rn))) {
                    *nl = 0;
                    handle(s, rb);
                    size_t used = (size_t)(nl - rb) + 1;
                    memmove(rb, nl + 1, rn - used); rn -= used; rb[rn] = 0;
                }
                if (rn >= sizeof(rb) - 1) rn = 0;            // (a runaway line: drop it)
            }
        } else if (pr > 0 && (p.revents & (POLLERR | POLLHUP))) drop = true;
        // pairing code typed on the 3DS
        LightLock_Lock(&lk);
        bool have_code = code_ready; char c[8]; snprintf(c, sizeof(c), "%s", code); code_ready = false;
        LightLock_Unlock(&lk);
        if (have_code && !drop) {
            if (c[0]) { char m[32]; snprintf(m, sizeof(m), "CODE\t%s", c); drop = !send_line(s, m); }
            else { enabled = false; drop = true; }           // cancelled: stop asking (Settings turns it back on)
        }
        // commands (only once linked)
        if (state == LINK_LINKED && !drop) {
            LightLock_Lock(&lk);
            int n = out_n; char q[16][160]; memcpy(q, outq, sizeof(q)); out_n = 0;
            LightLock_Unlock(&lk);
            for (int i = 0; i < n && !drop; i++) drop = !send_all(s, q[i], strlen(q[i]));
        }
        // PING while connected, pairing included (the host answers PONG then too), so a 3DS
        // waiting for its code isn't dropped after 15 s and made to say HELLO again.
        if (!drop && now_ms() - last_ping > 5000) { last_ping = now_ms(); drop = !send_line(s, "PING"); }
        if (!drop && now_ms() - last_rx > 15000) { log_printf("link: %s went quiet - searching again", host_name); drop = true; }
        if (drop) {
            if (state == LINK_LINKED) log_printf("link: lost %s - searching again", host_name);
            close(s); s = -1;
            if (state != LINK_NEED_CODE || !enabled) state = enabled ? LINK_SEARCHING : LINK_OFF;
            svcSleepThread(500 * 1000000LL);
        }
    }
    if (s >= 0) close(s);
    if (u >= 0) close(u);
}

void link_start(const char* client_name, const char* tok, const char* last_ip) {
    LightLock_Init(&lk);
    spk_link_field(my_name, sizeof(my_name), client_name && client_name[0] ? client_name : "3DS");
    snprintf(token, sizeof(token), "%s", tok ? tok : "");
    snprintf(saved_ip, sizeof(saved_ip), "%s", last_ip ? last_ip : "");
    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    quit = false;
    th = threadCreate(link_main, NULL, 24 * 1024, prio + 2, -2, false);
    if (!th) log_printf("link: thread didn't start");
}
void link_exit(void) {
    if (!th) return;
    quit = true;
    threadJoin(th, 2000000000ULL);
    threadFree(th);
    th = NULL;
}
void link_enable(bool on) {
    if (on && !enabled) log_printf("link: TV remote on - looking for SPELUNKR on PC / Switch");
    if (!on && enabled) log_printf("link: TV remote off");
    enabled = on;
}
LinkState link_state(void) { return state; }
bool link_active(void) { return enabled && state == LINK_LINKED; }
const char* link_host_name(void) { return host_name; }
void link_status(char* out, int n) {
    LightLock_Lock(&lk);
    switch (state) {
        case LINK_OFF:        snprintf(out, (size_t)n, "Off"); break;
        case LINK_SEARCHING:  snprintf(out, (size_t)n, "Searching..."); break;
        case LINK_CONNECTING: snprintf(out, (size_t)n, "Connecting..."); break;
        case LINK_NEED_CODE:  snprintf(out, (size_t)n, "%s", last_err[0] ? last_err : "Enter the TV's code"); break;
        case LINK_LINKED:     snprintf(out, (size_t)n, "%s", host_name); break;
    }
    LightLock_Unlock(&lk);
}
bool link_code_wanted(void) {
    LightLock_Lock(&lk);
    bool w = code_asked;
    code_asked = false;
    LightLock_Unlock(&lk);
    return w;
}
void link_send_code(const char* c4) {
    LightLock_Lock(&lk);
    snprintf(code, sizeof(code), "%s", c4 ? c4 : "");
    code_ready = true;
    last_err[0] = 0;
    LightLock_Unlock(&lk);
}
bool link_take_saved(char* tok, int tn, char* ip, int in) {
    LightLock_Lock(&lk);
    bool n = saved_new;
    if (n) { snprintf(tok, (size_t)tn, "%s", token); snprintf(ip, (size_t)in, "%s", saved_ip); saved_new = false; }
    LightLock_Unlock(&lk);
    return n;
}
void link_tune(const char* id) {
    char m[120], f[96];
    spk_link_field(f, sizeof(f), id);
    snprintf(m, sizeof(m), "TUNE\t%s", f);
    enqueue(m);
}
void link_cmd(const char* cmd, const char* arg) {
    char m[120];
    if (arg) snprintf(m, sizeof(m), "%s\t%s", cmd, arg); else snprintf(m, sizeof(m), "%s", cmd);
    enqueue(m);
}
bool link_take_channel(char* out, int n) {
    LightLock_Lock(&lk);
    bool c = chan_new;
    if (c) { snprintf(out, (size_t)n, "%s", chan); chan_new = false; }
    LightLock_Unlock(&lk);
    return c;
}
bool link_host_muted(void) { return host_muted; }
bool link_host_paused(void) { return host_paused; }
int  link_host_volume(void) { return host_vol; }
bool link_now(LinkNow* out) {
    LightLock_Lock(&lk);
    bool h = now_have;
    if (h) *out = now_info;
    LightLock_Unlock(&lk);
    return h;
}
bool link_opt_captions(void) { return opt_cc; }
int  link_opt_zoom(void) { return opt_zoom; }
bool link_opt_can_react(void) { return opt_react; }
int link_views(char names[][40], int max, int* current) {
    LightLock_Lock(&lk);
    int n = views_n < max ? views_n : max;
    for (int i = 0; i < n; i++) memcpy(names[i], views[i], sizeof(views[0]));
    if (current) *current = view_cur;
    LightLock_Unlock(&lk);
    return n;
}
