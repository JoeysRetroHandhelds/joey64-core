#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "armlet.h"

static void (*g_cb)(void *ctx, int level, const char *msg);
static void *g_ctx;

#ifdef JOEY64_ARMLET
/* Joey64: the core's own log (api/callbacks.c DebugMessage -> the frontend's log callback -> logcat). It takes 512 bytes per message,
 * so a report of several lines (a verify mismatch lists its differences one per line) goes as one message per line. */
void DebugMessage(int level, const char *message, ...);
static void core_log(int level, const char *msg)
{
    int first = 1;
    while (*msg) {
        const char *nl = strchr(msg, '\n');
        size_t n = nl ? (size_t)(nl - msg) : strlen(msg);
        if (n)
            DebugMessage(level, "%s%.*s", first ? "" : "arMLEt: | ", (int)(n > 480 ? 480 : n), msg);    /* (continuation lines keep the tag, for grep) */
        first = 0;
        if (!nl)
            break;
        msg = nl + 1;
    }
}
#endif

/* ARMLET_LOGFILE=<path>: messages up to INFO also appended there and flushed, as stdout of a killed run loses its tail */
static void emit(int level, const char *msg)
{
    static FILE *lf;
    static int lf_tried;
    if (!lf_tried) {
        const char *p = getenv("ARMLET_LOGFILE");
        if (p && *p)
            lf = fopen(p, "a");
        lf_tried = 1;
    }
    if (lf && level <= M64MSG_INFO) {
        fprintf(lf, "%d %s\n", level, msg);
        fflush(lf);
    }
#ifdef JOEY64_ARMLET
    core_log(level, msg);
#endif
    if (g_cb)
        g_cb(g_ctx, level, msg);
}

void armlet_log_set(void (*cb)(void *, int, const char *), void *ctx)
{
    g_cb = cb;
    g_ctx = ctx;
}

void armlet_vlog_raw(int level, const char *fmt, va_list ap)
{
    char buf[4096];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    emit(level, buf);
}

void armlet_log(int level, const char *fmt, ...)
{
    char buf[4096];
    int n = snprintf(buf, sizeof(buf), "arMLEt: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof(buf) - n, fmt, ap);
    va_end(ap);
    emit(level, buf);
}
