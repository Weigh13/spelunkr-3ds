#pragma once
#include <3ds.h>
#include <stdbool.h>

// Plain-HTTP client for talking to the companion server on the LAN.
// (No TLS needed: the server does all the HTTPS work.)

bool net_init(void);
void net_exit(void);

// Connects to host:port. Returns a socket or -1.
int net_connect(const char* host, int port);

// GET or POST; body may be NULL. On success returns the HTTP body length and
// sets *out to a malloc'd, NUL-terminated buffer the caller frees. -1 on error.
int net_request(const char* host, int port, const char* method, const char* path,
                const char* body, char** out);

// Opens a long-lived GET and consumes the response headers. Returns the
// socket positioned at the start of the body, or -1. Gives up early if
// *cancel becomes true (used when the user surfs away mid-connect).
int net_open_stream(const char* host, int port, const char* path, volatile int* cancel);

// Reads exactly len bytes, waiting at most timeout_ms between chunks and
// giving up early if *cancel becomes true. Returns true on success.
bool net_read_full(int sock, void* buf, size_t len, int timeout_ms, volatile int* cancel);

void net_close(int sock);
