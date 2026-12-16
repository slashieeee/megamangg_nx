#include "shims.h"
#include "log.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <errno.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <time.h>

static ApkArchive *g_apk = NULL;
static EGLDisplay g_host_dpy = EGL_NO_DISPLAY;
static EGLConfig g_host_cfg = NULL;
static EGLSurface g_host_surf = EGL_NO_SURFACE;

#define DUMMY_PBUFFER_SURFACE ((EGLSurface)(uintptr_t)0xBEEF0001ULL)
#define DUMMY_ASSET_MANAGER   ((void *)(uintptr_t)0xA55E7001ULL)

void shims_init(ApkArchive *apk, EGLDisplay host_dpy, EGLConfig host_cfg, EGLSurface host_surf) {
    g_apk = apk;
    g_host_dpy = host_dpy;
    g_host_cfg = host_cfg;
    g_host_surf = host_surf;
}

/* =========================================================================
 * 1. Bionic __sF + fmemopen + stdio shims
 *    Bionic ARM64 sizeof(FILE) == 152 (0x98):
 *      &__sF[0] = +0x000 (stdin)
 *      &__sF[1] = +0x098 (stdout)
 *      &__sF[2] = +0x130 (stderr)
 * ========================================================================= */
static uint8_t g_bionic_sF[3 * 152];

#define MEMFILE_MAGIC 0x4D454D46u

typedef struct {
    uint32_t magic;
    uint8_t *buf;
    size_t size;
    size_t pos;
    bool eof;
} MemFile;

static bool is_memfile(const void *p) {
    if (!p) return false;
    /* Check pointers outside __sF and real stdio */
    if ((const uint8_t *)p >= g_bionic_sF && (const uint8_t *)p < g_bionic_sF + sizeof(g_bionic_sF)) {
        return false;
    }
    if (p == stdin || p == stdout || p == stderr) return false;
    return ((const MemFile *)p)->magic == MEMFILE_MAGIC;
}

static FILE *translate_file(FILE *f) {
    if ((uint8_t *)f == g_bionic_sF + 0) return stdin;
    if ((uint8_t *)f == g_bionic_sF + 152) return stdout;
    if ((uint8_t *)f == g_bionic_sF + 304) return stderr;
    return f;
}

static FILE *shim_fmemopen(void *buf, size_t size, const char *mode) {
    (void)mode;
    MemFile *mf = (MemFile *)calloc(1, sizeof(MemFile));
    if (!mf) return NULL;
    mf->magic = MEMFILE_MAGIC;
    mf->buf = (uint8_t *)buf;
    mf->size = size;
    mf->pos = 0;
    mf->eof = false;
    return (FILE *)mf;
}

static FILE *shim_fopen(const char *path, const char *mode) {
    return fopen(path, mode);
}

static int shim_fclose(FILE *f) {
    if (!f) return 0;
    if (is_memfile(f)) {
        MemFile *mf = (MemFile *)f;
        mf->magic = 0;
        free(mf);
        return 0;
    }
    return fclose(translate_file(f));
}

static size_t shim_fread(void *ptr, size_t size, size_t nmemb, FILE *f) {
    if (is_memfile(f)) {
        MemFile *mf = (MemFile *)f;
        if (size == 0 || nmemb == 0) return 0;
        size_t avail = (mf->pos < mf->size) ? (mf->size - mf->pos) : 0;
        size_t max_items = avail / size;
        size_t to_read = nmemb < max_items ? nmemb : max_items;
        if (to_read > 0) {
            memcpy(ptr, mf->buf + mf->pos, to_read * size);
            mf->pos += to_read * size;
        }
        if (to_read < nmemb) mf->eof = true;
        return to_read;
    }
    return fread(ptr, size, nmemb, translate_file(f));
}

static size_t shim_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *f) {
    if (is_memfile(f)) {
        MemFile *mf = (MemFile *)f;
        if (size == 0 || nmemb == 0) return 0;
        size_t avail = (mf->pos < mf->size) ? (mf->size - mf->pos) : 0;
        size_t max_items = avail / size;
        size_t to_write = nmemb < max_items ? nmemb : max_items;
        if (to_write > 0 && mf->buf) {
            memcpy(mf->buf + mf->pos, ptr, to_write * size);
            mf->pos += to_write * size;
        }
        return to_write;
    }
    FILE *tf = translate_file(f);
    if (tf == stderr || tf == stdout) {
        size_t bytes = size * nmemb;
        if (bytes > 0) {
            mm_log("[libmegaman stdio] %.*s", (int)(bytes > 512 ? 512 : bytes), (const char *)ptr);
        }
        return nmemb;
    }
    return fwrite(ptr, size, nmemb, tf);
}

static int shim_fseek(FILE *f, long offset, int whence) {
    if (is_memfile(f)) {
        MemFile *mf = (MemFile *)f;
        int64_t target = 0;
        if (whence == SEEK_SET) target = offset;
        else if (whence == SEEK_CUR) target = (int64_t)mf->pos + offset;
        else if (whence == SEEK_END) target = (int64_t)mf->size + offset;
        else return -1;
        if (target < 0 || (uint64_t)target > mf->size) return -1;
        mf->pos = (size_t)target;
        mf->eof = false;
        return 0;
    }
    return fseek(translate_file(f), offset, whence);
}

static long shim_ftell(FILE *f) {
    if (is_memfile(f)) {
        return (long)((MemFile *)f)->pos;
    }
    return ftell(translate_file(f));
}

static int shim_feof(FILE *f) {
    if (is_memfile(f)) {
        return ((MemFile *)f)->eof ? 1 : 0;
    }
    return feof(translate_file(f));
}

static int shim_fflush(FILE *f) {
    if (!f || is_memfile(f)) return 0;
    return fflush(translate_file(f));
}

static int shim_fputc(int c, FILE *f) {
    if (is_memfile(f)) return c;
    FILE *tf = translate_file(f);
    if (tf == stderr || tf == stdout) return c;
    return fputc(c, tf);
}

static int shim_fputs(const char *s, FILE *f) {
    if (is_memfile(f)) return 0;
    FILE *tf = translate_file(f);
    if (tf == stderr || tf == stdout) {
        mm_log("[libmegaman] %s", s ? s : "(null)");
        return 0;
    }
    return fputs(s, tf);
}

static int shim_vfprintf(FILE *f, const char *fmt, va_list ap) {
    if (is_memfile(f)) return 0;
    FILE *tf = translate_file(f);
    if (tf == stderr || tf == stdout) {
        mm_vlog(fmt, ap);
        return 0;
    }
    return vfprintf(tf, fmt, ap);
}

static int shim_fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vasprintf(char **strp, const char *fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int len = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (len < 0) return -1;
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) return -1;
    vsnprintf(buf, (size_t)len + 1, fmt, ap);
    *strp = buf;
    return len;
}

/* =========================================================================
 * 2. Android NDK AAssetManager / AAsset shims (backed by ApkArchive)
 * ========================================================================= */
typedef struct {
    uint8_t *data;
    size_t size;
} ShimAsset;

static void *shim_AAssetManager_fromJava(void *env, void *mgr) {
    (void)env;
    (void)mgr;
    return DUMMY_ASSET_MANAGER;
}

static ShimAsset *shim_AAssetManager_open(void *mgr, const char *filename, int mode) {
    (void)mgr;
    (void)mode;
    if (!g_apk || !filename) return NULL;
    char full[512];
    snprintf(full, sizeof(full), "assets/%s", filename);

    uint8_t *data = NULL;
    size_t size = 0;
    if (!apk_read_entry(g_apk, full, &data, &size)) {
        mm_log("AAssetManager_open: NOT FOUND %s", full);
        return NULL;
    }
    ShimAsset *a = (ShimAsset *)malloc(sizeof(ShimAsset));
    if (!a) {
        free(data);
        return NULL;
    }
    a->data = data;
    a->size = size;
    mm_log("AAssetManager_open: loaded %s (%zu bytes)", full, size);
    return a;
}

static const void *shim_AAsset_getBuffer(ShimAsset *a) {
    return a ? a->data : NULL;
}

static off_t shim_AAsset_getLength(ShimAsset *a) {
    return a ? (off_t)a->size : 0;
}

static void shim_AAsset_close(ShimAsset *a) {
    if (!a) return;
    free(a->data);
    free(a);
}

/* AndroidBitmap stubs (only used by Wi-Fi preview bitmap) */
static int shim_AndroidBitmap_getInfo(void *env, void *jbitmap, void *info) {
    (void)env; (void)jbitmap; (void)info;
    return -1;
}
static int shim_AndroidBitmap_lockPixels(void *env, void *jbitmap, void **addrPtr) {
    (void)env; (void)jbitmap; (void)addrPtr;
    return -1;
}
static int shim_AndroidBitmap_unlockPixels(void *env, void *jbitmap) {
    (void)env; (void)jbitmap;
    return -1;
}

/* =========================================================================
 * 3. Android log / abort / cpu features / Linux syscall shims
 * ========================================================================= */
static int shim_android_log_print(int prio, const char *tag, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    mm_log("[android prio=%d %s] %s", prio, tag ? tag : "", buf);
    return 0;
}

static void shim_assert2(const char *file, int line, const char *func, const char *expr) {
    mm_log("ASSERT FAILED: %s:%d (%s): %s", file ? file : "?", line, func ? func : "?", expr ? expr : "?");
    mm_log_close();
    abort();
}

static void shim_android_set_abort_message(const char *msg) {
    mm_log("ABORT MESSAGE: %s", msg ? msg : "(null)");
}

static int shim_system_property_get(const char *name, char *value) {
    (void)name;
    if (value) value[0] = '\0';
    return 0;
}

static unsigned long shim_getauxval(unsigned long type) {
    /* Return 0 for AT_HWCAP / AT_HWCAP2 so compiler-rt does NOT enable
     * ARMv8.1 LSE atomics on Tegra X1 Cortex-A57 (ARMv8.0-A). */
    (void)type;
    return 0;
}

static int shim_dl_iterate_phdr(int (*cb)(void *, size_t, void *), void *data) {
    (void)cb; (void)data;
    return 0;
}

static long shim_syscall(long number, ...) {
    /* Called only by __cxa_guard_acquire (SYS_futex = 98 on aarch64) and libunwind.
     * Single-threaded execution means futex wake/wait can safely return 0. */
    (void)number;
    return 0;
}

static int shim_memfd_create(const char *name, unsigned int flags) {
    (void)name; (void)flags;
    errno = ENOSYS;
    return -1;
}

static int shim_getpid(void) {
    return 1;
}

static void shim_openlog(const char *ident, int option, int facility) {
    (void)ident; (void)option; (void)facility;
}

static void shim_syslog(int priority, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)priority;
    mm_vlog(fmt, ap);
    va_end(ap);
}

static void shim_closelog(void) {}

static int shim_cxa_atexit(void (*func)(void *), void *arg, void *dso_handle) {
    (void)func; (void)arg; (void)dso_handle;
    return 0;
}

static void shim_cxa_finalize(void *dso_handle) {
    (void)dso_handle;
}

static int shim_posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) {
        return EINVAL;
    }
    void *p = memalign(alignment, size ? size : alignment);
    if (!p) return ENOMEM;
    *memptr = p;
    return 0;
}

static int shim_register_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void), void *dso) {
    (void)prepare; (void)parent; (void)child; (void)dso;
    return 0;
}

/* =========================================================================
 * 4. Bionic-ABI-safe pthread shims
 *    Bionic ARM64 sizes: mutex=40B, cond=48B, rwlock=56B, once=4B, key=4B
 *    All static initializers in Bionic are zero-filled.
 * ========================================================================= */
#define BIONIC_MUTEX_MAGIC  0x4D545831u
#define BIONIC_COND_MAGIC   0x434E4431u
#define BIONIC_RWLOCK_MAGIC 0x52574C31u

typedef struct {
    Mutex mtx;
    uint32_t magic;
} BionicMutexShim;

typedef struct {
    CondVar cv;
    uint32_t magic;
} BionicCondShim;

typedef struct {
    RwLock rw;
    uint32_t magic;
} BionicRwLockShim;

static Mutex g_pthread_init_mtx;
static bool g_pthread_init_done = false;

static void ensure_pthread_init(void) {
    if (!g_pthread_init_done) {
        mutexInit(&g_pthread_init_mtx);
        g_pthread_init_done = true;
    }
}

static int shim_pthread_mutex_lock(void *m) {
    if (!m) return EINVAL;
    BionicMutexShim *s = (BionicMutexShim *)m;
    if (s->magic != BIONIC_MUTEX_MAGIC) {
        ensure_pthread_init();
        mutexLock(&g_pthread_init_mtx);
        if (s->magic != BIONIC_MUTEX_MAGIC) {
            mutexInit(&s->mtx);
            s->magic = BIONIC_MUTEX_MAGIC;
        }
        mutexUnlock(&g_pthread_init_mtx);
    }
    mutexLock(&s->mtx);
    return 0;
}

static int shim_pthread_mutex_unlock(void *m) {
    if (!m) return EINVAL;
    BionicMutexShim *s = (BionicMutexShim *)m;
    if (s->magic == BIONIC_MUTEX_MAGIC) {
        mutexUnlock(&s->mtx);
    }
    return 0;
}

static int shim_pthread_cond_wait(void *c, void *m) {
    if (!c || !m) return EINVAL;
    BionicCondShim *cs = (BionicCondShim *)c;
    BionicMutexShim *ms = (BionicMutexShim *)m;
    if (cs->magic != BIONIC_COND_MAGIC) {
        condvarInit(&cs->cv);
        cs->magic = BIONIC_COND_MAGIC;
    }
    condvarWait(&cs->cv, &ms->mtx);
    return 0;
}

static int shim_pthread_cond_broadcast(void *c) {
    if (!c) return EINVAL;
    BionicCondShim *cs = (BionicCondShim *)c;
    if (cs->magic == BIONIC_COND_MAGIC) {
        condvarWakeAll(&cs->cv);
    }
    return 0;
}

static void ensure_rwlock(BionicRwLockShim *s) {
    if (s->magic != BIONIC_RWLOCK_MAGIC) {
        ensure_pthread_init();
        mutexLock(&g_pthread_init_mtx);
        if (s->magic != BIONIC_RWLOCK_MAGIC) {
            rwlockInit(&s->rw);
            s->magic = BIONIC_RWLOCK_MAGIC;
        }
        mutexUnlock(&g_pthread_init_mtx);
    }
}

static int shim_pthread_rwlock_rdlock(void *rw) {
    if (!rw) return EINVAL;
    BionicRwLockShim *s = (BionicRwLockShim *)rw;
    ensure_rwlock(s);
    rwlockReadLock(&s->rw);
    return 0;
}

static int shim_pthread_rwlock_wrlock(void *rw) {
    if (!rw) return EINVAL;
    BionicRwLockShim *s = (BionicRwLockShim *)rw;
    ensure_rwlock(s);
    rwlockWriteLock(&s->rw);
    return 0;
}

static int shim_pthread_rwlock_unlock(void *rw) {
    if (!rw) return EINVAL;
    BionicRwLockShim *s = (BionicRwLockShim *)rw;
    if (s->magic == BIONIC_RWLOCK_MAGIC) {
        if (rwlockIsWriteLockHeldByCurrentThread(&s->rw)) {
            rwlockWriteUnlock(&s->rw);
        } else {
            rwlockReadUnlock(&s->rw);
        }
    }
    return 0;
}

static int shim_pthread_once(int32_t *once_control, void (*init_routine)(void)) {
    if (!once_control || !init_routine) return EINVAL;
    if (__atomic_load_n(once_control, __ATOMIC_ACQUIRE) == 2) return 0;
    ensure_pthread_init();
    mutexLock(&g_pthread_init_mtx);
    if (*once_control == 0) {
        *once_control = 1;
        mutexUnlock(&g_pthread_init_mtx);
        init_routine();
        __atomic_store_n(once_control, 2, __ATOMIC_RELEASE);
        return 0;
    }
    mutexUnlock(&g_pthread_init_mtx);
    return 0;
}

#define MAX_TLS_KEYS 64
static bool g_tls_used[MAX_TLS_KEYS];
static void *g_tls_vals[MAX_TLS_KEYS];

static int shim_pthread_key_create(int32_t *key, void (*dtor)(void *)) {
    (void)dtor;
    if (!key) return EINVAL;
    for (int i = 0; i < MAX_TLS_KEYS; ++i) {
        if (!g_tls_used[i]) {
            g_tls_used[i] = true;
            g_tls_vals[i] = NULL;
            *key = i;
            return 0;
        }
    }
    return EAGAIN;
}

static int shim_pthread_key_delete(int32_t key) {
    if (key < 0 || key >= MAX_TLS_KEYS) return EINVAL;
    g_tls_used[key] = false;
    g_tls_vals[key] = NULL;
    return 0;
}

static void *shim_pthread_getspecific(int32_t key) {
    if (key < 0 || key >= MAX_TLS_KEYS || !g_tls_used[key]) return NULL;
    return g_tls_vals[key];
}

static int shim_pthread_setspecific(int32_t key, const void *val) {
    if (key < 0 || key >= MAX_TLS_KEYS || !g_tls_used[key]) return EINVAL;
    g_tls_vals[key] = (void *)val;
    return 0;
}

/* =========================================================================
 * 5. EGL shims for brickboyDMG offscreen GLES 3.0 filter pipeline
 *    Shares host EGLDisplay & window surface with an isolated EGLContext.
 * ========================================================================= */
static EGLDisplay shim_eglGetDisplay(EGLNativeDisplayType dpy) {
    (void)dpy;
    return g_host_dpy;
}

static EGLBoolean shim_eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    (void)dpy;
    if (major) *major = 1;
    if (minor) *minor = 4;
    return (g_host_dpy != EGL_NO_DISPLAY) ? EGL_TRUE : EGL_FALSE;
}

static EGLBoolean shim_eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                                       EGLConfig *configs, EGLint config_size,
                                       EGLint *num_config) {
    (void)dpy; (void)attrib_list;
    if (!g_host_cfg) {
        if (num_config) *num_config = 0;
        return EGL_FALSE;
    }
    if (configs && config_size >= 1) configs[0] = g_host_cfg;
    if (num_config) *num_config = 1;
    return EGL_TRUE;
}

static EGLSurface shim_eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig cfg,
                                               const EGLint *attrib_list) {
    (void)dpy; (void)cfg; (void)attrib_list;
    return DUMMY_PBUFFER_SURFACE;
}

static EGLContext shim_eglCreateContext(EGLDisplay dpy, EGLConfig cfg,
                                        EGLContext share_ctx, const EGLint *attrib_list) {
    (void)dpy; (void)cfg; (void)share_ctx;
    EGLContext ctx = eglCreateContext(g_host_dpy, g_host_cfg, EGL_NO_CONTEXT, attrib_list);
    mm_log("shim_eglCreateContext -> %p (err=0x%x)", ctx, eglGetError());
    return ctx;
}

static EGLBoolean shim_eglMakeCurrent(EGLDisplay dpy, EGLSurface draw,
                                      EGLSurface read, EGLContext ctx) {
    (void)dpy;
    if (ctx == EGL_NO_CONTEXT) {
        return eglMakeCurrent(g_host_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }
    EGLSurface real_draw = (draw == DUMMY_PBUFFER_SURFACE) ? g_host_surf : draw;
    EGLSurface real_read = (read == DUMMY_PBUFFER_SURFACE) ? g_host_surf : read;
    return eglMakeCurrent(g_host_dpy, real_draw, real_read, ctx);
}

static EGLBoolean shim_eglDestroySurface(EGLDisplay dpy, EGLSurface surf) {
    (void)dpy;
    if (surf == DUMMY_PBUFFER_SURFACE) return EGL_TRUE;
    return eglDestroySurface(g_host_dpy, surf);
}

static EGLBoolean shim_eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    (void)dpy;
    if (ctx == EGL_NO_CONTEXT) return EGL_TRUE;
    return eglDestroyContext(g_host_dpy, ctx);
}

static EGLBoolean shim_eglTerminate(EGLDisplay dpy) {
    (void)dpy;
    /* Keep host EGLDisplay alive */
    return EGL_TRUE;
}

static EGLint shim_eglGetError(void) {
    return eglGetError();
}

/* =========================================================================
 * 6. Complete Symbol Table (all 113 imported symbols in libmegaman.so)
 * ========================================================================= */
typedef struct {
    const char *name;
    void *addr;
} SymEntry;

static const SymEntry g_syms[] = {
    /* Android NDK */
    { "AAssetManager_fromJava",     (void *)shim_AAssetManager_fromJava },
    { "AAssetManager_open",         (void *)shim_AAssetManager_open },
    { "AAsset_close",               (void *)shim_AAsset_close },
    { "AAsset_getBuffer",           (void *)shim_AAsset_getBuffer },
    { "AAsset_getLength",           (void *)shim_AAsset_getLength },
    { "AndroidBitmap_getInfo",      (void *)shim_AndroidBitmap_getInfo },
    { "AndroidBitmap_lockPixels",   (void *)shim_AndroidBitmap_lockPixels },
    { "AndroidBitmap_unlockPixels", (void *)shim_AndroidBitmap_unlockPixels },
    { "__android_log_print",        (void *)shim_android_log_print },

    /* Bionic / Linux / C++ ABI */
    { "__assert2",                  (void *)shim_assert2 },
    { "android_set_abort_message",  (void *)shim_android_set_abort_message },
    { "__system_property_get",      (void *)shim_system_property_get },
    { "getauxval",                  (void *)shim_getauxval },
    { "dl_iterate_phdr",            (void *)shim_dl_iterate_phdr },
    { "syscall",                    (void *)shim_syscall },
    { "memfd_create",               (void *)shim_memfd_create },
    { "getpid",                     (void *)shim_getpid },
    { "openlog",                    (void *)shim_openlog },
    { "syslog",                     (void *)shim_syslog },
    { "closelog",                   (void *)shim_closelog },
    { "__cxa_atexit",               (void *)shim_cxa_atexit },
    { "__cxa_finalize",             (void *)shim_cxa_finalize },
    { "__register_atfork",          (void *)shim_register_atfork },

    /* Stdio */
    { "__sF",                       (void *)g_bionic_sF },
    { "fmemopen",                   (void *)shim_fmemopen },
    { "fopen",                      (void *)shim_fopen },
    { "fclose",                     (void *)shim_fclose },
    { "fread",                      (void *)shim_fread },
    { "fwrite",                     (void *)shim_fwrite },
    { "fseek",                      (void *)shim_fseek },
    { "ftell",                      (void *)shim_ftell },
    { "feof",                       (void *)shim_feof },
    { "fflush",                     (void *)shim_fflush },
    { "fputc",                      (void *)shim_fputc },
    { "fputs",                      (void *)shim_fputs },
    { "fprintf",                    (void *)shim_fprintf },
    { "vfprintf",                   (void *)shim_vfprintf },
    { "vasprintf",                  (void *)shim_vasprintf },
    { "snprintf",                   (void *)snprintf },

    /* Standard libc / libm */
    { "malloc",                     (void *)malloc },
    { "calloc",                     (void *)calloc },
    { "realloc",                    (void *)realloc },
    { "free",                       (void *)free },
    { "posix_memalign",             (void *)shim_posix_memalign },
    { "abort",                      (void *)abort },
    { "memcpy",                     (void *)memcpy },
    { "memmove",                    (void *)memmove },
    { "memset",                     (void *)memset },
    { "memcmp",                     (void *)memcmp },
    { "memchr",                     (void *)memchr },
    { "strcmp",                     (void *)strcmp },
    { "strncmp",                    (void *)strncmp },
    { "strlen",                     (void *)strlen },
    { "strrchr",                    (void *)strrchr },
    { "sin",                        (void *)sin },
    { "cos",                        (void *)cos },
    { "pow",                        (void *)pow },
    { "time",                       (void *)time },

    /* Pthreads (Bionic ABI safe) */
    { "pthread_mutex_lock",         (void *)shim_pthread_mutex_lock },
    { "pthread_mutex_unlock",       (void *)shim_pthread_mutex_unlock },
    { "pthread_cond_wait",          (void *)shim_pthread_cond_wait },
    { "pthread_cond_broadcast",     (void *)shim_pthread_cond_broadcast },
    { "pthread_rwlock_rdlock",      (void *)shim_pthread_rwlock_rdlock },
    { "pthread_rwlock_wrlock",      (void *)shim_pthread_rwlock_wrlock },
    { "pthread_rwlock_unlock",      (void *)shim_pthread_rwlock_unlock },
    { "pthread_once",               (void *)shim_pthread_once },
    { "pthread_key_create",         (void *)shim_pthread_key_create },
    { "pthread_key_delete",         (void *)shim_pthread_key_delete },
    { "pthread_getspecific",        (void *)shim_pthread_getspecific },
    { "pthread_setspecific",        (void *)shim_pthread_setspecific },

    /* EGL */
    { "eglGetDisplay",              (void *)shim_eglGetDisplay },
    { "eglInitialize",              (void *)shim_eglInitialize },
    { "eglChooseConfig",            (void *)shim_eglChooseConfig },
    { "eglCreatePbufferSurface",    (void *)shim_eglCreatePbufferSurface },
    { "eglCreateContext",           (void *)shim_eglCreateContext },
    { "eglMakeCurrent",             (void *)shim_eglMakeCurrent },
    { "eglGetError",                (void *)shim_eglGetError },
    { "eglDestroyContext",          (void *)shim_eglDestroyContext },
    { "eglDestroySurface",          (void *)shim_eglDestroySurface },
    { "eglTerminate",               (void *)shim_eglTerminate },

    /* GLES 3.0 */
    { "glActiveTexture",            (void *)glActiveTexture },
    { "glAttachShader",             (void *)glAttachShader },
    { "glBindFramebuffer",          (void *)glBindFramebuffer },
    { "glBindTexture",              (void *)glBindTexture },
    { "glCheckFramebufferStatus",   (void *)glCheckFramebufferStatus },
    { "glCompileShader",            (void *)glCompileShader },
    { "glCreateProgram",            (void *)glCreateProgram },
    { "glCreateShader",             (void *)glCreateShader },
    { "glDeleteShader",             (void *)glDeleteShader },
    { "glDisable",                  (void *)glDisable },
    { "glDrawArrays",               (void *)glDrawArrays },
    { "glFramebufferTexture2D",     (void *)glFramebufferTexture2D },
    { "glGenFramebuffers",          (void *)glGenFramebuffers },
    { "glGenTextures",              (void *)glGenTextures },
    { "glGenerateMipmap",           (void *)glGenerateMipmap },
    { "glGetError",                 (void *)glGetError },
    { "glGetProgramInfoLog",        (void *)glGetProgramInfoLog },
    { "glGetProgramiv",             (void *)glGetProgramiv },
    { "glGetShaderInfoLog",         (void *)glGetShaderInfoLog },
    { "glGetShaderiv",              (void *)glGetShaderiv },
    { "glGetUniformLocation",       (void *)glGetUniformLocation },
    { "glLinkProgram",              (void *)glLinkProgram },
    { "glReadPixels",               (void *)glReadPixels },
    { "glShaderSource",             (void *)glShaderSource },
    { "glTexImage2D",               (void *)glTexImage2D },
    { "glTexParameteri",            (void *)glTexParameteri },
    { "glTexSubImage2D",            (void *)glTexSubImage2D },
    { "glUniform1f",                (void *)glUniform1f },
    { "glUniform1i",                (void *)glUniform1i },
    { "glUniform1ui",               (void *)glUniform1ui },
    { "glUniform4f",                (void *)glUniform4f },
    { "glUseProgram",               (void *)glUseProgram },
    { "glViewport",                 (void *)glViewport },
};

void *shims_resolve(const char *name) {
    if (!name) return NULL;
    size_t n = sizeof(g_syms) / sizeof(g_syms[0]);
    for (size_t i = 0; i < n; ++i) {
        if (strcmp(g_syms[i].name, name) == 0) {
            return g_syms[i].addr;
        }
    }
    /* Fallback: try eglGetProcAddress for any GL extension function */
    if (strncmp(name, "gl", 2) == 0 || strncmp(name, "egl", 3) == 0) {
        void *p = (void *)eglGetProcAddress(name);
        if (p) return p;
    }
    return NULL;
}
