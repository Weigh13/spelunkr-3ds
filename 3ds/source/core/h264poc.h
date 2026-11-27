// Picture order (display order) of H.264 frames, read from slice headers.
// The 3DS hardware decoder hands frames back in *decode* order; streams with
// B-frames must be re-sorted by picture order count (POC) before display.
#pragma once
#include <stdint.h>

typedef struct {
    int      have_sps, have_pps;
    uint32_t log2_max_frame_num, poc_type, log2_max_poc_lsb;
    uint32_t frame_mbs_only, separate_colour_plane;
    uint32_t bottom_field_pic_order;          // from PPS
} H264Params;

typedef struct { int32_t prev_msb, prev_lsb; } H264PocState;

// Feed SPS (type 7) / PPS (type 8) NAL units (header byte included).
int h264_params_sps(H264Params* p, const uint8_t* nal, uint32_t len);
int h264_params_pps(H264Params* p, const uint8_t* nal, uint32_t len);

// POC of a slice NAL (type 1 or 5). Returns 0 on success, -1 if unknown
// (no params, or POC type other than 0 - those streams need no re-sorting).
// 1 if a slice NAL (type 1/5) is intra-coded (I or SI slice): decodable on its own.
int h264_slice_is_intra(const uint8_t* nal, uint32_t len);

int h264_slice_poc(const H264Params* p, H264PocState* st, const uint8_t* nal, uint32_t len,
                   int32_t* poc, int* is_idr);
