// Minimal HTTPS client (libcurl). Same code on PC and 3DS (devkitPro portlibs:
// 3ds-curl + 3ds-mbedtls). One Http per thread; connections are kept alive.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct Http Http;

// ca_path: PEM bundle (e.g. "romfs:/cacert.pem"), or NULL for the system default.
Http* http_new(const char* ca_path);
void  http_free(Http* h);

// GET a whole body (follows redirects). *body is malloc'd and NUL-terminated.
// Returns HTTP status (200..299 on success) or -1. max_bytes caps the download.
int http_get(Http* h, const char* url, char** body, size_t* len, size_t max_bytes);

// POST a body (e.g. JSON) with extra header lines ("Name: value", NULL-terminated
// list). Returns HTTP status or -1. The response body is discarded.
int http_post(Http* h, const char* url, const char* const* headers, const char* body);
// Same, but returns the response body (malloc'd, NUL-terminated) in *resp.
int http_post_body(Http* h, const char* url, const char* const* headers, const char* body, char** resp, size_t max_bytes);

extern volatile uint64_t http_total_bytes;
void http_reset(Http* h);                   // drop open connections (after Wi-Fi comes back)
extern volatile int http_net_epoch;         // bumped when Wi-Fi returns

// One range split across up to 4 connections at once (hs[0..n-1]); hs[i] may
// be NULL past the ones you have.
int http_range_par(Http** hs, int n, const char* url, uint64_t off, void* buf, uint32_t len);
// Start connecting hs[1..n-1] to url in the background (finished by the next big read).
void http_warm_begin(Http** hs, int n, const char* url);

// Several ranges in one request; their bytes land in `out` back to back, in order.
// Returns the total length, or -1 (also if the server won't do multi-range).
int http_range_multi(Http* h, const char* url, int n, const uint64_t* off, const uint32_t* len, uint8_t* out);   // all bytes received so far (live download meter)

// Same range read split across two clients in parallel (b may be NULL = one).
int http_range_dual(Http* a, Http* b, const char* url, uint64_t off, void* buf, uint32_t len);

// GET bytes [off, off+len). Returns bytes received (may be short at EOF) or -1.
int http_range(Http* h, const char* url, uint64_t off, void* buf, uint32_t len);

// Follows redirects with a 1-byte range request and returns the final URL,
// so later range requests hit the storage server directly (one keep-alive).
int http_resolve(Http* h, const char* url, char* out, size_t out_len);

// Server time from the most recent response's Date header (Unix ms), or 0.
// The 3DS clock is often wrong; the schedule needs real time.
int64_t http_server_time_ms(const Http* h);

const char* http_error(const Http* h);

// Any transfer in progress aborts promptly once *flag becomes nonzero
// (so switching channels never waits on a slow download).
void http_set_cancel(Http* h, volatile int* flag);
// Optional: share DNS answers and TLS sessions across every Http (lock/unlock get a
// curl_lock_data number, 0-7). Call once at start-up; the 3DS app doesn't use it.
void http_enable_share(void (*lock)(int data), void (*unlock)(int data));
