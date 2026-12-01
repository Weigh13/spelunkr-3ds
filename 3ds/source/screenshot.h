// Screenshots: both screens into one PNG (400x480, top screen above the bottom
// one), saved to sdmc:/3ds/spelunkr3ds/screenshots/ on the background writer.
#pragma once
#include <stdbool.h>
#include <stddef.h>

// Grabs both screens now (call right after a vblank, so the last frame is complete)
// and hands the PNG to the background writer. false if a screenshot is still saving.
bool shot_take(void);
// True once each time a save has finished, with a short message for the viewer.
bool shot_poll(char* msg, size_t n);
