/*
 * G2D reference-output generator for the i.MX 95 blit-engine model
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Runs a fixed table of named libg2d cases (copy, clear, blend, rotate,
 * scale, clip, colour-space conversion, warp) on deterministic inputs and
 * writes the raw destination buffer of each case to <outdir>/<name>.raw. Run
 * on real hardware, hash the files, and compare the model's output against the
 * hashes.
 *
 * Usage: g2d_ref <outdir>
 * Stdout: one line per case, "<name> OK" or "<name> UNSUPPORTED <rc>".
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "g2d.h"
#include "g2dExt.h"

#define SW 64                   /* source width  */
#define SH 48                   /* source height */
#define SRC_ALLOC 16384         /* >= 64*48*4, covers every source format */
#define DST_ALLOC 65536         /* >= 128*96*4, covers every destination */
#define DST_FILL  0xcd

/* ---------------------------------------------------------------- PRNG */

static uint32_t rng_state;

static void rng_seed(uint32_t s)
{
    rng_state = s ? s : 1;
}

static uint32_t rng_next(void)
{
    uint32_t x = rng_state;

    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    rng_state = x;
    return x;
}

/* ------------------------------------------------------- format helpers */

static int is_yuv(int fmt)
{
    return fmt >= G2D_NV12 && fmt <= G2D_NV61;
}

/*
 * Plane layout, same convention as NXP's g2d_yuv.c: stride is in pixels of
 * the luma/packed plane; planes follow each other in one buffer; the chroma
 * plane of the semi-planar formats has the same byte stride as luma; the
 * chroma planes of I420/YV12 have half the luma stride. planes[1] of YV12 is
 * V, planes[2] is U (memory order Y, V, U).
 */
static void fmt_layout(int fmt, int stride, int h, size_t off[3], size_t *size)
{
    size_t y = (size_t)stride * h;

    off[0] = off[1] = off[2] = 0;
    switch (fmt) {
    case G2D_RGBA8888: case G2D_BGRA8888: case G2D_ARGB8888:
    case G2D_ABGR8888: case G2D_RGBX8888: case G2D_BGRX8888:
    case G2D_XRGB8888: case G2D_XBGR8888:
        *size = y * 4;
        break;
    case G2D_RGB888: case G2D_BGR888:
        *size = y * 3;
        break;
    case G2D_RGB565: case G2D_BGR565:
    case G2D_YUYV: case G2D_YVYU: case G2D_UYVY: case G2D_VYUY:
        *size = y * 2;
        break;
    case G2D_NV12: case G2D_NV21:
        off[1] = y;
        *size = y * 3 / 2;
        break;
    case G2D_NV16: case G2D_NV61:
        off[1] = y;
        *size = y * 2;
        break;
    case G2D_I420: case G2D_YV12:
        off[1] = y;
        off[2] = y + y / 4;
        *size = y * 3 / 2;
        break;
    default:
        *size = y * 4;
        break;
    }
}

/* ------------------------------------------------------ input patterns */

static uint8_t base_rgba[SH][SW][4];    /* source image */
static uint8_t dstpat_rgba[96][128][4]; /* destination image for blend cases */
static uint8_t base_y[SH][SW], base_u[SH][SW], base_v[SH][SW];

static void gen_patterns(void)
{
    int x, y;

    rng_seed(0x1badf00du);
    for (y = 0; y < SH; y++) {
        for (x = 0; x < SW; x++) {
            base_rgba[y][x][0] = x * 4;                  /* R: x gradient */
            base_rgba[y][x][1] = y * 5;                  /* G: y gradient */
            base_rgba[y][x][2] = rng_next() & 0xff;      /* B: noise */
            base_rgba[y][x][3] = x * 255 / (SW - 1);     /* A: x ramp */
        }
    }
    rng_seed(0x2468ace1u);
    for (y = 0; y < 96; y++) {
        for (x = 0; x < 128; x++) {
            dstpat_rgba[y][x][0] = y * 5 + (rng_next() & 3);
            dstpat_rgba[y][x][1] = x * 2;
            dstpat_rgba[y][x][2] = (x ^ y) * 3;
            dstpat_rgba[y][x][3] = 255 - y * 255 / 95;   /* A: y ramp */
        }
    }
    rng_seed(0x9e3779b9u);
    for (y = 0; y < SH; y++) {
        for (x = 0; x < SW; x++) {
            base_y[y][x] = 16 + (x * 3 + y * 2 + (rng_next() & 7)) % 219;
            base_u[y][x] = 16 + (x * 4 + (rng_next() & 15)) % 225;
            base_v[y][x] = 16 + (y * 5 + (rng_next() & 15)) % 225;
        }
    }
}

/* Pack an RGBA pixel into an RGB surface format. */
static void put_rgb(int fmt, uint8_t *p, const uint8_t *c)
{
    uint8_t r = c[0], g = c[1], b = c[2], a = c[3];
    uint16_t v;

    switch (fmt) {
    case G2D_RGBA8888: p[0] = r; p[1] = g; p[2] = b; p[3] = a; break;
    case G2D_BGRA8888: p[0] = b; p[1] = g; p[2] = r; p[3] = a; break;
    case G2D_ARGB8888: p[0] = a; p[1] = r; p[2] = g; p[3] = b; break;
    case G2D_ABGR8888: p[0] = a; p[1] = b; p[2] = g; p[3] = r; break;
    case G2D_RGBX8888: p[0] = r; p[1] = g; p[2] = b; p[3] = a; break;
    case G2D_BGRX8888: p[0] = b; p[1] = g; p[2] = r; p[3] = a; break;
    case G2D_XRGB8888: p[0] = a; p[1] = r; p[2] = g; p[3] = b; break;
    case G2D_XBGR8888: p[0] = a; p[1] = b; p[2] = g; p[3] = r; break;
    case G2D_RGB888:   p[0] = r; p[1] = g; p[2] = b; break;
    case G2D_BGR888:   p[0] = b; p[1] = g; p[2] = r; break;
    case G2D_RGB565:
        v = (r >> 3) | ((g >> 2) << 5) | ((b >> 3) << 11);
        p[0] = v & 0xff; p[1] = v >> 8;
        break;
    case G2D_BGR565:
        v = (b >> 3) | ((g >> 2) << 5) | ((r >> 3) << 11);
        p[0] = v & 0xff; p[1] = v >> 8;
        break;
    default: break;
    }
}

static void fill_src_rgb(int fmt, uint8_t *buf, int stride)
{
    size_t off[3], size;
    int bpp, x, y;

    fmt_layout(fmt, stride, SH, off, &size);
    bpp = size / ((size_t)stride * SH);
    memset(buf, 0, SRC_ALLOC);
    for (y = 0; y < SH; y++) {
        for (x = 0; x < SW; x++) {
            put_rgb(fmt, buf + ((size_t)y * stride + x) * bpp, base_rgba[y][x]);
        }
    }
}

static void fill_src_yuv(int fmt, uint8_t *buf, int stride)
{
    size_t off[3], size;
    int x, y;

    fmt_layout(fmt, stride, SH, off, &size);
    memset(buf, 0, SRC_ALLOC);
    switch (fmt) {
    case G2D_YUYV: case G2D_YVYU: case G2D_UYVY: case G2D_VYUY:
        for (y = 0; y < SH; y++) {
            for (x = 0; x < SW; x += 2) {
                uint8_t *p = buf + ((size_t)y * stride + x) * 2;
                uint8_t y0 = base_y[y][x], y1 = base_y[y][x + 1];
                uint8_t u = base_u[y][x], v = base_v[y][x];

                switch (fmt) {
                case G2D_YUYV: p[0] = y0; p[1] = u; p[2] = y1; p[3] = v; break;
                case G2D_YVYU: p[0] = y0; p[1] = v; p[2] = y1; p[3] = u; break;
                case G2D_UYVY: p[0] = u; p[1] = y0; p[2] = v; p[3] = y1; break;
                default:       p[0] = v; p[1] = y0; p[2] = u; p[3] = y1; break;
                }
            }
        }
        break;
    default:
        for (y = 0; y < SH; y++) {
            for (x = 0; x < SW; x++) {
                buf[(size_t)y * stride + x] = base_y[y][x];
            }
        }
        break;
    }
    if (fmt == G2D_NV12 || fmt == G2D_NV21) {
        for (y = 0; y < SH / 2; y++) {
            for (x = 0; x < SW / 2; x++) {
                uint8_t u = base_u[2 * y][2 * x], v = base_v[2 * y][2 * x];
                uint8_t *p = buf + off[1] + (size_t)y * stride + 2 * x;

                p[0] = fmt == G2D_NV12 ? u : v;
                p[1] = fmt == G2D_NV12 ? v : u;
            }
        }
    } else if (fmt == G2D_NV16 || fmt == G2D_NV61) {
        for (y = 0; y < SH; y++) {
            for (x = 0; x < SW / 2; x++) {
                uint8_t u = base_u[y][2 * x], v = base_v[y][2 * x];
                uint8_t *p = buf + off[1] + (size_t)y * stride + 2 * x;

                p[0] = fmt == G2D_NV16 ? u : v;
                p[1] = fmt == G2D_NV16 ? v : u;
            }
        }
    } else if (fmt == G2D_I420 || fmt == G2D_YV12) {
        uint8_t *p1 = buf + off[1], *p2 = buf + off[2];

        for (y = 0; y < SH / 2; y++) {
            for (x = 0; x < SW / 2; x++) {
                uint8_t u = base_u[2 * y][2 * x], v = base_v[2 * y][2 * x];

                p1[y * (stride / 2) + x] = fmt == G2D_I420 ? u : v;
                p2[y * (stride / 2) + x] = fmt == G2D_I420 ? v : u;
            }
        }
    }
}

static void fill_dst_pattern(uint8_t *buf, int w, int h)
{
    int x, y;

    memset(buf, DST_FILL, DST_ALLOC);
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            memcpy(buf + ((size_t)y * w + x) * 4, dstpat_rgba[y][x], 4);
        }
    }
}

/* ----------------------------------------------------------- case table */

enum kind { K_BLIT, K_CLEAR };

#define F_BLEND   (1u << 0)     /* g2d_enable(G2D_BLEND) */
#define F_GALPHA  (1u << 1)     /* g2d_enable(G2D_GLOBAL_ALPHA), ga field */
#define F_CLIP    (1u << 2)     /* g2d_set_clipping(cl..cb) */
#define F_CSC     (1u << 3)     /* g2d_set_csc_matrix(csc_swap) */
#define F_DSTPAT  (1u << 4)     /* dst starts as an RGBA image, not 0xcd */
#define F_BLUR    (1u << 5)     /* g2d_enable(G2D_BLUR) */

struct tcase {
    const char *name;
    enum kind kind;
    int sfmt, dfmt;
    int dw, dh;                 /* destination surface size (0: 64x48) */
    int sl, st, sr, sb;         /* source rect (sr == 0: whole source) */
    int dl, dt, dr, db;         /* destination rect (dr == 0: whole dst) */
    int rot;                    /* dst.rot */
    unsigned flags;
    int sfunc, dfunc;           /* blend factors */
    int ga;                     /* source global alpha */
    int cl, ct, cr, cb;         /* clipping rectangle */
    int csc;                    /* 0: none, 1: channel swap, 2: identity */
    int clrcolor;               /* K_CLEAR */
    int warp;                   /* enum warp, W_NONE: no warp */
};

/* Warp coordinate buffers: how they are generated and in which format */
enum warp {
    W_NONE,
    W_PNT_IDENT,                /* PNT, 32 bpp: identity */
    W_PNT_SHIFT,                /* PNT, 32 bpp: fractional shift */
    W_PNT_ZOOM,                 /* PNT, 32 bpp: non-dyadic magnification */
    W_PNT_BARREL,               /* PNT, 32 bpp: mild barrel distortion */
    W_PNT_OUT,                  /* PNT, 32 bpp: samples beyond every edge */
    W_PNT_ROT,                  /* PNT, 32 bpp: rotation by about 20 deg */
    W_DD_SPARSE,                /* DDPNT, 8 bpp: random +-1 second deltas */
    W_DD_SPARSE2,               /* DDPNT, 8 bpp: other seed, sheared start */
    W_DPNT16,                   /* DPNT, 16 bpp: perturbed identity */
    W_DPNT32,                   /* DPNT, 32 bpp: perturbed identity */
    W_PNT16,                    /* PNT, 16 bpp: small offsets */
};

#define BL(n, s, d, ...) \
    { .name = n, .kind = K_BLIT, .sfmt = s, .dfmt = d, __VA_ARGS__ }
#define BLEND(n, sf, df, ...) \
    BL(n, G2D_RGBA8888, G2D_RGBA8888, .flags = F_BLEND | F_DSTPAT, \
       .sfunc = sf, .dfunc = df, __VA_ARGS__)

#define RGBCASES(L, U) \
    BL("fmt_src_" L, U, G2D_RGBA8888), \
    BL("fmt_dst_" L, G2D_RGBA8888, U)
#define YUVCASES(L, U) \
    BL("fmt_src_" L, U, G2D_RGBA8888), \
    BL("fmt_dst_" L, G2D_RGBA8888, U)

#define PRE G2D_PRE_MULTIPLIED_ALPHA

static const struct tcase cases[] = {
    BL("copy_rgba", G2D_RGBA8888, G2D_RGBA8888),
    BL("copy_rect", G2D_RGBA8888, G2D_RGBA8888,
       .sl = 8, .st = 4, .sr = 40, .sb = 28,
       .dl = 16, .dt = 8, .dr = 48, .db = 32),
    { .name = "clear_full", .kind = K_CLEAR, .dfmt = G2D_RGBA8888,
      .clrcolor = 0xffeeddcc },
    { .name = "clear_rect", .kind = K_CLEAR, .dfmt = G2D_RGBA8888,
      .dl = 8, .dt = 4, .dr = 40, .db = 28, .clrcolor = 0x80332211 },

    BLEND("blend_clear", G2D_ZERO, G2D_ZERO),
    BLEND("blend_src", G2D_ONE, G2D_ZERO),
    BLEND("blend_dst", G2D_ZERO, G2D_ONE),
    BLEND("blend_src_over", G2D_ONE, G2D_ONE_MINUS_SRC_ALPHA),
    BLEND("blend_dst_over", G2D_ONE_MINUS_DST_ALPHA, G2D_ONE),
    BLEND("blend_src_in", G2D_DST_ALPHA, G2D_ZERO),
    BLEND("blend_dst_in", G2D_ZERO, G2D_SRC_ALPHA),
    BLEND("blend_src_out", G2D_ONE_MINUS_DST_ALPHA, G2D_ZERO),
    BLEND("blend_dst_out", G2D_ZERO, G2D_ONE_MINUS_SRC_ALPHA),
    BLEND("blend_src_atop", G2D_DST_ALPHA, G2D_ONE_MINUS_SRC_ALPHA),
    BLEND("blend_dst_atop", G2D_ONE_MINUS_DST_ALPHA, G2D_SRC_ALPHA),
    BLEND("blend_xor", G2D_ONE_MINUS_DST_ALPHA, G2D_ONE_MINUS_SRC_ALPHA),

    BLEND("blend_galpha_ab", G2D_ZERO, G2D_SRC_ALPHA,
          .flags = F_BLEND | F_DSTPAT | F_GALPHA, .ga = 0xab),
    BLEND("blend_galpha_69_over", G2D_ONE, G2D_ONE_MINUS_SRC_ALPHA,
          .flags = F_BLEND | F_DSTPAT | F_GALPHA, .ga = 0x69),
    BLEND("blend_premul_over", G2D_ONE | PRE, G2D_ONE_MINUS_SRC_ALPHA | PRE),
    BLEND("blend_premul_demul", G2D_ONE | PRE,
          G2D_ONE_MINUS_SRC_ALPHA | G2D_DEMULTIPLY_OUT_ALPHA),

    BL("rot90", G2D_RGBA8888, G2D_RGBA8888, .dw = 48, .dh = 64,
       .rot = G2D_ROTATION_90),
    BL("rot180", G2D_RGBA8888, G2D_RGBA8888, .rot = G2D_ROTATION_180),
    BL("rot270", G2D_RGBA8888, G2D_RGBA8888, .dw = 48, .dh = 64,
       .rot = G2D_ROTATION_270),
    BL("flip_h", G2D_RGBA8888, G2D_RGBA8888, .rot = G2D_FLIP_H),
    BL("flip_v", G2D_RGBA8888, G2D_RGBA8888, .rot = G2D_FLIP_V),

    BL("scale_up2x", G2D_RGBA8888, G2D_RGBA8888, .dw = 128, .dh = 96),
    BL("scale_down2x", G2D_RGBA8888, G2D_RGBA8888, .dw = 32, .dh = 24),
    BL("scale_ratio_40x30", G2D_RGBA8888, G2D_RGBA8888, .dw = 40, .dh = 30),
    BL("scale_crop", G2D_RGBA8888, G2D_RGBA8888,
       .sl = 16, .st = 12, .sr = 48, .sb = 36),
    BL("scale_clip", G2D_RGBA8888, G2D_RGBA8888, .dw = 96, .dh = 72,
       .flags = F_CLIP, .cl = 10, .ct = 10, .cr = 70, .cb = 50),
    /* One axis at a time and non-dyadic ratios */
    BL("scale_up_h100", G2D_RGBA8888, G2D_RGBA8888, .dw = 100, .dh = 48),
    BL("scale_up_v75", G2D_RGBA8888, G2D_RGBA8888, .dw = 64, .dh = 75),
    BL("scale_up_100x75", G2D_RGBA8888, G2D_RGBA8888, .dw = 100, .dh = 75),
    BL("scale_up_127x95", G2D_RGBA8888, G2D_RGBA8888, .dw = 127, .dh = 95),
    BL("scale_up_65x49", G2D_RGBA8888, G2D_RGBA8888, .dw = 65, .dh = 49),
    BL("scale_down_h50", G2D_RGBA8888, G2D_RGBA8888, .dw = 50, .dh = 48),
    BL("scale_down_v37", G2D_RGBA8888, G2D_RGBA8888, .dw = 64, .dh = 37),
    BL("scale_down_50x37", G2D_RGBA8888, G2D_RGBA8888, .dw = 50, .dh = 37),
    BL("scale_down_21x16", G2D_RGBA8888, G2D_RGBA8888, .dw = 21, .dh = 16),
    BL("scale_down_63x47", G2D_RGBA8888, G2D_RGBA8888, .dw = 63, .dh = 47),
    BL("scale_mix_100x30", G2D_RGBA8888, G2D_RGBA8888, .dw = 100, .dh = 30),
    BL("scale_mix_30x75", G2D_RGBA8888, G2D_RGBA8888, .dw = 30, .dh = 75),
    BL("scale_src_nv12_up", G2D_NV12, G2D_RGBA8888, .dw = 96, .dh = 72),
    BL("scale_src_nv12_down", G2D_NV12, G2D_RGBA8888, .dw = 40, .dh = 30),
    BL("scale_src_yuyv_up", G2D_YUYV, G2D_RGBA8888, .dw = 96, .dh = 72),
    BL("scale_src_i420_up", G2D_I420, G2D_RGBA8888, .dw = 100, .dh = 75),
    BL("scale_crop_odd", G2D_RGBA8888, G2D_RGBA8888, .dw = 96, .dh = 72,
       .sl = 5, .st = 3, .sr = 38, .sb = 29,
       .dl = 7, .dt = 9, .dr = 87, .db = 70),

    RGBCASES("rgba8888", G2D_RGBA8888),
    RGBCASES("bgra8888", G2D_BGRA8888),
    RGBCASES("argb8888", G2D_ARGB8888),
    RGBCASES("abgr8888", G2D_ABGR8888),
    RGBCASES("rgbx8888", G2D_RGBX8888),
    RGBCASES("bgrx8888", G2D_BGRX8888),
    RGBCASES("xrgb8888", G2D_XRGB8888),
    RGBCASES("xbgr8888", G2D_XBGR8888),
    RGBCASES("rgb888", G2D_RGB888),
    RGBCASES("bgr888", G2D_BGR888),
    RGBCASES("rgb565", G2D_RGB565),
    RGBCASES("bgr565", G2D_BGR565),

    YUVCASES("yuyv", G2D_YUYV),
    YUVCASES("yvyu", G2D_YVYU),
    YUVCASES("uyvy", G2D_UYVY),
    YUVCASES("vyuy", G2D_VYUY),
    YUVCASES("nv12", G2D_NV12),
    YUVCASES("nv21", G2D_NV21),
    YUVCASES("nv16", G2D_NV16),
    YUVCASES("nv61", G2D_NV61),
    YUVCASES("i420", G2D_I420),
    YUVCASES("yv12", G2D_YV12),

    BL("csc_nv12_swap", G2D_NV12, G2D_RGBA8888, .flags = F_CSC, .csc = 1),
    BL("csc_nv12_identity", G2D_NV12, G2D_RGBA8888, .flags = F_CSC, .csc = 2),
    BL("csc_yuyv_swap", G2D_YUYV, G2D_RGBA8888, .flags = F_CSC, .csc = 1),

    /* G2D_BLUR: accepted or not, and does it change the output */
    BL("blur_copy", G2D_RGBA8888, G2D_RGBA8888, .flags = F_BLUR),
    BL("blur_scale_up2x", G2D_RGBA8888, G2D_RGBA8888, .dw = 128, .dh = 96,
       .flags = F_BLUR),
    BL("blur_scale_down2x", G2D_RGBA8888, G2D_RGBA8888, .dw = 32, .dh = 24,
       .flags = F_BLUR),
    BLEND("blend_galpha_80_over", G2D_ONE, G2D_ONE_MINUS_SRC_ALPHA,
          .flags = F_BLEND | F_DSTPAT | F_GALPHA, .ga = 0x80),
    BL("blur_blend_ga", G2D_RGBA8888, G2D_RGBA8888,
       .flags = F_BLEND | F_DSTPAT | F_GALPHA | F_BLUR,
       .sfunc = G2D_ONE, .dfunc = G2D_ONE_MINUS_SRC_ALPHA, .ga = 0x80),

    /* G2D_WARPING with a coordinate layer (see enum warp) */
    BL("warp_pnt_ident", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_IDENT),
    BL("warp_pnt_shift", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_SHIFT),
    BL("warp_pnt_zoom", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_ZOOM),
    BL("warp_pnt_barrel", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_BARREL),
    BL("warp_pnt_out", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_OUT),
    BL("warp_pnt_rot", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_ROT),
    BL("warp_pnt_bgra", G2D_BGRA8888, G2D_BGRA8888, .warp = W_PNT_BARREL),
    BL("warp_pnt_rgb565", G2D_RGBA8888, G2D_RGB565, .warp = W_PNT_BARREL),
    /* libg2d wants source and destination rectangles and coordinates equal */
    BL("warp_pnt_crop", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_SHIFT,
       .sl = 8, .st = 4, .sr = 40, .sb = 28,
       .dl = 16, .dt = 8, .dr = 48, .db = 32),
    BL("warp_pnt_dstrect", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT_ROT,
       .dw = 128, .dh = 96, .dl = 16, .dt = 8, .dr = 80, .db = 56),
    BL("warp_dd_sparse", G2D_RGBA8888, G2D_RGBA8888, .warp = W_DD_SPARSE),
    BL("warp_dd_sparse2", G2D_RGBA8888, G2D_RGBA8888, .warp = W_DD_SPARSE2),
    BL("warp_dpnt16", G2D_RGBA8888, G2D_RGBA8888, .warp = W_DPNT16),
    BL("warp_dpnt32", G2D_RGBA8888, G2D_RGBA8888, .warp = W_DPNT32),
    BL("warp_pnt16", G2D_RGBA8888, G2D_RGBA8888, .warp = W_PNT16),
};

/* ------------------------------------------------- warp coordinate layer */

#define COORD_ALLOC 16384       /* >= 64*48*4 */

/* A coordinate in 1/16 pixel units, as the PNT formats store it. */
static int16_t clamp16(int v)
{
    return v < -32768 ? -32768 : v > 32767 ? 32767 : v;
}

/* Sample point (x16, y16) in 1/16 pixel units of output pixel (x, y). */
static void warp_point(int kind, int x, int y, int w, int h, int *x16,
                       int *y16)
{
    int dx = x * 2 - (w - 1), dy = y * 2 - (h - 1);
    int r2 = dx * dx + dy * dy, f;

    switch (kind) {
    case W_PNT_SHIFT:
        *x16 = x * 16 + 8 + 5;
        *y16 = y * 16 + 8 + 11;
        break;
    case W_PNT_ZOOM:
        *x16 = x * 13 + 8;
        *y16 = y * 11 + 8;
        break;
    case W_PNT_BARREL:
        f = 1024 + r2 / 24;
        *x16 = (w - 1) * 8 + 8 + dx * 8 * f / 1024;
        *y16 = (h - 1) * 8 + 8 + dy * 8 * f / 1024;
        break;
    case W_PNT_OUT:
        *x16 = x * 24 - 160;
        *y16 = y * 24 - 120;
        break;
    case W_PNT_ROT:
        *x16 = (w - 1) * 8 + 8 + ((dx * 962 - dy * 350) * 8 >> 10);
        *y16 = (h - 1) * 8 + 8 + ((dx * 350 + dy * 962) * 8 >> 10);
        break;
    default:
        *x16 = x * 16 + 8;
        *y16 = y * 16 + 8;
        break;
    }
}

/* Fill the coordinate buffer for a w x h output and describe it. */
static void gen_warp(int kind, int w, int h, uint8_t *buf,
                     struct g2d_warp_coordinates *c)
{
    int x, y;

    memset(buf, 0, COORD_ALLOC);
    c->width = w;
    c->height = h;
    c->format = G2D_WARP_MAP_PNT;
    c->bpp = 32;
    switch (kind) {
    case W_DD_SPARSE:
    case W_DD_SPARSE2:
        c->format = G2D_WARP_MAP_DDPNT;
        c->bpp = 8;
        rng_seed(kind == W_DD_SPARSE ? 0x5eed1u : 0x77aa33u);
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                uint32_t r = rng_next();
                uint8_t nx = (r & 7) == 0 ? 1 : (r & 7) == 1 ? 0xf : 0;
                uint8_t ny = ((r >> 8) & 7) == 0 ? 1 :
                             ((r >> 8) & 7) == 1 ? 0xf : 0;

                buf[y * w + x] = (nx << 4) | ny;
            }
        }
        if (kind == W_DD_SPARSE) {
            c->arb_start_x = 16;
            c->arb_start_y = 0x1ffff0;          /* -16 (16.5) */
            c->arb_delta_xx = 0x20;
            c->arb_delta_xy = 0;
            c->arb_delta_yx = 0;
            c->arb_delta_yy = 0x20;
        } else {
            c->arb_start_x = 0x1f;
            c->arb_start_y = 0x1ffffc;
            c->arb_delta_xx = 0x22;
            c->arb_delta_xy = 0xfa;
            c->arb_delta_yx = 0xfa;
            c->arb_delta_yy = 0x24;
        }
        break;
    case W_DPNT16:
    case W_DPNT32:
        c->format = G2D_WARP_MAP_DPNT;
        c->bpp = kind == W_DPNT16 ? 16 : 32;
        rng_seed(0xd01d01u);
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                int vx = x ? 16 : 0, vy = x ? 0 : 16;

                if (!(rng_next() & 3)) {
                    vx += (int)(rng_next() % 5) - 2;
                    vy += (int)(rng_next() % 5) - 2;
                }
                if (kind == W_DPNT16) {
                    ((uint16_t *)buf)[y * w + x] =
                        ((vx & 0xff) << 8) | (vy & 0xff);
                } else {
                    ((uint32_t *)buf)[y * w + x] =
                        ((uint32_t)(vx & 0xffff) << 16) | (vy & 0xffff);
                }
            }
        }
        c->arb_start_x = 16;
        c->arb_start_y = 0x1ffff0;
        break;
    case W_PNT16:
        c->bpp = 16;
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                int x16 = (x & 7) * 16 + 8 + ((x >> 3) & 1) * 3;
                int y16 = (y & 7) * 16 + 8 + 5;

                ((uint16_t *)buf)[y * w + x] =
                    ((x16 & 0xff) << 8) | (y16 & 0xff);
            }
        }
        break;
    default:
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                int x16, y16;

                warp_point(kind, x, y, w, h, &x16, &y16);
                ((uint32_t *)buf)[y * w + x] =
                    ((uint32_t)(uint16_t)clamp16(x16) << 16) |
                    (uint16_t)clamp16(y16);
            }
        }
        break;
    }
}

/* ---------------------------------------------------------------- runner */

static void setup_surface(struct g2d_surface *s, int fmt, struct g2d_buf *b,
                          int w, int h, int l, int t, int r, int bt)
{
    size_t off[3], size;
    int i;

    memset(s, 0, sizeof(*s));
    fmt_layout(fmt, w, h, off, &size);
    s->format = fmt;
    for (i = 0; i < 3; i++) {
        s->planes[i] = b->buf_paddr + off[i];
    }
    s->left = l;
    s->top = t;
    s->right = r ? r : w;
    s->bottom = bt ? bt : h;
    s->stride = w;
    s->width = w;
    s->height = h;
    s->blendfunc = G2D_ONE;
    s->global_alpha = 0xff;
    s->rot = G2D_ROTATION_0;
}

static int dump_file_ext(const char *dir, const char *name, const char *ext,
                         const void *data, size_t len)
{
    char path[512];
    FILE *f;
    int ok;

    snprintf(path, sizeof(path), "%s/%s%s", dir, name, ext);
    f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "%s: %s\n", path, strerror(errno));
        return -1;
    }
    ok = fwrite(data, 1, len, f) == len;
    ok = fclose(f) == 0 && ok;
    return ok ? 0 : -1;
}

static int dump_file(const char *dir, const char *name, const void *data,
                     size_t len)
{
    return dump_file_ext(dir, name, ".raw", data, len);
}

/* Run one case. Returns 0 on success, nonzero libg2d/host error code. */
static int run_case(const struct tcase *c, struct g2d_buf *sbuf,
                    struct g2d_buf *dbuf, struct g2d_buf *cbuf,
                    const char *outdir)
{
    static const unsigned csc_swap[16] = {
        0x00, 0xff, 0x00, 0x00,  0xff, 0x00, 0x00, 0x00,
        0x00, 0x00, 0xff, 0x00,  0x00, 0x00, 0x00, 0xff,
    };
    static const unsigned csc_ident[16] = {
        0xff, 0x00, 0x00, 0x00,  0x00, 0xff, 0x00, 0x00,
        0x00, 0x00, 0xff, 0x00,  0x00, 0x00, 0x00, 0xff,
    };
    struct g2d_surface src, dst;
    void *h = NULL;
    size_t off[3], dsize;
    int dw = c->dw ? c->dw : SW, dh = c->dh ? c->dh : SH;
    int rc = 0, blend_on = 0, ga_on = 0, blur_on = 0, warp_on = 0;

    if (c->kind == K_BLIT) {
        if (is_yuv(c->sfmt)) {
            fill_src_yuv(c->sfmt, sbuf->buf_vaddr, SW);
        } else {
            fill_src_rgb(c->sfmt, sbuf->buf_vaddr, SW);
        }
        if (g2d_cache_op(sbuf, G2D_CACHE_FLUSH)) {
            return -2;
        }
    }
    if (c->flags & F_DSTPAT) {
        fill_dst_pattern(dbuf->buf_vaddr, dw, dh);
    } else {
        memset(dbuf->buf_vaddr, DST_FILL, DST_ALLOC);
    }
    if (g2d_cache_op(dbuf, G2D_CACHE_FLUSH)) {
        return -2;
    }
    if (getenv("G2D_REF_DUMP_INPUTS")) {
        /* Optional: save the inputs next to the result for offline fits. */
        fmt_layout(c->dfmt, dw, dh, off, &dsize);
        dump_file_ext(outdir, c->name, ".dst0.raw", dbuf->buf_vaddr, dsize);
        if (c->kind == K_BLIT) {
            dump_file_ext(outdir, c->name, ".src.raw", sbuf->buf_vaddr,
                          SRC_ALLOC);
        }
    }

    if (g2d_open(&h) || !h) {
        return -3;
    }
    setup_surface(&src, c->sfmt, sbuf, SW, SH, c->sl, c->st, c->sr, c->sb);
    setup_surface(&dst, c->dfmt, dbuf, dw, dh, c->dl, c->dt, c->dr, c->db);
    dst.rot = c->rot;
    dst.clrcolor = c->clrcolor;
    if (c->flags & F_BLEND) {
        src.blendfunc = c->sfunc;
        dst.blendfunc = c->dfunc;
    }
    if (c->flags & F_GALPHA) {
        src.global_alpha = c->ga;
    }

    if ((c->flags & F_BLEND) && !(rc = g2d_enable(h, G2D_BLEND))) {
        blend_on = 1;
    }
    if (!rc && (c->flags & F_GALPHA) && !(rc = g2d_enable(h, G2D_GLOBAL_ALPHA))) {
        ga_on = 1;
    }
    if (!rc && (c->flags & F_BLUR)) {
        rc = g2d_enable(h, G2D_BLUR);
        blur_on = !rc;
    }
    if (!rc && (c->flags & F_CLIP)) {
        rc = g2d_set_clipping(h, c->cl, c->ct, c->cr, c->cb);
    }
    if (!rc && (c->flags & F_CSC)) {
        rc = g2d_set_csc_matrix(h, c->csc == 1 ? csc_swap : csc_ident);
    }
    if (!rc && c->warp) {
        struct g2d_warp_coordinates wc;
        int ww = (c->sr ? c->sr : SW) - c->sl;
        int wh = (c->sb ? c->sb : SH) - c->st;

        memset(&wc, 0, sizeof(wc));
        gen_warp(c->warp, ww, wh, cbuf->buf_vaddr, &wc);
        wc.addr = cbuf->buf_paddr;
        if (g2d_cache_op(cbuf, G2D_CACHE_FLUSH)) {
            rc = -2;
        }
        if (!rc) {
            rc = g2d_enable(h, G2D_WARPING);
            warp_on = !rc;
        }
        if (!rc) {
            rc = g2d_set_warp_coordinates(h, &wc);
        }
    }
    if (!rc) {
        rc = c->kind == K_CLEAR ? g2d_clear(h, &dst) : g2d_blit(h, &src, &dst);
    }
    if (!rc) {
        rc = g2d_finish(h);
    }
    if (warp_on) {
        g2d_disable(h, G2D_WARPING);
    }
    if (blur_on) {
        g2d_disable(h, G2D_BLUR);
    }
    if (ga_on) {
        g2d_disable(h, G2D_GLOBAL_ALPHA);
    }
    if (blend_on) {
        g2d_disable(h, G2D_BLEND);
    }
    g2d_close(h);
    if (rc) {
        return rc;
    }

    if (g2d_cache_op(dbuf, G2D_CACHE_INVALIDATE)) {
        return -2;
    }
    fmt_layout(c->dfmt, dw, dh, off, &dsize);
    return dump_file(outdir, c->name, dbuf->buf_vaddr, dsize) ? -4 : 0;
}

int main(int argc, char **argv)
{
    struct g2d_buf *sbuf, *dbuf, *cbuf;
    void *main_h = NULL;
    size_t i;
    int avail = 0;

    if (argc != 2) {
        fprintf(stderr, "usage: %s <outdir>\n", argv[0]);
        return 2;
    }
    if (mkdir(argv[1], 0755) && errno != EEXIST) {
        fprintf(stderr, "mkdir %s: %s\n", argv[1], strerror(errno));
        return 2;
    }
    gen_patterns();

    /* Keep one handle open for the whole run; each case uses its own. */
    if (g2d_open(&main_h) || !main_h) {
        fprintf(stderr, "g2d_open failed\n");
        return 1;
    }
    if (!g2d_query_feature(main_h, G2D_DST_YUV, &avail)) {
        fprintf(stderr, "feature G2D_DST_YUV: %d\n", avail);
    }
    {
        int cap = -1;

        g2d_query_cap(main_h, G2D_BLUR, &cap);
        fprintf(stderr, "cap G2D_BLUR enabled before: %d\n", cap);
        fprintf(stderr, "enable rc: %d\n", g2d_enable(main_h, G2D_BLUR));
        g2d_query_cap(main_h, G2D_BLUR, &cap);
        fprintf(stderr, "cap G2D_BLUR enabled after: %d\n", cap);
        g2d_disable(main_h, G2D_BLUR);
    }
    sbuf = g2d_alloc(SRC_ALLOC, 1);
    dbuf = g2d_alloc(DST_ALLOC, 1);
    cbuf = g2d_alloc(COORD_ALLOC, 1);
    if (!sbuf || !dbuf || !cbuf) {
        fprintf(stderr, "g2d_alloc failed\n");
        if (sbuf) {
            g2d_free(sbuf);
        }
        if (dbuf) {
            g2d_free(dbuf);
        }
        if (cbuf) {
            g2d_free(cbuf);
        }
        g2d_close(main_h);
        return 1;
    }

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int rc = run_case(&cases[i], sbuf, dbuf, cbuf, argv[1]);
        char path[512];

        if (rc) {
            snprintf(path, sizeof(path), "%s/%s.raw", argv[1], cases[i].name);
            unlink(path);
            printf("%s UNSUPPORTED %d\n", cases[i].name, rc);
        } else {
            printf("%s OK\n", cases[i].name);
        }
        fflush(stdout);
    }

    g2d_free(sbuf);
    g2d_free(dbuf);
    g2d_free(cbuf);
    g2d_close(main_h);
    return 0;
}
