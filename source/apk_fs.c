#include "apk_fs.h"
#include "log.h"

#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

typedef struct {
    char *name;
    uint16_t method;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t local_off;
} ZipEntry;

struct ApkArchive {
    FILE *fp;
    size_t file_size;
    ZipEntry *entries;
    size_t count;
};

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool mm_read_file(const char *path, uint8_t **out_data, size_t *out_size) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return false;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return false;
    }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        return false;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return false;
    }
    buf[sz] = 0;
    fclose(f);
    *out_data = buf;
    *out_size = (size_t)sz;
    return true;
}

ApkArchive *apk_open(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        mm_log("apk_open: failed to open %s", path);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long fsz_l = ftell(fp);
    if (fsz_l < 22) {
        mm_log("apk_open: file too small (%ld)", fsz_l);
        fclose(fp);
        return NULL;
    }
    size_t fsz = (size_t)fsz_l;

    /* Search last up to 65557 bytes for EOCD signature 0x06054b50 */
    size_t tail_len = fsz < 65557 ? fsz : 65557;
    uint8_t *tail = (uint8_t *)malloc(tail_len);
    if (!tail) {
        fclose(fp);
        return NULL;
    }
    fseek(fp, (long)(fsz - tail_len), SEEK_SET);
    if (fread(tail, 1, tail_len, fp) != tail_len) {
        free(tail);
        fclose(fp);
        return NULL;
    }

    int64_t eocd_pos = -1;
    for (int64_t i = (int64_t)tail_len - 22; i >= 0; --i) {
        if (rd32(tail + i) == 0x06054b50u) {
            uint16_t comment_len = rd16(tail + i + 20);
            if ((size_t)i + 22 + comment_len == tail_len) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) {
        mm_log("apk_open: EOCD not found in %s", path);
        free(tail);
        fclose(fp);
        return NULL;
    }

    uint16_t total_entries = rd16(tail + eocd_pos + 10);
    uint32_t cd_size = rd32(tail + eocd_pos + 12);
    uint32_t cd_off = rd32(tail + eocd_pos + 16);
    free(tail);

    if ((size_t)cd_off + cd_size > fsz) {
        mm_log("apk_open: central directory out of bounds");
        fclose(fp);
        return NULL;
    }

    uint8_t *cd = (uint8_t *)malloc(cd_size);
    if (!cd) {
        fclose(fp);
        return NULL;
    }
    fseek(fp, (long)cd_off, SEEK_SET);
    if (fread(cd, 1, cd_size, fp) != cd_size) {
        free(cd);
        fclose(fp);
        return NULL;
    }

    ApkArchive *apk = (ApkArchive *)calloc(1, sizeof(ApkArchive));
    if (!apk) {
        free(cd);
        fclose(fp);
        return NULL;
    }
    apk->fp = fp;
    apk->file_size = fsz;
    apk->entries = (ZipEntry *)calloc(total_entries, sizeof(ZipEntry));
    if (!apk->entries) {
        free(apk);
        free(cd);
        fclose(fp);
        return NULL;
    }

    size_t pos = 0;
    size_t parsed = 0;
    while (parsed < total_entries && pos + 46 <= cd_size) {
        if (rd32(cd + pos) != 0x02014b50u) break;
        uint16_t method = rd16(cd + pos + 10);
        uint32_t comp_size = rd32(cd + pos + 20);
        uint32_t uncomp_size = rd32(cd + pos + 24);
        uint16_t name_len = rd16(cd + pos + 28);
        uint16_t extra_len = rd16(cd + pos + 30);
        uint16_t comment_len = rd16(cd + pos + 32);
        uint32_t local_off = rd32(cd + pos + 42);

        if (pos + 46 + name_len > cd_size) break;
        char *name = (char *)malloc(name_len + 1);
        if (!name) break;
        memcpy(name, cd + pos + 46, name_len);
        name[name_len] = '\0';

        apk->entries[parsed].name = name;
        apk->entries[parsed].method = method;
        apk->entries[parsed].comp_size = comp_size;
        apk->entries[parsed].uncomp_size = uncomp_size;
        apk->entries[parsed].local_off = local_off;
        parsed++;

        pos += 46 + name_len + extra_len + comment_len;
    }

    apk->count = parsed;
    free(cd);
    mm_log("apk_open: opened %s (%zu entries)", path, apk->count);
    return apk;
}

void apk_close(ApkArchive *apk) {
    if (!apk) return;
    if (apk->entries) {
        for (size_t i = 0; i < apk->count; ++i) {
            free(apk->entries[i].name);
        }
        free(apk->entries);
    }
    if (apk->fp) fclose(apk->fp);
    free(apk);
}

bool apk_read_entry(ApkArchive *apk, const char *entry_name, uint8_t **out_data, size_t *out_size) {
    if (!apk || !entry_name) return false;
    const ZipEntry *ent = NULL;
    for (size_t i = 0; i < apk->count; ++i) {
        if (strcmp(apk->entries[i].name, entry_name) == 0) {
            ent = &apk->entries[i];
            break;
        }
    }
    if (!ent) return false;

    uint8_t lhdr[30];
    if (fseek(apk->fp, (long)ent->local_off, SEEK_SET) != 0) return false;
    if (fread(lhdr, 1, 30, apk->fp) != 30) return false;
    if (rd32(lhdr) != 0x04034b50u) return false;

    uint16_t name_len = rd16(lhdr + 26);
    uint16_t extra_len = rd16(lhdr + 28);
    long data_off = (long)ent->local_off + 30 + name_len + extra_len;
    if (fseek(apk->fp, data_off, SEEK_SET) != 0) return false;

    uint8_t *out = (uint8_t *)malloc(ent->uncomp_size + 1);
    if (!out) return false;

    if (ent->method == 0) {
        /* Stored uncompressed */
        if (ent->uncomp_size > 0 && fread(out, 1, ent->uncomp_size, apk->fp) != ent->uncomp_size) {
            free(out);
            return false;
        }
        out[ent->uncomp_size] = 0;
        *out_data = out;
        *out_size = ent->uncomp_size;
        return true;
    } else if (ent->method == 8) {
        /* Deflate */
        uint8_t *comp = (uint8_t *)malloc(ent->comp_size);
        if (!comp) {
            free(out);
            return false;
        }
        if (ent->comp_size > 0 && fread(comp, 1, ent->comp_size, apk->fp) != ent->comp_size) {
            free(comp);
            free(out);
            return false;
        }

        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        zs.next_in = comp;
        zs.avail_in = ent->comp_size;
        zs.next_out = out;
        zs.avail_out = ent->uncomp_size;

        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            free(comp);
            free(out);
            return false;
        }
        int zret = inflate(&zs, Z_FINISH);
        inflateEnd(&zs);
        free(comp);

        if (zret != Z_STREAM_END && zs.total_out != ent->uncomp_size) {
            mm_log("apk_read_entry: inflate failed for %s (zret=%d)", entry_name, zret);
            free(out);
            return false;
        }
        out[ent->uncomp_size] = 0;
        *out_data = out;
        *out_size = ent->uncomp_size;
        return true;
    }

    mm_log("apk_read_entry: unsupported zip method %u for %s", ent->method, entry_name);
    free(out);
    return false;
}

typedef struct {
    const uint8_t *data;
    size_t size;
    size_t pos;
} PngMemReader;

static void png_mem_read_cb(png_structp png_ptr, png_bytep dst, png_size_t len) {
    PngMemReader *r = (PngMemReader *)png_get_io_ptr(png_ptr);
    if (r->pos + len > r->size) {
        png_error(png_ptr, "PNG read past EOF");
        return;
    }
    memcpy(dst, r->data + r->pos, len);
    r->pos += len;
}

uint32_t *mm_decode_png_argb(const uint8_t *png_data, size_t png_size,
                             int expected_w, int expected_h,
                             int *out_w, int *out_h) {
    if (!png_data || png_size < 8 || png_sig_cmp(png_data, 0, 8) != 0) {
        return NULL;
    }

    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) return NULL;
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        return NULL;
    }

    uint8_t *rgba = NULL;
    png_bytep *rows = NULL;
    uint32_t *argb = NULL;

    if (setjmp(png_jmpbuf(png_ptr))) {
        free(rows);
        free(rgba);
        free(argb);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    PngMemReader reader = { png_data, png_size, 0 };
    png_set_read_fn(png_ptr, &reader, png_mem_read_cb);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    int bit_depth = png_get_bit_depth(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);

    if ((expected_w > 0 && (int)w != expected_w) ||
        (expected_h > 0 && (int)h != expected_h)) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }

    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png_ptr);
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png_ptr, 0xFF, PNG_FILLER_AFTER);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png_ptr);
    }

    png_read_update_info(png_ptr, info_ptr);

    size_t rowbytes = png_get_rowbytes(png_ptr, info_ptr);
    rgba = (uint8_t *)malloc(rowbytes * h);
    rows = (png_bytep *)malloc(sizeof(png_bytep) * h);
    argb = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof(uint32_t));
    if (!rgba || !rows || !argb) {
        free(rows);
        free(rgba);
        free(argb);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        return NULL;
    }
    for (png_uint_32 y = 0; y < h; ++y) {
        rows[y] = rgba + y * rowbytes;
    }
    png_read_image(png_ptr, rows);
    png_read_end(png_ptr, NULL);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);

    /* Pack straight unpremultiplied RGBA -> 0xAARRGGBB */
    size_t total = (size_t)w * (size_t)h;
    for (size_t i = 0; i < total; ++i) {
        uint8_t r = rgba[i * 4 + 0];
        uint8_t g = rgba[i * 4 + 1];
        uint8_t b = rgba[i * 4 + 2];
        uint8_t a = rgba[i * 4 + 3];
        argb[i] = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
    }

    free(rows);
    free(rgba);
    if (out_w) *out_w = (int)w;
    if (out_h) *out_h = (int)h;
    return argb;
}
