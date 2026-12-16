#include "apk_fs.h"
#include "elf_loader.h"
#include "jni_bridge.h"
#include "log.h"
#include "sha256.h"
#include "shims.h"

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <ctype.h>
#include <dirent.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>

/* =========================================================================
 * Constants matching org.megamangg.port.MainActivity
 * ========================================================================= */
#define MM_ROM_SIZE          0x80000u /* 512 KiB */
#define MM_ROM_SHA256        "b313e90469133da5d0d39f683cc098993c3b137458804dd0aafb173eb39cd98a"
#define MM_AUDIO_RATE        48000
#define MM_AUDIO_FRAME       800      /* mono samples per 60Hz frame */

#define FLAG_PLAYING         1
#define FLAG_FULLSCREEN      2
#define FLAG_PIXEL_PERFECT   4
#define FLAG_QUIT            8
#define FLAG_FINISHED        16
#define FLAG_CAPTURING_KEY   32
#define FLAG_CAPTURING_PAD   64
#define FLAG_MONITOR_FPS     128
#define FLAG_FRAME_MIX       256
#define FLAG_COOP            512
#define FLAG_CHAR_FLAGS      1280
#define FLAG_BASS_UNLOCKED   2048

#define FILTER_GAMEBOY       3
#define FILTER_GBC           4

#define PAD_BACK             32

/* Native JNI function signatures inside libmegaman.so */
typedef jint      (*FnInitialize)(JNIEnv *, jobject, jobject, jbyteArray, jintArray, jintArray, jintArray);
typedef jboolean  (*FnImportNes)(JNIEnv *, jobject, jint, jbyteArray, jboolean);
typedef void      (*FnSavePreferences)(JNIEnv *, jobject, jintArray);
typedef jint      (*FnState)(JNIEnv *, jobject);
typedef jint      (*FnTakeNotice)(JNIEnv *, jobject);
typedef jint      (*FnMenuInput)(JNIEnv *, jobject, jint, jint, jint);
typedef void      (*FnScrollMenu)(JNIEnv *, jobject, jint);
typedef void      (*FnBindControl)(JNIEnv *, jobject, jboolean, jint);
typedef jint      (*FnMapControls)(JNIEnv *, jobject, jboolean, jint, jboolean, jboolean);
typedef void      (*FnRestartGame)(JNIEnv *, jobject, jboolean);
typedef void      (*FnStep)(JNIEnv *, jobject, jint, jshortArray, jint);
typedef void      (*FnDrawGameFrame)(JNIEnv *, jobject, jint, jint);
typedef jboolean  (*FnCopyFrame)(JNIEnv *, jobject, jintArray, jint, jint, jint, jint);
typedef void      (*FnCopyBaseFrame)(JNIEnv *, jobject, jintArray);
typedef jint      (*FnFilter)(JNIEnv *, jobject);
typedef void      (*FnCloseGame)(JNIEnv *, jobject);

typedef struct {
    FnInitialize      initialize;
    FnImportNes       importNes;
    FnSavePreferences savePreferences;
    FnState           state;
    FnTakeNotice      takeNotice;
    FnMenuInput       menuInput;
    FnScrollMenu      scrollMenu;
    FnBindControl     bindControl;
    FnMapControls     mapControls;
    FnRestartGame     restartGame;
    FnStep            step;
    FnDrawGameFrame   drawGameFrame;
    FnCopyFrame       copyFrame;
    FnCopyBaseFrame   copyBaseFrame;
    FnFilter          filter;
    FnCloseGame       closeGame;
} NativeApi;

/* =========================================================================
 * Fatal error display (text console fallback before EGL is active)
 * ========================================================================= */
static void show_error_screen(const char *title, const char *detail) {
    mm_log("FATAL: %s -- %s", title, detail);
    consoleInit(NULL);
    printf("\n\n  === Mega Man GG (Nintendo Switch) ===\n\n");
    printf("  ERROR: %s\n\n", title);
    printf("  %s\n\n", detail);
    printf("  Check debug.log in the game folder for details.\n");
    printf("  Press + or B to exit.\n");
    consoleUpdate(NULL);

    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        if (down & (HidNpadButton_Plus | HidNpadButton_B)) break;
        consoleUpdate(NULL);
    }
    consoleExit(NULL);
}

/* =========================================================================
 * File discovery helpers
 * ========================================================================= */
static bool ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), su = strlen(suffix);
    if (sl < su) return false;
    return strcasecmp(s + sl - su, suffix) == 0;
}

static bool contains_ci(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0) return true;
    for (; *hay; ++hay) {
        size_t i = 0;
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nl) return true;
    }
    return false;
}

static void get_base_dir(int argc, char **argv, char out[512]) {
    if (argc > 0 && argv[0] && argv[0][0] != '\0') {
        const char *slash = strrchr(argv[0], '/');
        if (slash && (size_t)(slash - argv[0]) < 500) {
            size_t len = (size_t)(slash - argv[0]);
            memcpy(out, argv[0], len);
            out[len] = '\0';
            if (len > 0) return;
        }
    }
    snprintf(out, 512, "sdmc:/switch/megamangg");
}

static bool find_apk_path(const char *dir, char out[768]) {
    /* Try well-known names first */
    const char *preferred[] = {
        "MegaMan-ModernDevices.apk",
        "MegaMan-preview.apk",
        "megaman.apk",
        "game.apk"
    };
    for (size_t i = 0; i < sizeof(preferred) / sizeof(preferred[0]); ++i) {
        snprintf(out, 768, "%s/%s", dir, preferred[i]);
        FILE *f = fopen(out, "rb");
        if (f) { fclose(f); return true; }
    }
    /* Scan directory for any *.apk */
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (ends_with_ci(de->d_name, ".apk")) {
            snprintf(out, 768, "%s/%s", dir, de->d_name);
            closedir(d);
            return true;
        }
    }
    closedir(d);
    return false;
}

static bool load_verified_rom(const char *dir, uint8_t **out_rom, char found_path[768]) {
    DIR *d = opendir(dir);
    if (!d) return false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!ends_with_ci(de->d_name, ".gg") && !ends_with_ci(de->d_name, ".bin") &&
            !ends_with_ci(de->d_name, ".rom")) {
            continue;
        }
        char cand[768];
        snprintf(cand, sizeof(cand), "%s/%s", dir, de->d_name);
        uint8_t *data = NULL;
        size_t sz = 0;
        if (!mm_read_file(cand, &data, &sz)) continue;
        if (sz == MM_ROM_SIZE) {
            char hex[65];
            mm_sha256_hex(data, sz, hex);
            if (strcmp(hex, MM_ROM_SHA256) == 0) {
                mm_log("ROM verified: %s (SHA-256 ok)", cand);
                snprintf(found_path, 768, "%s", cand);
                *out_rom = data;
                closedir(d);
                return true;
            } else {
                mm_log("ROM candidate %s wrong SHA-256: %s", cand, hex);
            }
        }
        free(data);
    }
    closedir(d);
    return false;
}

static void try_import_nes_roms(const NativeApi *api, JNIEnv *env, jobject act, const char *base_dir) {
    if (!api->importNes) return;
    /* Indices match MainActivity.NES_TITLES: 0 = Mega Man 2, 1 = Mega Man 4, 2 = Mega Man 5 */
    const char *dirs[2];
    char nes_sub[768];
    snprintf(nes_sub, sizeof(nes_sub), "%s/nes", base_dir);
    dirs[0] = nes_sub;
    dirs[1] = base_dir;

    bool imported[3] = { false, false, false };

    for (int di = 0; di < 2; ++di) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (!ends_with_ci(de->d_name, ".nes")) continue;
            int idx = -1;
            if (contains_ci(de->d_name, "mm2") || contains_ci(de->d_name, "man 2") || contains_ci(de->d_name, "man2")) idx = 0;
            else if (contains_ci(de->d_name, "mm4") || contains_ci(de->d_name, "man 4") || contains_ci(de->d_name, "man4")) idx = 1;
            else if (contains_ci(de->d_name, "mm5") || contains_ci(de->d_name, "man 5") || contains_ci(de->d_name, "man5")) idx = 2;
            if (idx < 0 || imported[idx]) continue;

            char full[768];
            snprintf(full, sizeof(full), "%s/%s", dirs[di], de->d_name);
            uint8_t *data = NULL;
            size_t sz = 0;
            if (mm_read_file(full, &data, &sz) && sz > 0) {
                jbyteArray jarr = jni_wrap_byte_array(data, (jsize)sz);
                jboolean ok = api->importNes(env, act, idx, jarr, 0);
                jni_free_array(jarr);
                free(data);
                mm_log("importNes[%d] (%s) -> %d", idx, full, (int)ok);
                if (ok) imported[idx] = true;
            } else {
                free(data);
            }
        }
        closedir(d);
    }
}

/* =========================================================================
 * Preferences persistence (options.txt — comma-separated ints)
 * ========================================================================= */
static int32_t *read_options_file(const char *path, size_t *out_count) {
    *out_count = 0;
    uint8_t *txt = NULL;
    size_t sz = 0;
    if (!mm_read_file(path, &txt, &sz) || sz == 0) {
        free(txt);
        return NULL;
    }
    size_t cap = 64, cnt = 0;
    int32_t *vals = (int32_t *)malloc(cap * sizeof(int32_t));
    if (!vals) { free(txt); return NULL; }

    char *p = (char *)txt;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',') ++p;
        if (!*p) break;
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p) break;
        if (cnt == cap) {
            cap *= 2;
            int32_t *nv = (int32_t *)realloc(vals, cap * sizeof(int32_t));
            if (!nv) break;
            vals = nv;
        }
        vals[cnt++] = (int32_t)v;
        p = end;
    }
    free(txt);
    *out_count = cnt;
    return vals;
}

static void save_options_file(const NativeApi *api, JNIEnv *env, jobject act,
                              const char *path, int32_t *prefs_buf, jsize prefs_len) {
    if (!prefs_buf || prefs_len <= 0) return;
    jintArray jarr = jni_wrap_int_array(prefs_buf, prefs_len);
    api->savePreferences(env, act, jarr);
    jni_free_array(jarr);

    FILE *f = fopen(path, "w");
    if (!f) return;
    for (jsize i = 0; i < prefs_len; ++i) {
        if (i > 0) fputc(',', f);
        fprintf(f, "%d", (int)prefs_buf[i]);
    }
    fputc('\n', f);
    fclose(f);
}

/* =========================================================================
 * Switch EGL + GLES 3.0 display blitter (swizzles 0xAARRGGBB -> RGBA)
 * ========================================================================= */
typedef struct {
    NWindow *nwin;
    EGLDisplay dpy;
    EGLConfig cfg;
    EGLSurface surf;
    EGLContext ctx;
    GLuint prog;
    GLuint vao;
    GLuint vbo;
    GLuint tex;
    GLint loc_tex;
    int tex_w;
    int tex_h;
    int win_w;
    int win_h;
} DisplayGl;

static const char *kBlitVertSrc =
    "#version 300 es\n"
    "layout(location = 0) in vec2 aPos;\n"
    "layout(location = 1) in vec2 aUV;\n"
    "out vec2 vUV;\n"
    "void main() {\n"
    "    vUV = aUV;\n"
    "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "}\n";

static const char *kBlitFragSrc =
    "#version 300 es\n"
    "precision mediump float;\n"
    "uniform sampler2D uTex;\n"
    "in vec2 vUV;\n"
    "out vec4 fragColor;\n"
    "void main() {\n"
    "    vec4 c = texture(uTex, vUV);\n"
    "    fragColor = vec4(c.b, c.g, c.r, 1.0);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char buf[512];
        glGetShaderInfoLog(sh, sizeof(buf), NULL, buf);
        mm_log("Blit shader compile error: %s", buf);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

static bool display_gl_init(DisplayGl *gl) {
    memset(gl, 0, sizeof(*gl));
    gl->nwin = nwindowGetDefault();
    gl->win_w = 1280;
    gl->win_h = 720;
    nwindowSetDimensions(gl->nwin, (u32)gl->win_w, (u32)gl->win_h);
    nwindowSetCrop(gl->nwin, 0, 0, gl->win_w, gl->win_h);

    gl->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (gl->dpy == EGL_NO_DISPLAY) {
        mm_log("eglGetDisplay failed");
        return false;
    }
    if (!eglInitialize(gl->dpy, NULL, NULL)) {
        mm_log("eglInitialize failed: 0x%x", eglGetError());
        return false;
    }
    eglBindAPI(EGL_OPENGL_ES_API);

    static const EGLint cfg_attribs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_SURFACE_TYPE,    EGL_WINDOW_BIT,
        EGL_RED_SIZE,        8,
        EGL_GREEN_SIZE,      8,
        EGL_BLUE_SIZE,       8,
        EGL_ALPHA_SIZE,      8,
        EGL_NONE
    };
    EGLint num_cfg = 0;
    if (!eglChooseConfig(gl->dpy, cfg_attribs, &gl->cfg, 1, &num_cfg) || num_cfg < 1) {
        mm_log("eglChooseConfig failed: 0x%x", eglGetError());
        return false;
    }

    gl->surf = eglCreateWindowSurface(gl->dpy, gl->cfg, gl->nwin, NULL);
    if (gl->surf == EGL_NO_SURFACE) {
        mm_log("eglCreateWindowSurface failed: 0x%x", eglGetError());
        return false;
    }

    static const EGLint ctx_attribs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE
    };
    gl->ctx = eglCreateContext(gl->dpy, gl->cfg, EGL_NO_CONTEXT, ctx_attribs);
    if (gl->ctx == EGL_NO_CONTEXT) {
        mm_log("eglCreateContext failed: 0x%x", eglGetError());
        return false;
    }
    if (!eglMakeCurrent(gl->dpy, gl->surf, gl->surf, gl->ctx)) {
        mm_log("eglMakeCurrent failed: 0x%x", eglGetError());
        return false;
    }
    eglSwapInterval(gl->dpy, 1);

    EGLint sw = 0, sh = 0;
    eglQuerySurface(gl->dpy, gl->surf, EGL_WIDTH, &sw);
    eglQuerySurface(gl->dpy, gl->surf, EGL_HEIGHT, &sh);
    if (sw > 0 && sh > 0) {
        gl->win_w = (int)sw;
        gl->win_h = (int)sh;
    }
    mm_log("GLES initialized: %s / %s (surface %dx%d)",
           (const char *)glGetString(GL_RENDERER),
           (const char *)glGetString(GL_VERSION),
           gl->win_w, gl->win_h);

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kBlitVertSrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kBlitFragSrc);
    gl->prog = glCreateProgram();
    glAttachShader(gl->prog, vs);
    glAttachShader(gl->prog, fs);
    glLinkProgram(gl->prog);
    GLint linked = 0;
    glGetProgramiv(gl->prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char buf[512];
        glGetProgramInfoLog(gl->prog, sizeof(buf), NULL, buf);
        mm_log("Blit program link error: %s", buf);
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    gl->loc_tex = glGetUniformLocation(gl->prog, "uTex");

    /* Standard 4-vertex quad VBO (works reliably across all Mesa Nouveau versions) */
    static const float quad_verts[] = {
        /* x,     y,    u,    v */
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    glGenVertexArrays(1, &gl->vao);
    glBindVertexArray(gl->vao);
    glGenBuffers(1, &gl->vbo);
    glBindBuffer(GL_ARRAY_BUFFER, gl->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad_verts), quad_verts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
    glBindVertexArray(0);

    glGenTextures(1, &gl->tex);
    glBindTexture(GL_TEXTURE_2D, gl->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    mm_log("Blit setup done (prog=%u linked=%d loc_tex=%d glErr=0x%x)",
           gl->prog, (int)linked, (int)gl->loc_tex, glGetError());
    return true;
}

static void display_gl_present(DisplayGl *gl, const uint32_t *argb_pixels,
                               int tex_w, int tex_h,
                               int dst_x, int dst_y, int dst_w, int dst_h) {
    /* Always restore our host context (brickboyDMG uses its own isolated EGLContext) */
    eglMakeCurrent(gl->dpy, gl->surf, gl->surf, gl->ctx);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    glViewport(0, 0, gl->win_w, gl->win_h);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (argb_pixels && tex_w > 0 && tex_h > 0 && dst_w > 0 && dst_h > 0) {
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, gl->tex);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (tex_w != gl->tex_w || tex_h != gl->tex_h) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tex_w, tex_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, argb_pixels);
            gl->tex_w = tex_w;
            gl->tex_h = tex_h;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_w, tex_h,
                            GL_RGBA, GL_UNSIGNED_BYTE, argb_pixels);
        }

        /* Flip Y from top-left screen coordinates to OpenGL bottom-left coordinates */
        int gl_y = gl->win_h - (dst_y + dst_h);
        glViewport(dst_x, gl_y, dst_w, dst_h);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glUseProgram(gl->prog);
        glUniform1i(gl->loc_tex, 0);
        glBindVertexArray(gl->vao);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    eglSwapBuffers(gl->dpy, gl->surf);
}

static void display_gl_exit(DisplayGl *gl) {
    if (gl->dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(gl->dpy, gl->surf, gl->surf, gl->ctx);
        if (gl->tex) glDeleteTextures(1, &gl->tex);
        if (gl->vbo) glDeleteBuffers(1, &gl->vbo);
        if (gl->vao) glDeleteVertexArrays(1, &gl->vao);
        if (gl->prog) glDeleteProgram(gl->prog);
        eglMakeCurrent(gl->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (gl->ctx != EGL_NO_CONTEXT) eglDestroyContext(gl->dpy, gl->ctx);
        if (gl->surf != EGL_NO_SURFACE) eglDestroySurface(gl->dpy, gl->surf);
        eglTerminate(gl->dpy);
    }
}

/* =========================================================================
 * Switch Audio Output (48kHz stereo audout fed by 800 mono samples/frame)
 * ========================================================================= */
#define AUDIO_BUF_COUNT   4
#define AUDIO_STEREO_BYTES (MM_AUDIO_FRAME * 2 * sizeof(int16_t))
#define AUDIO_BUF_ALIGNED  0x1000u

typedef struct {
    bool active;
    AudioOutBuffer bufs[AUDIO_BUF_COUNT];
    bool queued[AUDIO_BUF_COUNT];
} SwitchAudio;

static void audio_init(SwitchAudio *a) {
    memset(a, 0, sizeof(*a));
    Result rc = audoutInitialize();
    if (R_FAILED(rc)) {
        mm_log("audoutInitialize failed: 0x%x", rc);
        return;
    }
    rc = audoutStartAudioOut();
    if (R_FAILED(rc)) {
        mm_log("audoutStartAudioOut failed: 0x%x", rc);
        audoutExit();
        return;
    }
    for (int i = 0; i < AUDIO_BUF_COUNT; ++i) {
        void *mem = aligned_alloc(0x1000, AUDIO_BUF_ALIGNED);
        memset(mem, 0, AUDIO_BUF_ALIGNED);
        a->bufs[i].next = NULL;
        a->bufs[i].buffer = mem;
        a->bufs[i].buffer_size = AUDIO_BUF_ALIGNED;
        a->bufs[i].data_size = AUDIO_STEREO_BYTES;
        a->bufs[i].data_offset = 0;
        a->queued[i] = false;
    }
    a->active = true;
    mm_log("audout initialized (%u Hz, %u ch)", audoutGetSampleRate(), audoutGetChannelCount());
}

static void audio_drain_released(SwitchAudio *a) {
    if (!a->active) return;
    AudioOutBuffer *rel = NULL;
    u32 count = 0;
    while (R_SUCCEEDED(audoutGetReleasedAudioOutBuffer(&rel, &count)) && rel != NULL && count > 0) {
        for (int i = 0; i < AUDIO_BUF_COUNT; ++i) {
            if (&a->bufs[i] == rel) {
                a->queued[i] = false;
                break;
            }
        }
    }
}

static void audio_submit_mono(SwitchAudio *a, const int16_t *mono800) {
    if (!a->active) return;
    audio_drain_released(a);

    int slot = -1;
    for (int i = 0; i < AUDIO_BUF_COUNT; ++i) {
        if (!a->queued[i]) { slot = i; break; }
    }
    if (slot < 0) {
        /* All buffers busy; drop this chunk instead of stalling the 60Hz loop */
        return;
    }

    int16_t *dst = (int16_t *)a->bufs[slot].buffer;
    for (int i = 0; i < MM_AUDIO_FRAME; ++i) {
        int16_t s = mono800[i];
        dst[i * 2 + 0] = s;
        dst[i * 2 + 1] = s;
    }
    a->bufs[slot].data_size = AUDIO_STEREO_BYTES;
    if (R_SUCCEEDED(audoutAppendAudioOutBuffer(&a->bufs[slot]))) {
        a->queued[slot] = true;
    }
}

static void audio_exit(SwitchAudio *a) {
    if (!a->active) return;
    audoutStopAudioOut();
    audoutExit();
    for (int i = 0; i < AUDIO_BUF_COUNT; ++i) {
        free(a->bufs[i].buffer);
    }
    a->active = false;
}

/* =========================================================================
 * Switch Pad -> MainActivity padCode bitmask
 * ========================================================================= */
static int32_t switch_pad_to_mask(const PadState *pad) {
    u64 b = padGetButtons(pad);
    int32_t m = 0;

    if (b & HidNpadButton_Up)     m |= 0x0001;
    if (b & HidNpadButton_Down)   m |= 0x0002;
    if (b & HidNpadButton_Left)   m |= 0x0004;
    if (b & HidNpadButton_Right)  m |= 0x0008;
    if (b & HidNpadButton_Plus)   m |= 0x0010; /* START */
    if (b & HidNpadButton_Minus)  m |= 0x0020; /* PAD_BACK */
    if (b & HidNpadButton_StickL) m |= 0x0040;
    if (b & HidNpadButton_StickR) m |= 0x0080;
    if (b & (HidNpadButton_L | HidNpadButton_AnySL)) m |= 0x0100;
    if (b & (HidNpadButton_R | HidNpadButton_AnySR)) m |= 0x0200;
    if (b & HidNpadButton_A)      m |= 0x1000; /* Nintendo A */
    if (b & HidNpadButton_B)      m |= 0x2000; /* Nintendo B */
    if (b & HidNpadButton_X)      m |= 0x4000; /* Nintendo X */
    if (b & HidNpadButton_Y)      m |= 0x8000; /* Nintendo Y */
    if (b & HidNpadButton_ZL)     m |= 0x01000000;
    if (b & HidNpadButton_ZR)     m |= 0x02000000;

    const s32 deadzone = 8000; /* ~24% of 32767 */
    HidAnalogStickState ls = padGetStickPos(pad, 0);
    if (ls.y >  deadzone) m |= 0x00010000;
    if (ls.y < -deadzone) m |= 0x00020000;
    if (ls.x < -deadzone) m |= 0x00040000;
    if (ls.x >  deadzone) m |= 0x00080000;

    HidAnalogStickState rs = padGetStickPos(pad, 1);
    if (rs.y >  deadzone) m |= 0x00100000;
    if (rs.y < -deadzone) m |= 0x00200000;
    if (rs.x < -deadzone) m |= 0x00400000;
    if (rs.x >  deadzone) m |= 0x00800000;

    return m;
}

static bool resolve_native_api(const LoadedElf *elf, NativeApi *api) {
    memset(api, 0, sizeof(*api));
#define FIND(field, sym) \
    do { \
        api->field = (typeof(api->field))elf_find_symbol(elf, "Java_org_megamangg_port_MainActivity_" #sym); \
        if (!api->field) { mm_log("Missing native export: %s", #sym); return false; } \
    } while (0)

    FIND(initialize,      initialize);
    FIND(importNes,       importNes);
    FIND(savePreferences, savePreferences);
    FIND(state,           state);
    FIND(takeNotice,      takeNotice);
    FIND(menuInput,       menuInput);
    FIND(scrollMenu,      scrollMenu);
    FIND(bindControl,     bindControl);
    FIND(mapControls,     mapControls);
    FIND(restartGame,     restartGame);
    FIND(step,            step);
    FIND(drawGameFrame,   drawGameFrame);
    FIND(copyFrame,       copyFrame);
    FIND(copyBaseFrame,   copyBaseFrame);
    FIND(filter,          filter);
    FIND(closeGame,       closeGame);
#undef FIND
    return true;
}

/* =========================================================================
 * Main Entry Point
 * ========================================================================= */
int main(int argc, char **argv) {
    char base_dir[512];
    get_base_dir(argc, argv, base_dir);

    char log_path[768], options_path[768], art_dir[768];
    snprintf(log_path, sizeof(log_path), "%s/debug.log", base_dir);
    snprintf(options_path, sizeof(options_path), "%s/options.txt", base_dir);
    snprintf(art_dir, sizeof(art_dir), "%s/art", base_dir);
    mm_log_init(log_path);
    mm_log("Base directory: %s", base_dir);

    /* 1. Locate & open APK */
    char apk_path[768];
    if (!find_apk_path(base_dir, apk_path)) {
        char msg[1024];
        snprintf(msg, sizeof(msg), "Could not find MegaMan-ModernDevices.apk (or any .apk) in:\n  %s", base_dir);
        show_error_screen("APK not found", msg);
        mm_log_close();
        return 1;
    }
    ApkArchive *apk = apk_open(apk_path);
    if (!apk) {
        show_error_screen("Failed to open APK", apk_path);
        mm_log_close();
        return 1;
    }

    /* 2. Locate & verify 512 KiB Mega Man (USA).gg ROM */
    uint8_t *rom_bytes = NULL;
    char rom_path[768];
    if (!load_verified_rom(base_dir, &rom_bytes, rom_path)) {
        char msg[1024];
        snprintf(msg, sizeof(msg),
                 "Put your 512 KiB 'Mega Man (USA).gg' ROM in:\n  %s\n\n"
                 "Expected SHA-256:\n  %s",
                 base_dir, MM_ROM_SHA256);
        apk_close(apk);
        show_error_screen("Game Gear ROM not found or invalid", msg);
        mm_log_close();
        return 1;
    }

    /* 3. Extract lib/arm64-v8a/libmegaman.so from APK */
    uint8_t *so_bytes = NULL;
    size_t so_size = 0;
    if (!apk_read_entry(apk, "lib/arm64-v8a/libmegaman.so", &so_bytes, &so_size)) {
        free(rom_bytes);
        apk_close(apk);
        show_error_screen("Native library missing", "lib/arm64-v8a/libmegaman.so not found in APK.");
        mm_log_close();
        return 1;
    }
    mm_log("Extracted libmegaman.so (%zu bytes)", so_size);

    /* 4. Decode startup PNG assets (Options.png 320x180 and grain.png 672x608) */
    uint8_t *opt_png = NULL, *grain_png = NULL;
    size_t opt_png_sz = 0, grain_png_sz = 0;
    uint32_t *opt_pixels = NULL, *grain_pixels = NULL;

    char opt_override[1024];
    snprintf(opt_override, sizeof(opt_override), "%s/menus/Options.png", art_dir);
    if (!mm_read_file(opt_override, &opt_png, &opt_png_sz)) {
        apk_read_entry(apk, "assets/graficos/menus/Options.png", &opt_png, &opt_png_sz);
    }
    if (opt_png) {
        opt_pixels = mm_decode_png_argb(opt_png, opt_png_sz, 320, 180, NULL, NULL);
        free(opt_png);
    }
    if (apk_read_entry(apk, "assets/brickboyDMG/grain.png", &grain_png, &grain_png_sz)) {
        grain_pixels = mm_decode_png_argb(grain_png, grain_png_sz, 672, 608, NULL, NULL);
        free(grain_png);
    }
    if (!opt_pixels || !grain_pixels) {
        free(opt_pixels); free(grain_pixels); free(so_bytes); free(rom_bytes);
        apk_close(apk);
        show_error_screen("Failed to decode menu/shader PNGs", "Check APK integrity (Options.png / grain.png).");
        mm_log_close();
        return 1;
    }
    mm_log("Decoded Options.png (320x180) and grain.png (672x608)");

    /* 5. Initialize Switch EGL + GLES 3.0 */
    DisplayGl disp;
    if (!display_gl_init(&disp)) {
        free(opt_pixels); free(grain_pixels); free(so_bytes); free(rom_bytes);
        apk_close(apk);
        show_error_screen("EGL/GLES3 init failed", "Could not initialize Switch Mesa graphics.");
        mm_log_close();
        return 1;
    }

    /* 6. Initialize shims & JNI bridge, then load libmegaman.so */
    shims_init(apk, disp.dpy, disp.cfg, disp.surf);
    jni_bridge_init(apk, art_dir);

    LoadedElf *elf = elf_load_memory(so_bytes, so_size, shims_resolve);
    free(so_bytes);
    if (!elf) {
        mm_log("FATAL: Failed to load libmegaman.so");
        display_gl_exit(&disp);
        free(opt_pixels); free(grain_pixels); free(rom_bytes);
        apk_close(apk);
        mm_log_close();
        return 1;
    }

    NativeApi api;
    if (!resolve_native_api(elf, &api)) {
        mm_log("FATAL: Missing JNI symbols");
        elf_unload(elf);
        display_gl_exit(&disp);
        free(opt_pixels); free(grain_pixels); free(rom_bytes);
        apk_close(apk);
        mm_log_close();
        return 1;
    }

    /* 7. Optional NES soundtrack auto-import + engine initialize() */
    JNIEnv *env = jni_get_env();
    jobject act = jni_get_activity();
    jobject amgr = jni_get_asset_manager();

    try_import_nes_roms(&api, env, act, base_dir);

    size_t loaded_prefs_cnt = 0;
    int32_t *loaded_prefs = read_options_file(options_path, &loaded_prefs_cnt);
    int32_t dummy_pref = 0;

    jbyteArray jrom = jni_wrap_byte_array(rom_bytes, (jsize)MM_ROM_SIZE);
    jintArray jopt  = jni_wrap_int_array((int32_t *)opt_pixels, 320 * 180);
    jintArray jgrn  = jni_wrap_int_array((int32_t *)grain_pixels, 672 * 608);
    jintArray jpin  = jni_wrap_int_array(loaded_prefs ? loaded_prefs : &dummy_pref, (jsize)loaded_prefs_cnt);

    mm_log("Calling MainActivity.initialize()...");
    jint prefs_len = api.initialize(env, act, amgr, jrom, jopt, jgrn, jpin);
    mm_log("MainActivity.initialize() returned prefs_len=%d", (int)prefs_len);

    jni_free_array(jrom);
    jni_free_array(jopt);
    jni_free_array(jgrn);
    jni_free_array(jpin);
    free(loaded_prefs);
    free(opt_pixels);
    free(grain_pixels);
    free(rom_bytes);

    if (prefs_len <= 0) {
        mm_log("FATAL: Engine initialize() returned <= 0");
        elf_unload(elf);
        display_gl_exit(&disp);
        apk_close(apk);
        mm_log_close();
        return 1;
    }

    int32_t *prefs_buf = (int32_t *)calloc((size_t)prefs_len, sizeof(int32_t));
    save_options_file(&api, env, act, options_path, prefs_buf, prefs_len);

    /* 8. Initialize Switch Audio & Input */
    SwitchAudio audio;
    audio_init(&audio);

    padConfigureInput(2, HidNpadStyleSet_NpadStandard);
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
    PadState pad1, pad2;
    padInitializeDefault(&pad1);
    padInitialize(&pad2, HidNpadIdType_No2);
    hidInitializeTouchScreen();

    /* Reusable frame & audio buffers */
    int16_t pcm_mono[MM_AUDIO_FRAME];
    jshortArray jpcm = jni_wrap_short_array(pcm_mono, MM_AUDIO_FRAME);

    uint32_t *base_pixels = NULL;
    size_t base_cap = 0;
    uint32_t *filt_pixels = NULL;
    size_t filt_cap = 0;

    int32_t prev_p1_mask = 0;
    int32_t prev_p2_mask = 0;
    int32_t prev_flags = -1;
    int exit_hold_frames = 0;
    bool prev_touch = false;
    int last_touch_y = 0;
    int frame_log_count = 0;

    mm_log("Entering main loop!");
    while (appletMainLoop()) {
        padUpdate(&pad1);
        padUpdate(&pad2);

        /* Hold + and - together for 1 second to cleanly exit (matches guide convention) */
        u64 b1 = padGetButtons(&pad1);
        if ((b1 & HidNpadButton_Plus) && (b1 & HidNpadButton_Minus)) {
            exit_hold_frames++;
            if (exit_hold_frames >= 60) {
                mm_log("Exit requested via + and - hold");
                break;
            }
        } else {
            exit_hold_frames = 0;
        }

        int32_t p1_mask = switch_pad_to_mask(&pad1);
        int32_t p2_mask = switch_pad_to_mask(&pad2);
        int32_t p1_down = p1_mask & ~prev_p1_mask;
        int32_t p2_down = p2_mask & ~prev_p2_mask;
        prev_p1_mask = p1_mask;
        prev_p2_mask = p2_mask;

        int32_t st = api.state(env, act);
        int32_t flags = (int32_t)((uint32_t)st >> 20);
        bool playing = (flags & FLAG_PLAYING) != 0;

        bool force_save = false;

        if (!playing) {
            /* Menu input handling (mirrors MainActivity.pressMenuControl) */
            int32_t bind_down = (flags & FLAG_CAPTURING_PAD) ? (p1_down | p2_down) : p1_down;
            if (bind_down != 0) {
                int32_t lowest = bind_down & -bind_down;
                if ((flags & FLAG_CAPTURING_PAD) && lowest != PAD_BACK) {
                    api.bindControl(env, act, 1, lowest);
                    force_save = true;
                } else if (p1_down != 0) {
                    int32_t p1_lowest = p1_down & -p1_down;
                    int32_t mapped = api.mapControls(env, act, 1, p1_lowest, 0, 0);
                    for (int32_t bit = 1; bit <= 128; bit <<= 1) {
                        if (mapped & bit) {
                            api.menuInput(env, act, bit, 0, 0);
                            force_save = true;
                        }
                    }
                }
            }
            /* Touchscreen menu tap/scroll support (handheld) */
            HidTouchScreenState touch = {0};
            if (hidGetTouchScreenStates(&touch, 1) && touch.count > 0) {
                int tx = (int)touch.touches[0].x;
                int ty = (int)touch.touches[0].y;
                if (prev_touch) {
                    int dy = ty - last_touch_y;
                    if (dy >= 12 || dy <= -12) {
                        api.scrollMenu(env, act, dy > 0 ? -1 : 1);
                        last_touch_y = ty;
                    }
                } else {
                    last_touch_y = ty;
                }
                prev_touch = true;
                (void)tx;
            } else {
                prev_touch = false;
            }
        } else {
            /* Gameplay: pressing Minus opens Options menu (mirrors MainActivity.dispatchKeyEvent) */
            if ((p1_down & PAD_BACK) && !(b1 & HidNpadButton_Plus)) {
                api.menuInput(env, act, 16, 0, 0);
                force_save = true;
            }
        }

        /* Re-query state after menu actions */
        st = api.state(env, act);
        flags = (int32_t)((uint32_t)st >> 20);
        playing = (flags & FLAG_PLAYING) != 0;

        /* Step simulation & generate 800 mono 48kHz audio samples */
        if ((flags & (FLAG_QUIT | FLAG_FINISHED)) == 0) {
            int32_t game_in = 0;
            if (playing) {
                game_in = api.mapControls(env, act, 1, p1_mask, 0, 0) |
                          api.mapControls(env, act, 1, p2_mask, 0, 1);
            }
            memset(pcm_mono, 0, sizeof(pcm_mono));
            api.step(env, act, game_in, jpcm, 0);
            audio_submit_mono(&audio, pcm_mono);

            if (playing) {
                api.drawGameFrame(env, act, 1, -1);
            }
        }

        /* Check notices / state transitions & persist options if changed */
        st = api.state(env, act);
        int base_w = st & 1023;
        int base_h = (st >> 10) & 1023;
        flags = (int32_t)((uint32_t)st >> 20);

        int32_t notice = api.takeNotice(env, act);
        if (notice != 0) {
            mm_log("Engine notice=%d", (int)notice);
        }

        int32_t diff = (prev_flags < 0) ? 0 : (prev_flags ^ flags);
        prev_flags = flags;

        if (force_save || (diff & (FLAG_CHAR_FLAGS | FLAG_BASS_UNLOCKED))) {
            save_options_file(&api, env, act, options_path, prefs_buf, prefs_len);
        }
        if (flags & FLAG_QUIT) {
            mm_log("Engine requested quit");
            break;
        }

        /* Compute view rectangle (exact mirror of GameView.onDraw) */
        if (base_w > 0 && base_h > 0) {
            int sw = disp.win_w;
            int sh = disp.win_h;
            int scale_x = sw / base_w;
            int scale_y = sh / base_h;
            int scale = scale_x < scale_y ? scale_x : scale_y;
            bool pixel_perfect = (flags & FLAG_PIXEL_PERFECT) != 0;

            int view_w, view_h;
            if (scale >= 1 && pixel_perfect) {
                view_w = base_w * scale;
                view_h = base_h * scale;
            } else {
                view_w = sw;
                view_h = (view_w * base_h) / base_w;
                if (view_h > sh) {
                    view_h = sh;
                    view_w = (view_h * base_w) / base_h;
                }
            }

            int view_x = (sw - view_w) / 2;
            int view_y = (sh - view_h) / 2;

            int flt = api.filter(env, act);
            bool rendered = false;

            if (flt != 0 || (!pixel_perfect && playing)) {
                int pad_x = 0, pad_y = 0;
                if (flt == FILTER_GAMEBOY || flt == FILTER_GBC) {
                    int m = scale * 4;
                    pad_x = m < view_x ? m : view_x;
                    pad_y = m < view_y ? m : view_y;
                }
                int sh_x = view_x - pad_x;
                int sh_y = view_y - pad_y;
                int sh_w = view_w + pad_x * 2;
                int sh_h = view_h + pad_y * 2;

                size_t need = (size_t)sh_w * (size_t)sh_h;
                if (need > filt_cap) {
                    free(filt_pixels);
                    filt_pixels = (uint32_t *)malloc(need * sizeof(uint32_t));
                    filt_cap = filt_pixels ? need : 0;
                }
                if (filt_pixels) {
                    jintArray jfilt = jni_wrap_int_array((int32_t *)filt_pixels, (jsize)need);
                    jboolean ok = api.copyFrame(env, act, jfilt, sh_w, sh_h, pad_x, pad_y);
                    jni_free_array(jfilt);
                    if (ok) {
                        if (frame_log_count < 3) {
                            mm_log("Frame %d: FILTERED flt=%d %dx%d dst=(%d,%d,%d,%d) center=0x%08x",
                                   frame_log_count, flt, sh_w, sh_h, sh_x, sh_y, sh_w, sh_h,
                                   filt_pixels[(sh_h / 2) * sh_w + (sh_w / 2)]);
                            frame_log_count++;
                        }
                        display_gl_present(&disp, filt_pixels, sh_w, sh_h, sh_x, sh_y, sh_w, sh_h);
                        rendered = true;
                    }
                }
            }

            if (!rendered) {
                size_t need = (size_t)base_w * (size_t)base_h;
                if (need > base_cap) {
                    free(base_pixels);
                    base_pixels = (uint32_t *)malloc(need * sizeof(uint32_t));
                    base_cap = base_pixels ? need : 0;
                }
                if (base_pixels) {
                    jintArray jbase = jni_wrap_int_array((int32_t *)base_pixels, (jsize)need);
                    api.copyBaseFrame(env, act, jbase);
                    jni_free_array(jbase);
                    if (frame_log_count < 3) {
                        mm_log("Frame %d: BASE flt=%d %dx%d dst=(%d,%d,%d,%d) center=0x%08x",
                               frame_log_count, flt, base_w, base_h, view_x, view_y, view_w, view_h,
                               base_pixels[(base_h / 2) * base_w + (base_w / 2)]);
                        frame_log_count++;
                    }
                    display_gl_present(&disp, base_pixels, base_w, base_h, view_x, view_y, view_w, view_h);
                }
            }
        }
    }

    mm_log("Shutting down...");
    save_options_file(&api, env, act, options_path, prefs_buf, prefs_len);
    api.closeGame(env, act);

    free(base_pixels);
    free(filt_pixels);
    free(prefs_buf);
    jni_free_array(jpcm);

    audio_exit(&audio);
    elf_unload(elf);
    display_gl_exit(&disp);
    apk_close(apk);
    mm_log_close();
    return 0;
}
