// Lazy MP4 reader for streaming archive.org tapes over HTTP range requests.
//
// A 6-hour tape has a ~25 MB index (moov). Instead of downloading it, this
// reader walks box headers and fetches only the slices of the sample tables
// needed to start playback at a given time, then reads samples on demand.
// Portable C99: no 3DS dependencies, so it's unit-tested on a PC.
#pragma once
#include <stdint.h>
#include <stddef.h>

// Read exactly len bytes at absolute offset off. Return len on success, -1 on error.
typedef int (*mp4_read_fn)(void* ctx, uint64_t off, void* buf, uint32_t len);
// Optional: n ranges in one request, bytes back to back in `out`; total or -1.
typedef int (*mp4_readv_fn)(void* ctx, int n, const uint64_t* off, const uint32_t* len, uint8_t* out);

typedef struct Mp4 Mp4;

typedef struct {
    int      track;     // 0 = video, 1 = audio
    uint32_t index;     // sample number within its track (0-based)
    uint64_t offset;    // byte offset in file
    uint32_t size;
    double   time;      // decode time in seconds
    int      keyframe;
} Mp4Sample;

typedef struct {
    int      has_video, has_audio;
    uint16_t width, height;     // display size (track header)
    uint16_t coded_width, coded_height;   // real picture size from the H.264 SPS (after cropping); 0 if unknown
    uint8_t  h264_profile, h264_chroma, h264_bitdepth, h264_progressive;   // from the SPS (0 if unknown)
    double   fps;               // nominal video frame rate (from stts)
    double   duration;          // seconds
    const uint8_t* sps; uint32_t sps_len;   // first SPS / PPS from avcC
    const uint8_t* pps; uint32_t pps_len;
    int      nal_length_size;   // usually 4
    uint32_t video_fourcc;      // 'avc1' etc.
    uint32_t audio_fourcc;      // 'mp4a' etc.
    uint8_t  audio_oti;         // MPEG-4 objectTypeIndication: 0x40 = AAC, 0x69/0x6B = MP3
    const uint8_t* asc; uint32_t asc_len;   // AAC AudioSpecificConfig
    uint32_t sample_rate;
    uint16_t channels;
} Mp4Info;

typedef struct {
    uint32_t requests;          // range requests issued
    uint64_t bytes;             // bytes fetched
} Mp4Stats;

Mp4* mp4_open(mp4_read_fn read, void* ctx);
// Told the tape's index (moov) size as soon as its box header is read, before the
// index itself downloads (a long tape's can be several MB). NULL = no hook.
void mp4_set_index_hook(void (*hook)(void* user, uint64_t bytes), void* user);
const Mp4Info* mp4_info(const Mp4* m);

// Positions both tracks for playback starting at time t (seconds).
// Video starts at the keyframe at or before t (written to *video_start);
// audio starts exactly at t. Returns 0 on success.
int mp4_seek(Mp4* m, double t, double* video_start);

// Next sample across both tracks in decode-time order. 1 = got one, 0 = end, -1 = error.
int mp4_next(Mp4* m, Mp4Sample* s);

// Reads a sample's bytes into buf (at least s->size bytes). Returns 0 on success.
int mp4_read_sample(Mp4* m, const Mp4Sample* s, uint8_t* buf);
// Slideshow reading: only the samples asked for (keyframes) and whole audio
// chunks - a fraction of the bytes for a tape the server can't send fast enough.
void mp4_set_sparse(Mp4* m, int on);
void mp4_set_window(Mp4* m, uint32_t bytes);   // biggest read (1-3 MB); call right after opening
void mp4_set_readv(Mp4* m, mp4_readv_fn fn);
double mp4_video_rate(Mp4* m, uint32_t n, double fps);   // bytes/s the next n video frames need   // lets slideshow audio come in multi-range batches

const Mp4Stats* mp4_stats(const Mp4* m);
const char* mp4_error(const Mp4* m);
void mp4_close(Mp4* m);

// Real picture size (after cropping) from an H.264 SPS NAL unit. 0 on success.
int h264_sps_size(const uint8_t* sps, uint32_t len, uint16_t* w, uint16_t* h);
// Profile, chroma format (1 = 4:2:0), luma bit depth and progressive flag from an SPS.
int h264_sps_format(const uint8_t* sps, uint32_t len, uint8_t* profile, uint8_t* chroma, uint8_t* bitdepth, uint8_t* progressive);
