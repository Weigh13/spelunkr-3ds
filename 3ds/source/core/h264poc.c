#include "h264poc.h"
#include <string.h>

typedef struct { uint8_t b[96]; uint32_t n, bit; } Rb;

// Copies up to sizeof(b) bytes of RBSP (emulation-prevention bytes removed),
// skipping the 1-byte NAL header.
static void rb_init(Rb* r, const uint8_t* nal, uint32_t len) {
    uint32_t zeros = 0;
    r->n = 0; r->bit = 0;
    for (uint32_t i = 1; i < len && r->n < sizeof(r->b); i++) {
        if (zeros >= 2 && nal[i] == 3) { zeros = 0; continue; }
        zeros = nal[i] == 0 ? zeros + 1 : 0;
        r->b[r->n++] = nal[i];
    }
}
static uint32_t u(Rb* r, int n) {
    uint32_t v = 0;
    while (n--) {
        uint32_t byte = r->bit >> 3;
        v = (v << 1) | (byte < r->n ? (r->b[byte] >> (7 - (r->bit & 7))) & 1u : 0u);
        r->bit++;
    }
    return v;
}
static uint32_t ue(Rb* r) {
    int z = 0;
    while (z < 31 && u(r, 1) == 0) z++;
    return z ? ((1u << z) - 1 + u(r, z)) : 0;
}
static int32_t se(Rb* r) { uint32_t k = ue(r); return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2); }

int h264_params_sps(H264Params* p, const uint8_t* nal, uint32_t len) {
    Rb r;
    rb_init(&r, nal, len);
    uint32_t profile = u(&r, 8);
    u(&r, 16);
    ue(&r);
    p->separate_colour_plane = 0;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 ||
        profile == 83 || profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        uint32_t chroma = ue(&r);
        if (chroma == 3) p->separate_colour_plane = u(&r, 1);
        ue(&r); ue(&r); u(&r, 1);
        if (u(&r, 1))
            for (int i = 0; i < (chroma != 3 ? 8 : 12); i++)
                if (u(&r, 1)) {
                    int size = i < 6 ? 16 : 64, last = 8, next = 8;
                    for (int j = 0; j < size; j++) { if (next) next = (last + se(&r) + 256) % 256; last = next ? next : last; }
                }
    }
    p->log2_max_frame_num = ue(&r) + 4;
    p->poc_type = ue(&r);
    p->log2_max_poc_lsb = 0;
    if (p->poc_type == 0) p->log2_max_poc_lsb = ue(&r) + 4;
    else if (p->poc_type == 1) {
        u(&r, 1); se(&r); se(&r);
        uint32_t c = ue(&r);
        for (uint32_t i = 0; i < c && i < 256; i++) se(&r);
    }
    ue(&r); u(&r, 1);
    ue(&r); ue(&r);
    p->frame_mbs_only = u(&r, 1);
    p->have_sps = p->log2_max_frame_num <= 16 && p->log2_max_poc_lsb <= 16;
    return p->have_sps ? 0 : -1;
}

int h264_params_pps(H264Params* p, const uint8_t* nal, uint32_t len) {
    Rb r;
    rb_init(&r, nal, len);
    ue(&r); ue(&r);
    u(&r, 1);                                         // entropy_coding_mode
    p->bottom_field_pic_order = u(&r, 1);
    p->have_pps = 1;
    return 0;
}

int h264_slice_poc(const H264Params* p, H264PocState* st, const uint8_t* nal, uint32_t len,
                   int32_t* poc, int* is_idr) {
    if (!p->have_sps || len < 2) return -1;
    uint8_t type = nal[0] & 0x1f, ref_idc = (nal[0] >> 5) & 3;
    *is_idr = type == 5;
    if (p->poc_type != 0) return -1;
    Rb r;
    rb_init(&r, nal, len);
    ue(&r); ue(&r); ue(&r);                           // first_mb, slice_type, pps_id
    if (p->separate_colour_plane) u(&r, 2);
    u(&r, (int)p->log2_max_frame_num);
    if (!p->frame_mbs_only && u(&r, 1)) u(&r, 1);     // field_pic_flag, bottom_field_flag
    if (type == 5) ue(&r);                            // idr_pic_id
    int32_t lsb = (int32_t)u(&r, (int)p->log2_max_poc_lsb);
    int32_t max = 1 << p->log2_max_poc_lsb;
    if (type == 5) { st->prev_msb = 0; st->prev_lsb = 0; }
    int32_t msb;
    if (lsb < st->prev_lsb && st->prev_lsb - lsb >= max / 2) msb = st->prev_msb + max;
    else if (lsb > st->prev_lsb && lsb - st->prev_lsb > max / 2) msb = st->prev_msb - max;
    else msb = st->prev_msb;
    *poc = msb + lsb;
    if (ref_idc) { st->prev_msb = msb; st->prev_lsb = lsb; }
    return 0;
}

int h264_slice_is_intra(const uint8_t* nal, uint32_t len) {
    if (len < 2) return 0;
    if ((nal[0] & 0x1f) == 5) return 1;            // IDR
    Rb r;
    rb_init(&r, nal, len);
    ue(&r);                                         // first_mb_in_slice
    uint32_t t = ue(&r) % 5;                        // slice_type (5..9 = same as 0..4)
    return t == 2 || t == 4;                        // I or SI
}
