#include <stdlib.h>
#include <string.h>
#include "picture.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#define STBI_NO_THREAD_LOCALS
#define STBI_ONLY_JPEG
#define STBI_ONLY_TGA
#define STBI_ONLY_PNG
#include "stb_image.h"

static bool picture_new(Picture *p, int w, int h)
{
    p->w = w;
    p->h = h;
    p->rgba = (w > 0 && h > 0) ? malloc((size_t)w * h * 4) : NULL;
    return p->rgba != NULL;
}

bool picture_decode(const unsigned char *data, size_t size, Picture *out)
{
    int channels;

    out->rgba = stbi_load_from_memory(data, (int)size, &out->w, &out->h, &channels, 4);
    return out->rgba != NULL;
}

bool picture_crop(const Picture *src, int x, int y, int w, int h, Picture *out)
{
    int row;

    if (x < 0 || y < 0 || x + w > src->w || y + h > src->h || !picture_new(out, w, h))
        return false;
    for (row = 0; row < h; row++)
        memcpy(out->rgba + (size_t)row * w * 4,
               src->rgba + ((size_t)(y + row) * src->w + x) * 4, (size_t)w * 4);
    return true;
}

/* Area-average shrink in integer maths (fast on the 3DS CPU). Colours are weighted by alpha so
 * invisible pixels don't leave dark fringes round sprites. Coverage is in 1/256 pixel units. */
typedef struct { int first, count; unsigned short weight[8]; unsigned span; } Taps;

static Taps *make_taps(int src, int dst)
{
    Taps *t = malloc(sizeof(Taps) * dst);
    int x;

    if (!t)
        return NULL;
    for (x = 0; x < dst; x++) {
        unsigned a = (unsigned)((unsigned long long)x * src * 256 / dst);
        unsigned b = (unsigned)((unsigned long long)(x + 1) * src * 256 / dst);
        int i;

        t[x].first = a >> 8;
        t[x].count = 0;
        t[x].span = b - a ? b - a : 1;
        for (i = a >> 8; (unsigned)i << 8 < b && i < src && t[x].count < 8; i++) {
            unsigned lo = a > (unsigned)i << 8 ? a : (unsigned)i << 8;
            unsigned hi = b < (unsigned)(i + 1) << 8 ? b : (unsigned)(i + 1) << 8;
            t[x].weight[t[x].count++] = (unsigned short)(hi - lo);
        }
    }
    return t;
}

bool picture_scale(const Picture *src, int w, int h, Picture *out)
{
    Taps *tx = NULL, *ty = NULL;
    unsigned *mid = NULL;           /* per (row, dst col): r*a, g*a, b*a (0-65025), a*256 */
    int x, y, k;
    bool ok = false;

    if (!picture_new(out, w, h))
        return false;
    tx = make_taps(src->w, w);
    ty = make_taps(src->h, h);
    mid = malloc((size_t)src->h * w * 4 * sizeof(unsigned));
    if (!tx || !ty || !mid)
        goto done;

    for (y = 0; y < src->h; y++) {
        const unsigned char *row = src->rgba + (size_t)y * src->w * 4;
        unsigned *m = mid + (size_t)y * w * 4;

        for (x = 0; x < w; x++, m += 4) {
            const unsigned char *s = row + tx[x].first * 4;
            unsigned r = 0, g = 0, b = 0, a = 0;

            for (k = 0; k < tx[x].count; k++, s += 4) {
                unsigned wa = s[3] * tx[x].weight[k];
                r += s[0] * wa;
                g += s[1] * wa;
                b += s[2] * wa;
                a += wa;
            }
            m[0] = r / tx[x].span;
            m[1] = g / tx[x].span;
            m[2] = b / tx[x].span;
            m[3] = (unsigned)((unsigned long long)a * 256 / tx[x].span);
        }
    }
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            unsigned long long r = 0, g = 0, b = 0, a = 0;
            unsigned char *d = out->rgba + ((size_t)y * w + x) * 4;

            for (k = 0; k < ty[y].count; k++) {
                const unsigned *m = mid + ((size_t)(ty[y].first + k) * w + x) * 4;
                unsigned wt = ty[y].weight[k];
                r += (unsigned long long)m[0] * wt;
                g += (unsigned long long)m[1] * wt;
                b += (unsigned long long)m[2] * wt;
                a += (unsigned long long)m[3] * wt;
            }
            r /= ty[y].span; g /= ty[y].span; b /= ty[y].span; a /= ty[y].span;
            if (a == 0) {
                d[0] = d[1] = d[2] = d[3] = 0;
            } else {
                unsigned long long cr = r * 256 / a, cg = g * 256 / a, cb = b * 256 / a;
                d[0] = (unsigned char)(cr > 255 ? 255 : cr);
                d[1] = (unsigned char)(cg > 255 ? 255 : cg);
                d[2] = (unsigned char)(cb > 255 ? 255 : cb);
                d[3] = (unsigned char)((a + 128) / 256 > 255 ? 255 : (a + 128) / 256);
            }
        }
    }
    ok = true;
done:
    free(tx);
    free(ty);
    free(mid);
    if (!ok)
        picture_free(out);
    return ok;
}

bool picture_opaque(const Picture *p)
{
    size_t i, n = (size_t)p->w * p->h;

    for (i = 0; i < n; i++)
        if (p->rgba[i * 4 + 3] != 255)
            return false;
    return true;
}

void picture_free(Picture *p)
{
    free(p->rgba);      /* stb_image's default allocator is malloc */
    p->rgba = NULL;
}

static unsigned morton(int x, int y)
{
    return (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
}

void picture_tile565(const Picture *p, uint16_t *texels, int tex_w)
{
    int x, y;

    for (y = 0; y < p->h; y++) {
        for (x = 0; x < p->w; x++) {
            const unsigned char *s = p->rgba + ((size_t)y * p->w + x) * 4;
            unsigned tile = (unsigned)(y / 8) * (tex_w / 8) + x / 8;

            texels[tile * 64 + morton(x, y)] =
                (uint16_t)(((s[0] >> 3) << 11) | ((s[1] >> 2) << 5) | (s[2] >> 3));
        }
    }
}

void picture_tile(const Picture *p, uint32_t *texels, int tex_w, int tex_h)
{
    int x, y;

    (void)tex_h;
    for (y = 0; y < p->h; y++) {
        for (x = 0; x < p->w; x++) {
            const unsigned char *s = p->rgba + ((size_t)y * p->w + x) * 4;
            unsigned in_tile = (x & 1) | ((y & 1) << 1) | ((x & 2) << 1) |
                               ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3);
            unsigned tile = (unsigned)(y / 8) * (tex_w / 8) + x / 8;

            texels[tile * 64 + in_tile] = ((uint32_t)s[0] << 24) | ((uint32_t)s[1] << 16) |
                                          ((uint32_t)s[2] << 8) | s[3];
        }
    }
}
