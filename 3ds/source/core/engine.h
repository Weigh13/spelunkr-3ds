// Runs the app's JavaScript glue (romfs/glue.js) inside QuickJS: spelunkr data parsing, chat, reactions.
#pragma once
#include <stdbool.h>

typedef struct Engine Engine;

Engine* engine_create(const char* engine_js, const char* glue_js);

// Calls a global JS function. fmt describes the arguments: 's' = const char*,
// 'd' = double. Returns the result converted to a string (malloc'd; caller
// frees), or NULL on a JS exception (see engine_error).
char* engine_call(Engine* e, const char* fn, const char* fmt, ...);

void engine_gc(Engine* e);
// Long-running JS (parsing a big schedule) aborts once *flag becomes nonzero.
void engine_set_interrupt(Engine* e, volatile int* flag);
const char* engine_error(Engine* e);
int engine_failed(Engine* e);           // nonzero if creation or the last call failed
void engine_destroy(Engine* e);
