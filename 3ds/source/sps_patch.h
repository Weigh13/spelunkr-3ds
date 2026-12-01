// Rewrites an H.264 SPS so the decoder doesn't hold back more frames than the
// stream needs (header-only).
//
// When an SPS has no VUI "bitstream restriction", a decoder must assume the
// largest picture buffer the level allows (16 frames on small SD tapes) and
// holds that many frames before giving one out. The 3DS decoder does exactly
// that (hold-back 16 on CH 204's Oakley Tapes, 14 on CH 34's Nicktoons, 3-4 on
// tapes whose SPS has the restriction), and the frames still held at each
// keyframe never come out: ~14 of every 60 frames went missing, seen as
// stutter. sps_patch() adds (or rewrites) the restriction with
// max_dec_frame_buffering = the stream's own reference-frame count.
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct { const uint8_t* p; uint32_t n, pos; int err; } SpsR;   // bit reader (RBSP)
typedef struct { uint8_t* p; uint32_t cap, pos; int err; } SpsW;        // bit writer (RBSP)

static uint32_t spsr_u(SpsR* r, int bits) {
    uint32_t v = 0;
    while (bits--) {
        if (r->pos >= r->n * 8) { r->err = 1; return 0; }
        v = (v << 1) | ((r->p[r->pos >> 3] >> (7 - (r->pos & 7))) & 1);
        r->pos++;
    }
    return v;
}
static uint32_t spsr_ue(SpsR* r) {
    int z = 0;
    while (!spsr_u(r, 1)) { if (r->err || ++z > 31) { r->err = 1; return 0; } }
    return z ? ((1u << z) - 1 + spsr_u(r, z)) : 0;
}
static void spsw_u(SpsW* w, uint32_t v, int bits) {
    while (bits--) {
        if (w->pos >= w->cap * 8) { w->err = 1; return; }
        uint8_t* b = &w->p[w->pos >> 3];
        if (!(w->pos & 7)) *b = 0;
        *b |= (uint8_t)(((v >> bits) & 1) << (7 - (w->pos & 7)));
        w->pos++;
    }
}
static void spsw_ue(SpsW* w, uint32_t v) {
    uint32_t x = v + 1; int len = 0;
    for (uint32_t t = x; t; t >>= 1) len++;
    spsw_u(w, 0, len - 1);
    spsw_u(w, x, len);
}
static void spsr_hrd(SpsR* r) {
    uint32_t cnt = spsr_ue(r) + 1;
    spsr_u(r, 4); spsr_u(r, 4);
    for (uint32_t i = 0; i < cnt && !r->err && i < 32; i++) { spsr_ue(r); spsr_ue(r); spsr_u(r, 1); }
    spsr_u(r, 5); spsr_u(r, 5); spsr_u(r, 5); spsr_u(r, 5);
}

typedef struct {
    int had_vui, had_restriction;          // what the SPS had
    uint32_t old_dpb, old_reorder;         // its old values (when it had them)
    uint32_t num_ref, new_dpb, new_reorder;
} SpsPatchInfo;

// in: one SPS NAL unit in Annex-B form (00 00 01 or 00 00 00 01 start code).
// out: the rewritten unit (same start code), at most out_cap bytes.
// Returns the new length, or 0 if nothing was changed (unsupported, or the SPS
// already asks for few enough frames: then feed the original).
static uint32_t sps_patch(const uint8_t* in, uint32_t len, uint8_t* out, uint32_t out_cap, SpsPatchInfo* info) {
    memset(info, 0, sizeof(*info));
    uint32_t sc = (len > 4 && !in[0] && !in[1] && in[2] == 1) ? 3 : (len > 5 && !in[0] && !in[1] && !in[2] && in[3] == 1) ? 4 : 0;
    if (!sc || (in[sc] & 0x1f) != 7 || len > 1024) return 0;
    // RBSP: drop the emulation-prevention bytes (00 00 03 -> 00 00).
    uint8_t rb[1024]; uint32_t rn = 0, zeros = 0;
    for (uint32_t i = sc + 1; i < len; i++) {
        if (zeros >= 2 && in[i] == 3) { zeros = 0; continue; }
        zeros = in[i] ? 0 : zeros + 1;
        rb[rn++] = in[i];
    }
    SpsR r = { rb, rn, 0, 0 };
    uint32_t profile = spsr_u(&r, 8);
    spsr_u(&r, 16);                                  // constraint flags + level
    spsr_ue(&r);                                     // sps id
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        if (spsr_ue(&r) == 3) spsr_u(&r, 1);
        spsr_ue(&r); spsr_ue(&r); spsr_u(&r, 1);
        if (spsr_u(&r, 1)) return 0;                 // scaling matrices: not handled (rare)
    }
    spsr_ue(&r);                                     // log2_max_frame_num
    uint32_t poc_type = spsr_ue(&r);
    if (poc_type == 0) spsr_ue(&r);
    else if (poc_type == 1) {
        spsr_u(&r, 1); spsr_ue(&r); spsr_ue(&r);     // (se(v) reads like ue(v) for skipping)
        uint32_t n = spsr_ue(&r);
        if (n > 255) return 0;
        for (uint32_t i = 0; i < n; i++) spsr_ue(&r);
    }
    info->num_ref = spsr_ue(&r);
    spsr_u(&r, 1); spsr_ue(&r); spsr_ue(&r);
    if (!spsr_u(&r, 1)) spsr_u(&r, 1);               // frame_mbs_only, mb_adaptive
    spsr_u(&r, 1);                                   // direct_8x8
    if (spsr_u(&r, 1)) { spsr_ue(&r); spsr_ue(&r); spsr_ue(&r); spsr_ue(&r); }
    uint32_t cut = r.pos;                            // the VUI flag: rewrite from here
    info->had_vui = spsr_u(&r, 1);
    if (r.err) return 0;
    uint32_t keep_vui_bits = 0;                      // VUI fields to copy before the restriction flag
    if (info->had_vui) {
        uint32_t v0 = r.pos;
        if (spsr_u(&r, 1) && spsr_u(&r, 8) == 255) spsr_u(&r, 32);        // aspect ratio
        if (spsr_u(&r, 1)) spsr_u(&r, 1);                                  // overscan
        if (spsr_u(&r, 1)) { spsr_u(&r, 4); if (spsr_u(&r, 1)) spsr_u(&r, 24); }   // video signal
        if (spsr_u(&r, 1)) { spsr_ue(&r); spsr_ue(&r); }                   // chroma location
        if (spsr_u(&r, 1)) { spsr_u(&r, 32); spsr_u(&r, 32); spsr_u(&r, 1); }      // timing
        int nal_hrd = spsr_u(&r, 1); if (nal_hrd) spsr_hrd(&r);
        int vcl_hrd = spsr_u(&r, 1); if (vcl_hrd) spsr_hrd(&r);
        if (nal_hrd || vcl_hrd) spsr_u(&r, 1);                             // low_delay
        spsr_u(&r, 1);                                                     // pic_struct
        keep_vui_bits = r.pos - v0;
        info->had_restriction = spsr_u(&r, 1);
        if (info->had_restriction) {
            spsr_u(&r, 1); spsr_ue(&r); spsr_ue(&r); spsr_ue(&r); spsr_ue(&r);
            info->old_reorder = spsr_ue(&r);
            info->old_dpb = spsr_ue(&r);
        }
        if (r.err) return 0;
    }
    // New values: reorder as before (2 if unknown and not Baseline, which has no
    // B-frames), and a picture buffer just big enough for the references.
    info->new_reorder = info->had_restriction ? info->old_reorder : (profile == 66 ? 0 : 2);
    info->new_dpb = info->num_ref > info->new_reorder ? info->num_ref : info->new_reorder;
    if (info->new_dpb < 1) info->new_dpb = 1;
    if (info->new_dpb > 16) info->new_dpb = 16;
#ifndef SPS_PATCH_FORCE   // (host tests rewrite every SPS)
    if (info->had_restriction && info->old_dpb <= info->new_dpb) return 0;  // already small enough
#endif
    // Write: the original bits up to the VUI flag, the VUI, the restriction, trailing bits.
    uint8_t wb[1100];
    SpsW w = { wb, sizeof(wb), 0, 0 };
    SpsR c = { rb, rn, 0, 0 };
    for (uint32_t i = 0; i < cut; i++) spsw_u(&w, spsr_u(&c, 1), 1);
    spsw_u(&w, 1, 1);                                // vui_parameters_present
    if (info->had_vui) { spsr_u(&c, 1); for (uint32_t i = 0; i < keep_vui_bits; i++) spsw_u(&w, spsr_u(&c, 1), 1); }
    else spsw_u(&w, 0, 8);                           // no aspect/overscan/signal/chroma/timing/hrd/hrd/pic_struct
    spsw_u(&w, 1, 1);                                // bitstream_restriction
    spsw_u(&w, 1, 1);                                // motion vectors over picture boundaries
    spsw_ue(&w, 2); spsw_ue(&w, 1); spsw_ue(&w, 16); spsw_ue(&w, 16);   // (the usual defaults)
    spsw_ue(&w, info->new_reorder);
    spsw_ue(&w, info->new_dpb);
    spsw_u(&w, 1, 1);                                // rbsp stop bit
    while (w.pos & 7) spsw_u(&w, 0, 1);
    if (w.err || c.err) return 0;
    // Back to a NAL unit: start code, header byte, emulation prevention.
    uint32_t on = 0, wn = w.pos / 8;
    if (out_cap < sc + 1 + wn * 3 / 2 + 4) return 0;
    memcpy(out, in, sc + 1); on = sc + 1;
    zeros = 0;
    for (uint32_t i = 0; i < wn; i++) {
        if (zeros >= 2 && wb[i] <= 3) { out[on++] = 3; zeros = 0; }
        out[on++] = wb[i];
        zeros = wb[i] ? 0 : zeros + 1;
    }
    return on;
}
