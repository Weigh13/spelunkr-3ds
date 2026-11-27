// Tiny append-only log (SD card on 3DS) so field problems can be diagnosed.
// Also remembers the latest line for on-screen status.
#pragma once
void log_open(const char* path);
// One file per session under dir, named <stamp>_<console_id>_<build>.txt; keeps the newest few.
void log_open_session(const char* dir, const char* stamp, const char* console_id, const char* build);
const char* log_path(void);       // NULL = no file, status only
// Millisecond clock for timestamps (osGetTime on 3DS; clock() doesn't tick there).
void log_set_clock(long long (*now_ms)(void));
void log_printf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
const char* log_last(void);            // latest message (for the UI)
// Recent lines kept in memory for the in-app LOG tab (0 = oldest).
int log_line_count(void);
const char* log_line(int i);
void log_close(void);
void log_set_async(int on);   // 1: lines queue in memory; log_pump() writes them (from a background thread)
void log_pump(void);
void log_set_lock(void (*lock)(void), void (*unlock)(void));   // the app's mutex (needed with async)
