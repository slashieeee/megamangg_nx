#ifndef MM_APK_FS_H
#define MM_APK_FS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ApkArchive ApkArchive;

ApkArchive *apk_open(const char *path);
void apk_close(ApkArchive *apk);

/* Reads an entry (e.g. "lib/arm64-v8a/libmegaman.so" or "assets/graficos/catalogo.bin").
 * Allocates a NUL-terminated buffer (*out_size + 1 bytes); caller must free(). */
bool apk_read_entry(ApkArchive *apk, const char *entry_name, uint8_t **out_data, size_t *out_size);

/* Decodes a PNG from memory into 0xAARRGGBB pixels (matching Android Bitmap.getPixels).
 * If expected_w > 0 or expected_h > 0, rejects mismatched dimensions. Caller must free(). */
uint32_t *mm_decode_png_argb(const uint8_t *png_data, size_t png_size,
                             int expected_w, int expected_h,
                             int *out_w, int *out_h);

/* Reads an entire file from the filesystem. Caller must free(). */
bool mm_read_file(const char *path, uint8_t **out_data, size_t *out_size);

#endif
