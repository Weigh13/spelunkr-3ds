// SPELUNKR link: the 3DS as a remote and second screen for SPELUNKR on PC / Switch.
// Header-only and portable (no platform calls): the 3DS client (3ds/source/link.c) and
// the PC/Switch host both include it, so the wire format lives in one place.
//
// ---- Protocol v1 (plain text, UTF-8, one message per line, fields split by TAB) ----
//
// Finding each other (UDP, port SPK_LINK_UDP_PORT, same Wi-Fi):
//   host  -> broadcast every ~2 s, and as a unicast reply to every SPKFIND it hears:
//            SPKLINK <tab> 1 <tab> <tcp port> <tab> <kind: pc|switch> <tab> <host name>
//   client-> broadcast every ~2 s while searching:
//            SPKFIND <tab> 1 <tab> <client name>
//
// Talking (TCP, the port from the beacon; normally SPK_LINK_TCP_PORT). Client first:
//   HELLO  <tab> 1 <tab> <client name> <tab> <token or ->
//   host:  WELCOME <tab> 1 <tab> <host name> <tab> <token>   linked (client keeps the token)
//          PAIR                                              unknown client: the TV shows a
//                                                            4-digit code for ~60 s
//   client: CODE <tab> <4 digits>      host: WELCOME ... (as above)  or  DENIED (wrong code;
//                                      the client may try again with the same code shown)
//
// Once linked, client -> host (the host does what its own buttons would do):
//   TUNE  <tab> <channel id>          spelunkr channel id, e.g. happy-trees
//   VOL   <tab> +1 | -1               one volume step up / down
//   MUTE  <tab> 1 | 0
//   PAUSE <tab> 1 | 0
//   LIVE                              back to live (GO LIVE)
//   CC    <tab> 1 | 0                 captions on / off
//   ZOOM  <tab> +1 | -1               one zoom step (0.1x): the tape's picture, or a room's zoom
//   REACT <tab> <0-6>                 a reaction now: laugh, skull, shocked, fire, question, sad, heart
//   VIEW  <tab> <index>               show the TV on this set / room (index into VIEWS)
//   PING                              every ~5 s, also while pairing; the host answers PONG
//
// Host -> client, right after WELCOME and whenever any of it changes (from either side):
//   STATE <tab> <channel id> <tab> <volume 0-100> <tab> <muted 0|1> <tab> <paused 0|1>
//   VIEWS <tab> <current index> <tab> <name 0> <tab> <name 1> ...   (0 = full screen, then sets, then rooms)
//   NOW   <tab> <channel id> <tab> <channel name> <tab> <title> <tab> <year> <tab> <archive.org id>
//         <tab> <video|ad|break> <tab> <start ms> <tab> <end ms>   (spelunkr schedule times, Unix ms;
//                                                                    title and id empty in a break)
//   OPTS  <tab> <captions 0|1> <tab> <zoom x100> <tab> <can react 0|1>
//
// (CC, ZOOM, REACT, VIEW, VIEWS, NOW and OPTS were added 2026-12-04; still version 1, since both
// sides ignore what they don't know.)
// Either side may close the connection; the client goes back to searching and links
// again with its token, without a code. Unknown messages are ignored (forward compatible).
// One host may have several clients; each gets every STATE.
#pragma once
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define SPK_LINK_VERSION   1
#define SPK_LINK_UDP_PORT  41870
#define SPK_LINK_TCP_PORT  41871
#define SPK_LINK_LINE_MAX  512        // longest line either side sends (a sane cap for buffers)

// Splits a line in place at TABs (strips a trailing \r\n). Returns the field count.
static inline int spk_link_split(char* line, char** f, int max) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    int k = 0;
    char* p = line;
    while (k < max) {
        f[k++] = p;
        char* t = strchr(p, '\t');
        if (!t) break;
        *t = 0; p = t + 1;
    }
    return k;
}

// Copies a value into a field: tabs and line breaks become spaces.
static inline void spk_link_field(char* out, size_t n, const char* s) {
    size_t i = 0;
    for (; s && *s && i + 1 < n; s++) out[i++] = (*s == '\t' || *s == '\n' || *s == '\r') ? ' ' : *s;
    if (n) out[i] = 0;
}

// Parses a host beacon. Returns false if it isn't one (or is a newer major version).
static inline bool spk_link_parse_beacon(const char* msg, int* port, char* kind, size_t kn, char* name, size_t nn) {
    char b[SPK_LINK_LINE_MAX];
    snprintf(b, sizeof(b), "%s", msg);
    char* f[6];
    int k = spk_link_split(b, f, 6);
    if (k < 5 || strcmp(f[0], "SPKLINK") || atoi(f[1]) != SPK_LINK_VERSION) return false;
    int p = atoi(f[2]);
    if (p <= 0 || p > 65535) return false;
    if (port) *port = p;
    if (kind) snprintf(kind, kn, "%s", f[3]);
    if (name) spk_link_field(name, nn, f[4]);
    return true;
}
