#ifndef MM_SHIMS_H
#define MM_SHIMS_H

#include "apk_fs.h"
#include <EGL/egl.h>

void shims_init(ApkArchive *apk, EGLDisplay host_dpy, EGLConfig host_cfg, EGLSurface host_surf);
void *shims_resolve(const char *name);

#endif
