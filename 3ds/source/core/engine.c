#include "engine.h"
#include "quickjs.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Engine {
    JSRuntime* rt;
    JSContext* ctx;
    char err[256];
    volatile int* stop;
};

static int interrupt_cb(JSContext* ctx, void* opaque) {  // matches JSInterruptHandler
    (void)ctx;
    Engine* e = opaque;
    return e->stop && *e->stop;
}

static bool check(Engine* e, JSValue v) {
    if (!JS_IsException(v)) return true;
    JSValue ex = JS_GetException(e->ctx);
    const char* s = JS_ToCString(e->ctx, ex);
    snprintf(e->err, sizeof(e->err), "%s", s ? s : "unknown JS error");
    JS_FreeCString(e->ctx, s);
    JS_FreeValue(e->ctx, ex);
    return false;
}

static bool eval(Engine* e, const char* src, const char* name) {
    JSValue v = JS_Eval(e->ctx, src, strlen(src), name, JS_EVAL_TYPE_GLOBAL);
    bool ok = check(e, v);
    JS_FreeValue(e->ctx, v);
    return ok;
}

Engine* engine_create(const char* engine_js, const char* glue_js) {
    Engine* e = calloc(1, sizeof(Engine));
    if (!e) return NULL;
    e->rt = JS_NewRuntime();
    JS_SetMemoryLimit(e->rt, 64 * 1024 * 1024);
    JS_SetMaxStackSize(e->rt, 512 * 1024);
    e->ctx = JS_NewContext(e->rt);
    if (!e->ctx) { snprintf(e->err, sizeof(e->err), "QuickJS init failed"); return e; }
    if (eval(e, engine_js, "engine.js")) eval(e, glue_js, "glue.js");
    return e;
}

char* engine_call(Engine* e, const char* fn, const char* fmt, ...) {
    JSValue argv[8];
    int argc = 0;
    va_list ap;
    va_start(ap, fmt);
    for (const char* f = fmt; *f && argc < 8; f++) {
        if (*f == 's') argv[argc++] = JS_NewString(e->ctx, va_arg(ap, const char*));
        else if (*f == 'd') argv[argc++] = JS_NewFloat64(e->ctx, va_arg(ap, double));
    }
    va_end(ap);
    JSValue g = JS_GetGlobalObject(e->ctx);
    JSValue func = JS_GetPropertyStr(e->ctx, g, fn);
    JSValue r = JS_Call(e->ctx, func, g, argc, argv);
    char* out = NULL;
    if (check(e, r)) {
        const char* s = JS_ToCString(e->ctx, r);
        if (s) out = strdup(s);
        JS_FreeCString(e->ctx, s);
    }
    JS_FreeValue(e->ctx, r);
    JS_FreeValue(e->ctx, func);
    JS_FreeValue(e->ctx, g);
    for (int i = 0; i < argc; i++) JS_FreeValue(e->ctx, argv[i]);
    return out;
}

void engine_gc(Engine* e) { JS_RunGC(e->rt); }
void engine_set_interrupt(Engine* e, volatile int* flag) {
    e->stop = flag;
    JS_SetInterruptHandler(e->rt, interrupt_cb, e);
}
const char* engine_error(Engine* e) { return e->err[0] ? e->err : "unknown error"; }
int engine_failed(Engine* e) { return !e || e->err[0] != 0; }

void engine_destroy(Engine* e) {
    if (!e) return;
    if (e->ctx) JS_FreeContext(e->ctx);
    if (e->rt) JS_FreeRuntime(e->rt);
    free(e);
}
