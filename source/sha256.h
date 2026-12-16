#ifndef MM_SHA256_H
#define MM_SHA256_H

#include <stddef.h>
#include <stdint.h>

void mm_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

#endif
