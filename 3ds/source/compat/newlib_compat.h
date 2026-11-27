// Force-included when building QuickJS/faad2 for the 3DS (devkitARM newlib).
#pragma once
#define _GNU_SOURCE 1
#include <inttypes.h>
#include <stdint.h>
#include <time.h>
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC CLOCK_REALTIME   /* newlib only exposes it with _POSIX_MONOTONIC_CLOCK */
#endif
#ifndef PRId64
#define PRId64 "lld"
#endif
#ifndef PRIu64
#define PRIu64 "llu"
#endif
#ifndef PRIx64
#define PRIx64 "llx"
#endif
