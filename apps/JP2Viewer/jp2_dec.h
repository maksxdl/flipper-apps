/* Small JPEG 2000 (JP2 / J2K) luma decoder for devices with very little RAM. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    size_t (*read)(void* ctx, void* buf, size_t len);
    bool (*seek)(void* ctx, uint32_t pos);
    bool (*progress)(void* ctx, int done, int total); /* false = cancel */
    size_t (*max_block)(void* ctx); /* largest possible malloc, may be NULL */
    void* ctx;
    uint32_t size;
} Jp2Io;

typedef struct {
    uint8_t* pix; /* 8 bit grey, w * h, free() by the caller */
    uint16_t w, h;
    uint32_t full_w, full_h;
} Jp2Image;

/*
 * Decode into at most max_w x max_h. mem_limit is the number of heap bytes the
 * decoder may use. Returns NULL on success, otherwise a short error text.
 */
const char*
    jp2_decode(const Jp2Io* io, uint16_t max_w, uint16_t max_h, size_t mem_limit, Jp2Image* out);
