#ifndef MM_JNI_BRIDGE_H
#define MM_JNI_BRIDGE_H

#include "apk_fs.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t  jboolean;
typedef int8_t   jbyte;
typedef int16_t  jshort;
typedef int32_t  jint;
typedef int64_t  jlong;
typedef int32_t  jsize;
typedef void    *jobject;
typedef void    *jclass;
typedef void    *jstring;
typedef void    *jarray;
typedef void    *jbyteArray;
typedef void    *jshortArray;
typedef void    *jintArray;
typedef void    *jmethodID;

typedef const void *const *JNIEnv;

void jni_bridge_init(ApkArchive *apk, const char *art_override_dir);
JNIEnv *jni_get_env(void);
jobject jni_get_activity(void);
jobject jni_get_asset_manager(void);

/* Lightweight JNI array wrappers (owned or borrowed buffers) */
jbyteArray  jni_wrap_byte_array(uint8_t *data, jsize len);
jshortArray jni_wrap_short_array(int16_t *data, jsize len);
jintArray   jni_wrap_int_array(int32_t *data, jsize len);
void        jni_free_array(jarray arr);

#endif
