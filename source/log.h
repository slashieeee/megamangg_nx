#ifndef MM_LOG_H
#define MM_LOG_H

#include <stdarg.h>

void mm_log_init(const char *path);
void mm_log_close(void);
void mm_log(const char *fmt, ...);
void mm_vlog(const char *fmt, va_list ap);

#endif
