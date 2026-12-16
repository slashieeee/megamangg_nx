#include "jni_bridge.h"
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    JOBJ_STRING = 1,
    JOBJ_BYTE_ARRAY,
    JOBJ_SHORT_ARRAY,
    JOBJ_INT_ARRAY,
    JOBJ_CLASS,
    JOBJ_ACTIVITY,
    JOBJ_ASSET_MGR,
} JObjKind;

typedef struct {
    JObjKind kind;
    bool owns_data;
    void *data;
    jsize len;
} JObj;

static ApkArchive *g_jni_apk = NULL;
static char g_art_dir[512];
static JObj g_activity_obj = { JOBJ_ACTIVITY, false, NULL, 0 };
static JObj g_class_obj    = { JOBJ_CLASS,    false, NULL, 0 };
static JObj g_asset_obj    = { JOBJ_ASSET_MGR,false, NULL, 0 };

#define MID_READ_SHEET ((jmethodID)(uintptr_t)0x11110001ULL)

static JObj *make_array(JObjKind kind, void *data, jsize len, bool owns) {
    JObj *o = (JObj *)malloc(sizeof(JObj));
    if (!o) return NULL;
    o->kind = kind;
    o->owns_data = owns;
    o->data = data;
    o->len = len;
    return o;
}

jbyteArray jni_wrap_byte_array(uint8_t *data, jsize len) {
    return make_array(JOBJ_BYTE_ARRAY, data, len, false);
}

jshortArray jni_wrap_short_array(int16_t *data, jsize len) {
    return make_array(JOBJ_SHORT_ARRAY, data, len, false);
}

jintArray jni_wrap_int_array(int32_t *data, jsize len) {
    return make_array(JOBJ_INT_ARRAY, data, len, false);
}

void jni_free_array(jarray arr) {
    if (!arr) return;
    JObj *o = (JObj *)arr;
    if (o->owns_data) free(o->data);
    free(o);
}

/* =========================================================================
 * JNIEnv vtable implementations (standard AArch64 JNINativeInterface slots)
 * ========================================================================= */
static void jni_ExceptionClear(JNIEnv *env) {
    (void)env;
}

static void jni_DeleteLocalRef(JNIEnv *env, jobject ref) {
    (void)env;
    if (!ref || ref == &g_activity_obj || ref == &g_class_obj || ref == &g_asset_obj) return;
    JObj *o = (JObj *)ref;
    if (o->owns_data) free(o->data);
    free(o);
}

static jclass jni_GetObjectClass(JNIEnv *env, jobject obj) {
    (void)env; (void)obj;
    return &g_class_obj;
}

static jmethodID jni_GetMethodID(JNIEnv *env, jclass cls, const char *name, const char *sig) {
    (void)env; (void)cls;
    mm_log("JNI GetMethodID: %s %s", name ? name : "?", sig ? sig : "?");
    if (name && strcmp(name, "readSheet") == 0) {
        return MID_READ_SHEET;
    }
    return NULL;
}

static jobject jni_CallObjectMethod(JNIEnv *env, jobject obj, jmethodID mid, ...) {
    (void)env; (void)obj;
    if (mid == MID_READ_SHEET) {
        va_list ap;
        va_start(ap, mid);
        jstring jname = va_arg(ap, jstring);
        jint w = va_arg(ap, jint);
        jint h = va_arg(ap, jint);
        va_end(ap);

        if (!jname) return NULL;
        const char *rel = (const char *)((JObj *)jname)->data;
        if (!rel) return NULL;

        uint8_t *png = NULL;
        size_t png_sz = 0;

        /* 1. Optional SD override in art/<rel> */
        if (g_art_dir[0] != '\0') {
            char override_path[768];
            snprintf(override_path, sizeof(override_path), "%s/%s", g_art_dir, rel);
            mm_read_file(override_path, &png, &png_sz);
        }

        /* 2. Default: APK assets/graficos/<rel> */
        if (!png && g_jni_apk) {
            char apk_path[512];
            snprintf(apk_path, sizeof(apk_path), "assets/graficos/%s", rel);
            apk_read_entry(g_jni_apk, apk_path, &png, &png_sz);
        }

        if (!png) {
            mm_log("JNI readSheet: missing %s (%dx%d)", rel, w, h);
            return NULL;
        }

        uint32_t *pixels = mm_decode_png_argb(png, png_sz, w, h, NULL, NULL);
        free(png);
        if (!pixels) {
            mm_log("JNI readSheet: decode/size failed for %s (expected %dx%d)", rel, w, h);
            return NULL;
        }
        return make_array(JOBJ_INT_ARRAY, pixels, w * h, true);
    }

    mm_log("JNI CallObjectMethod: unknown mid=%p", mid);
    return NULL;
}

static jstring jni_NewStringUTF(JNIEnv *env, const char *utf) {
    (void)env;
    if (!utf) return NULL;
    char *dup = strdup(utf);
    if (!dup) return NULL;
    return make_array(JOBJ_STRING, dup, (jsize)strlen(dup), true);
}

static jsize jni_GetArrayLength(JNIEnv *env, jarray arr) {
    (void)env;
    if (!arr) return 0;
    return ((JObj *)arr)->len;
}

static jbyte *jni_GetByteArrayElements(JNIEnv *env, jbyteArray arr, jboolean *isCopy) {
    (void)env;
    if (isCopy) *isCopy = 0;
    if (!arr) return NULL;
    return (jbyte *)((JObj *)arr)->data;
}

static void jni_ReleaseByteArrayElements(JNIEnv *env, jbyteArray arr, jbyte *elems, jint mode) {
    (void)env; (void)arr; (void)elems; (void)mode;
}

static void jni_GetByteArrayRegion(JNIEnv *env, jbyteArray arr, jsize start, jsize len, jbyte *buf) {
    (void)env;
    if (!arr || !buf || len <= 0) return;
    JObj *o = (JObj *)arr;
    if (start < 0 || start + len > o->len) return;
    memcpy(buf, (uint8_t *)o->data + start, (size_t)len);
}

static void jni_GetIntArrayRegion(JNIEnv *env, jintArray arr, jsize start, jsize len, jint *buf) {
    (void)env;
    if (!arr || !buf || len <= 0) return;
    JObj *o = (JObj *)arr;
    if (start < 0 || start + len > o->len) return;
    memcpy(buf, (int32_t *)o->data + start, (size_t)len * sizeof(int32_t));
}

static void jni_SetShortArrayRegion(JNIEnv *env, jshortArray arr, jsize start, jsize len, const jshort *buf) {
    (void)env;
    if (!arr || !buf || len <= 0) return;
    JObj *o = (JObj *)arr;
    if (start < 0 || start + len > o->len) return;
    memcpy((int16_t *)o->data + start, buf, (size_t)len * sizeof(int16_t));
}

static void jni_SetIntArrayRegion(JNIEnv *env, jintArray arr, jsize start, jsize len, const jint *buf) {
    (void)env;
    if (!arr || !buf || len <= 0) return;
    JObj *o = (JObj *)arr;
    if (start < 0 || start + len > o->len) return;
    memcpy((int32_t *)o->data + start, buf, (size_t)len * sizeof(int32_t));
}

static void *jni_GetPrimitiveArrayCritical(JNIEnv *env, jarray arr, jboolean *isCopy) {
    (void)env;
    if (isCopy) *isCopy = 0;
    if (!arr) return NULL;
    return ((JObj *)arr)->data;
}

static void jni_ReleasePrimitiveArrayCritical(JNIEnv *env, jarray arr, void *carray, jint mode) {
    (void)env; (void)arr; (void)carray; (void)mode;
}

static jboolean jni_ExceptionCheck(JNIEnv *env) {
    (void)env;
    return 0;
}

static void *jni_unimplemented(JNIEnv *env, ...) {
    (void)env;
    mm_log("JNI ERROR: unimplemented JNIEnv function called!");
    return NULL;
}

#define JNI_VTABLE_SIZE 240
static const void *g_jni_vtable[JNI_VTABLE_SIZE];
static JNIEnv g_jni_env = g_jni_vtable;

void jni_bridge_init(ApkArchive *apk, const char *art_override_dir) {
    g_jni_apk = apk;
    if (art_override_dir && art_override_dir[0] != '\0') {
        snprintf(g_art_dir, sizeof(g_art_dir), "%s", art_override_dir);
    } else {
        g_art_dir[0] = '\0';
    }

    for (int i = 0; i < JNI_VTABLE_SIZE; ++i) {
        g_jni_vtable[i] = (const void *)jni_unimplemented;
    }
    g_jni_vtable[0]   = NULL;
    g_jni_vtable[1]   = NULL;
    g_jni_vtable[2]   = NULL;
    g_jni_vtable[3]   = NULL;
    g_jni_vtable[17]  = (const void *)jni_ExceptionClear;
    g_jni_vtable[23]  = (const void *)jni_DeleteLocalRef;
    g_jni_vtable[31]  = (const void *)jni_GetObjectClass;
    g_jni_vtable[33]  = (const void *)jni_GetMethodID;
    g_jni_vtable[34]  = (const void *)jni_CallObjectMethod;
    g_jni_vtable[167] = (const void *)jni_NewStringUTF;
    g_jni_vtable[171] = (const void *)jni_GetArrayLength;
    g_jni_vtable[184] = (const void *)jni_GetByteArrayElements;
    g_jni_vtable[192] = (const void *)jni_ReleaseByteArrayElements;
    g_jni_vtable[200] = (const void *)jni_GetByteArrayRegion;
    g_jni_vtable[203] = (const void *)jni_GetIntArrayRegion;
    g_jni_vtable[210] = (const void *)jni_SetShortArrayRegion;
    g_jni_vtable[211] = (const void *)jni_SetIntArrayRegion;
    g_jni_vtable[222] = (const void *)jni_GetPrimitiveArrayCritical;
    g_jni_vtable[223] = (const void *)jni_ReleasePrimitiveArrayCritical;
    g_jni_vtable[228] = (const void *)jni_ExceptionCheck;
}

JNIEnv *jni_get_env(void) {
    return &g_jni_env;
}

jobject jni_get_activity(void) {
    return &g_activity_obj;
}

jobject jni_get_asset_manager(void) {
    return &g_asset_obj;
}
