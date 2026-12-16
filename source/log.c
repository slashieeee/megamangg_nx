#include "log.h"
#include <stdio.h>
#include <switch.h>
#include <unistd.h>

static FILE *g_log_fp = NULL;
static Mutex g_log_mtx;
static bool g_log_inited = false;

void mm_log_init(const char *path) {
    if (!g_log_inited) {
        mutexInit(&g_log_mtx);
        g_log_inited = true;
    }
    mutexLock(&g_log_mtx);
    if (g_log_fp) {
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    g_log_fp = fopen(path, "w");
    if (g_log_fp) {
        fprintf(g_log_fp, "=== megamangg_nx log started ===\n");
        fflush(g_log_fp);
    }
    mutexUnlock(&g_log_mtx);
}

void mm_log_close(void) {
    if (!g_log_inited) return;
    mutexLock(&g_log_mtx);
    if (g_log_fp) {
        fprintf(g_log_fp, "=== megamangg_nx log closed ===\n");
        fflush(g_log_fp);
        fclose(g_log_fp);
        g_log_fp = NULL;
    }
    mutexUnlock(&g_log_mtx);
}

void mm_vlog(const char *fmt, va_list ap) {
    if (!g_log_inited) return;
    mutexLock(&g_log_mtx);
    if (g_log_fp) {
        vfprintf(g_log_fp, fmt, ap);
        fputc('\n', g_log_fp);
        fflush(g_log_fp);
        fsync(fileno(g_log_fp));
    }
    mutexUnlock(&g_log_mtx);
}

void mm_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    mm_vlog(fmt, ap);
    va_end(ap);
}
