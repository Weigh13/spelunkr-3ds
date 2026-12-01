// Minimal PNG writer: 8-bit RGB, one IDAT, zlib from the toolchain (-lz).
// Header-only and portable so it's tested on a PC.
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static void png_put32(uint8_t* b, uint32_t v) { b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v; }

static int png_chunk(FILE* f, const char* type, const uint8_t* data, uint32_t len) {
    uint8_t h[8];
    png_put32(h, len);
    memcpy(h + 4, type, 4);
    uLong crc = crc32(0L, (const Bytef*)type, 4);
    if (len) crc = crc32(crc, data, len);
    uint8_t c[4];
    png_put32(c, (uint32_t)crc);
    return fwrite(h, 1, 8, f) == 8 && (!len || fwrite(data, 1, len, f) == len) && fwrite(c, 1, 4, f) == 4;
}

// Compresses rgb (w*h*3 bytes, top row first) into a PNG held in memory.
// Returns a malloc'd buffer of *out_len bytes (zlib data only, for png_write_file), or NULL.
static uint8_t* png_deflate(const uint8_t* rgb, int w, int h, int level, uLongf* out_len) {
    size_t row = (size_t)w * 3, raw_len = (row + 1) * (size_t)h;
    uint8_t* raw = malloc(raw_len);
    if (!raw) return NULL;
    for (int y = 0; y < h; y++) {
        raw[y * (row + 1)] = 0;                                   // filter: none
        memcpy(raw + y * (row + 1) + 1, rgb + y * row, row);
    }
    uLongf cap = compressBound((uLong)raw_len);
    uint8_t* z = malloc(cap);
    if (z && compress2(z, &cap, raw, (uLong)raw_len, level) != Z_OK) { free(z); z = NULL; }
    free(raw);
    if (z) *out_len = cap;
    return z;
}

// Writes the PNG file around already-compressed image data. 1 on success.
static int png_write_file(FILE* f, int w, int h, const uint8_t* z, uLongf zlen) {
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    uint8_t ihdr[13];
    png_put32(ihdr, (uint32_t)w); png_put32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;   // 8-bit, RGB, deflate, no filter set, no interlace
    return fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13) && png_chunk(f, "IDAT", z, (uint32_t)zlen) &&
           png_chunk(f, "IEND", NULL, 0);
}
