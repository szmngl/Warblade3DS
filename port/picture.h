#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A decoded picture: 4 bytes per pixel (R, G, B, A), top row first. */
typedef struct {
    int w, h;
    unsigned char *rgba;
} Picture;

bool picture_decode(const unsigned char *data, size_t size, Picture *out); /* JPG, TGA, PNG */
bool picture_crop(const Picture *src, int x, int y, int w, int h, Picture *out);
bool picture_scale(const Picture *src, int w, int h, Picture *out);       /* area average, integer */
void picture_free(Picture *p);
bool picture_opaque(const Picture *p);                                   /* every alpha 255 */
/* Same layout as picture_tile, as GPU_RGB565 (2 bytes per texel). */
void picture_tile565(const Picture *p, uint16_t *texels, int tex_w);

/* Writes the picture into a 3DS GPU_RGBA8 texture (8x8 tiles, Z-order inside a tile).
 * tex_w and tex_h must be multiples of 8 and at least as large as the picture. */
void picture_tile(const Picture *p, uint32_t *texels, int tex_w, int tex_h);
