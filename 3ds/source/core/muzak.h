// Waiting-room music: procedural, three styles, with a drifting TV-static layer.
#pragma once
#include <stdint.h>
enum { MUZAK_JAZZ = 0, MUZAK_CHIPTUNE = 1, MUZAK_ELEVATOR = 2, MUZAK_STYLES = 3 };
void muzak_reset(unsigned seed);
void muzak_set_level(float level);           // overall 0..1 (default 0.5)
void muzak_set_style(int style);             // switches at the next bar
void muzak_set_static(float amount);         // TV-static layer 0..1 (0 = off)
void muzak_set_music(float amount);          // music layer 0..1, eased (0 = static only)
void muzak_render(int16_t* out, int n);      // mono, 22050 Hz, continuous between calls
const char* muzak_style_name(int style);
