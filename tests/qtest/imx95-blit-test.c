/*
 * QTest for the i.MX 95 DPU 2D blit engine (hw/misc/imx95_dpu.c).
 *
 * Copyright (c) 2026, Kyle Fox
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Drives the blit datapath with no kernel: push a Command Sequencer HIF program
 * (the same word stream the dpu95-blit DRM render node submits) that configures
 * the FetchDecode9 source / Store9 destination and triggers the blit, then
 * checks the destination buffer in guest RAM. The register programming follows
 * what libg2d-dpu submits: the blit size is FetchDecode9's frame, a
 * sub-rectangle is addressed through the source / destination base addresses
 * with the buffer dimensions left at the whole buffer. The blit starts on
 * STORE9_START, after STORE9_TRIGGER.SYNC_TRIGGER has loaded the shadow
 * registers, and is followed by TRIGGER_SEQUENCE_COMPLETE. The last tests
 * cover the sequencer itself: status, opcodes, start condition and the Store9
 * interrupts.
 */

#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "libqtest-single.h"

#define DPU_BASE          0x4b400000ULL

#define CMDSEQ_HIF        0x10000
#define CMDSEQ_LOCKUNLOCK 0x10180
#define CMDSEQ_LOCKSTATUS 0x10184
#define CMDSEQ_BUFSIZE    0x10190
#define CMDSEQ_CONTROL    0x10198
#define CMDSEQ_STATUS     0x1019c
#define COMCTRL_ENABLE0   0x1008
#define COMCTRL_ENABLE1   0x100c
#define COMCTRL_PRESET1   0x1018
#define COMCTRL_CLEAR0    0x1020
#define COMCTRL_CLEAR1    0x1024
#define COMCTRL_STATUS0   0x102c
#define COMCTRL_STATUS1   0x1030
/* The sequencer reaches the ComCtrl interrupt registers 64 KiB higher too. */
#define SEQ_CLEAR0        0x11020

/* Store9 events: ComCtrl status bits 0..2; the ComCtrl SW0 event is 54. */
#define EV_SHDLOAD        (1u << 0)
#define EV_FRAMECOMPLETE  (1u << 1)
#define EV_SEQCOMPLETE    (1u << 2)
#define EV_SW0            54
#define EV_SW0_BIT        (1u << (EV_SW0 - 32))
/* SYNC instruction: event id in [7:0], level to wait for in bit 8. */
#define SYNC(id, level)   (0x20000000u | ((level) << 8) | (id))

#define STATUS_IDLE       0x40000000u
#define STATUS_FIFOEMPTY  0x01000000u
#define STATUS_SPACE      0x0001ffffu

#define IRQSTEER_BASE     0x4b0b0000ULL

#define FD9_BASEADDRESS0  0x90028
#define FD9_SRCBUFATTR0   0x90038
#define FD9_SRCBUFDIM0    0x9003c
#define FD9_CONSTCOLOR0   0x90054
#define FD9_LAYERPROP0    0x90058
#define FD9_LAYEROFFSET0  0x90048
#define FD9_CCBITS0       0x90040
#define FD9_CCSHIFT0      0x90044
#define FD9_FRAMEDIM      0x90060
#define FD9_RESAMPLING    0x90064
#define SRCBUF_ENABLE     (1u << 31)

/*
 * YUV: FetchDecode9 converts a YUV source (LAYERPROPERTY mode [18:17], 2 =
 * full-range BT.601) and takes its chroma planes from FetchEco9; Store9 turns
 * the frame into YUV (CONTROL conversion mode [17:16], raster mode [19:18]).
 */
#define FD9_CONTROL       0x90070
#define FD9_DYNAMIC       0x91008
#define LP_YUV601F        (2u << 17)
#define FD9_PACKED_YUV422 0x24          /* RasterMode YUV422, interpolate */
#define FD9_COMPPACK      0x28          /* chroma from the unit in DYNAMIC */
#define LINK_FETCHECO9    0x07

#define FE9_BASEADDRESS0  0xa0010
#define FE9_SRCBUFATTR0   0xa0020
#define FE9_SRCBUFDIM0    0xa0024
#define FE9_CCBITS0       0xa0028
#define FE9_CCSHIFT0      0xa002c
#define FE9_LAYEROFFSET0  0xa0030
#define FE9_FRAMEDIM      0xa0048
#define FE9_RESAMPLING    0xa004c

#define STORE9_BASEADDR1  0xe0038
#define STORE9_DSTATTR1   0xe0040
#define STORE9_CONTROL    0xe0064

/* FetchRot9: rotation source and the blend's destination read. */
#define FR9_BASEADDRESS0  0x80020
#define FR9_SRCBUFATTR0   0x80030
#define FR9_SRCBUFDIM0    0x80034
#define FR9_LAYEROFFSET0  0x80040
#define FR9_LAYERPROP0    0x80050
#define FR9_FRAMEDIM      0x80058
#define FR9_RESAMPLING    0x8005c
#define FR9_CCBITS0       0x80038
#define FR9_CCSHIFT0      0x8003c
#define FR9_CLIPOFFSET0   0x80044
#define FR9_CLIPDIM0      0x80048
#define FR9_WARPCONTROL   0x80060
#define FR9_ARBSTARTX     0x8007c
#define FR9_ARBSTARTY     0x80080
#define FR9_ARBDELTA      0x80084
#define FR9_CONTROL       0x80090

/* LAYERPROPERTY alpha controls. */
#define LP_ALPHASRC       (1u << 8)
#define LP_ALPHACONST     (1u << 9)
#define LP_RGBALPHASRC    (1u << 12)
#define LP_RGBALPHACONST  (1u << 13)

/*
 * FRAMERESAMPLING DELTAX [17:12] / DELTAY [23:18] (two fraction bits: +1 = 4,
 * -1 = 0x3c), SWAPDIRECTION [24]; LAYEROFFSET X [14:0] / Y [30:16], signed.
 */
#define RS(dx, dy, swap)  ((((dx) & 0x3f) << 12) | (((dy) & 0x3f) << 18) | \
                           ((uint32_t)(swap) << 24))
#define P1                4
#define M1                0x3c
#define LOFF(x, y)        (((x) & 0x7fff) | (((y) & 0x7fff) << 16))

#define STORE9_BASEADDR0  0xe0020
#define STORE9_DSTATTR0   0xe0030
#define STORE9_DSTDIM     0xe0054
#define STORE9_CCBITS     0xe005c
#define STORE9_CCSHIFT    0xe0060
#define STORE9_TRIGGER    0xe1014
#define STORE9_START      0xe0068
#define STORE9_STATIC     0xe1008
#define SYNC_MODE_AUTO    0x100
#define STORE9_SRCSEL     0xe100c
#define SRCSEL_FETCHROT9  0x05
#define SYNC_TRIGGER      0x01          /* starts the blit */
#define SEQ_COMPLETE      0x10          /* TRIGGER_SEQUENCE_COMPLETE */

/*
 * BlitBlend9: CONTROL MODE [0] (1 = blend, 0 = neutral); one function register
 * per channel (R, G, B, A) with OpenGL factor codes, source [15:0] and
 * destination [31:16]; BLENDMODE1/2 hold the OpenGL equation per channel.
 * DYN CLKEN in [25:24].
 */
#define BLEND9_DYN        0x71008
#define ROP9_DYN          0x41008
#define BLEND9_CONTROL    0x7000c
#define BLEND9_REDFUNC    0x70018
#define BLEND9_MODE1      0x70028
#define BLEND9_MODE2      0x7002c
#define BLEND_FUNC(src, dst) ((src) | ((dst) << 16))
#define GL_ZERO           0x0000
#define GL_ONE            0x0001
#define GL_1_SRC_ALPHA    0x0303
#define GL_FUNC_ADD2      0x80068006u   /* GL_FUNC_ADD for both channels */
#define CLKEN_ON          0x01000000u   /* PIXENGCFG dynamic CLKEN (bit 24) */

/*
 * Scalers: CONTROL MODE [0] = scaling, OUTPUT_SIZE [29:16] = size - 1. libg2d
 * keeps both clocked (CLKEN) and sets MODE only when it scales.
 */
#define HSCALER9_DYN      0xb1008
#define VSCALER9_DYN      0xc1008
#define HSCALER9_CONTROL  0xb0014
#define VSCALER9_CONTROL  0xc0014
#define HSCALER9_SETUP1   0xb000c
#define VSCALER9_SETUP1   0xc000c
#define SCALER_ON(out)    ((((out) - 1) << 16) | 0x111)
/* CONTROL as libg2d programs it: MODE, SCALE_MODE (enlarge), FILTER_MODE */
#define SCALER_CTL(out, up) ((((out) - 1) << 16) | 0x101 | ((up) ? 0x10 : 0))
#define LINK_HSCALER9     0x08
#define LINK_VSCALER9     0x09
#define LINK_FD9          0x03

#define RAM_BASE          0x80000000ULL
#define SRC_GPA           (RAM_BASE + 0x02000000)
#define DST_GPA           (RAM_BASE + 0x03000000)

#define W        8
#define H        8
#define BPP      32
#define BYTESPP  (BPP / 8)
#define STRIDE   (W * BYTESPP)

/*
 * DPU field encodings. STRIDE is bytes-1 [15:0] in both units; BITSPERPIXEL is
 * at [21:16] for the FetchDecode9 source but [31:24] for the Store9 dest.
 * Dimension is (w-1) | (h-1)<<16.
 */
#define ATTR_SRC(stride, bpp)  (((stride) - 1) | ((bpp) << 16))
#define ATTR_DST(stride, bpp)  (((stride) - 1) | ((bpp) << 24))
#define DIM(w, h)              (((w) - 1) | (((h) - 1) << 16))

static void hif(QTestState *qts, uint32_t word)
{
    qtest_writel(qts, DPU_BASE + CMDSEQ_HIF, word);
}

/* HIF "write 1 word" command: opcode, target offset, value. */
static void hif_w1(QTestState *qts, uint32_t off, uint32_t val)
{
    hif(qts, 0x14000001);
    hif(qts, off);
    hif(qts, val);
}

/* HIF "write 2 consecutive words" command (e.g. a 64-bit base address). */
static void hif_w2(QTestState *qts, uint32_t off, uint32_t v0, uint32_t v1)
{
    hif(qts, 0x14000002);
    hif(qts, off);
    hif(qts, v0);
    hif(qts, v1);
}

/*
 * Start the blit and signal the end of the sequence, as libg2d does: trigger
 * the synchronizer, start the frame, wait for the shadow load and clear it,
 * then request and wait for the sequence complete event and clear that.
 */
static void trigger(QTestState *qts)
{
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    hif_w1(qts, STORE9_START, 1);
    hif(qts, SYNC(0, 1));
    hif_w1(qts, SEQ_CLEAR0, EV_SHDLOAD);
    hif_w1(qts, STORE9_TRIGGER, SEQ_COMPLETE);
    hif(qts, SYNC(2, 1));
    hif_w1(qts, SEQ_CLEAR0, EV_SEQCOMPLETE);
}

/* Store9 destination at @gpa, a W x H buffer with the given stride. */
static void set_dst(QTestState *qts, uint64_t gpa)
{
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)gpa, (uint32_t)(gpa >> 32));
    hif_w1(qts, STORE9_DSTATTR0, ATTR_DST(STRIDE, BPP));
    hif_w1(qts, STORE9_DSTDIM, DIM(W, H));
}

/* FetchDecode9 source at @gpa, a W x H buffer, producing a @fw x @fh frame. */
static void set_src(QTestState *qts, uint64_t gpa, int fw, int fh)
{
    hif_w2(qts, FD9_BASEADDRESS0, (uint32_t)gpa, (uint32_t)(gpa >> 32));
    hif_w1(qts, FD9_SRCBUFATTR0, ATTR_SRC(STRIDE, BPP));
    hif_w1(qts, FD9_SRCBUFDIM0, DIM(W, H));
    hif_w1(qts, FD9_FRAMEDIM, DIM(fw, fh));
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE);
}

/* Route the source through BlitBlend9 with @func on all four channels. */
static void set_blend(QTestState *qts, uint32_t func)
{
    hif_w1(qts, BLEND9_DYN, CLKEN_ON);
    hif_w1(qts, BLEND9_CONTROL, 1);
    hif(qts, 0x14000004);
    hif(qts, BLEND9_REDFUNC);
    hif(qts, func);
    hif(qts, func);
    hif(qts, func);
    hif(qts, func);
    hif_w2(qts, BLEND9_MODE1, GL_FUNC_ADD2, GL_FUNC_ADD2);
}

/*
 * Buffer formats: COLORCOMPONENTBITS / COLORCOMPONENTSHIFT hold the width and
 * bit position of R [31:24], G [23:16], B [15:8] and A [7:0].
 */
#define CC(r, g, b, a)    (((r) << 24) | ((g) << 16) | ((b) << 8) | (a))
#define CC_RGBA8888_BITS  CC(8, 8, 8, 8)
#define CC_RGBA8888_SHIFT CC(0, 8, 16, 24)
#define CC_XRGB8888_BITS  CC(8, 8, 8, 0)
#define CC_XRGB8888_SHIFT CC(8, 16, 24, 0)
#define CC_RGB888_BITS    CC(8, 8, 8, 0)
#define CC_RGB888_SHIFT   CC(0, 8, 16, 0)
#define CC_RGB565_BITS    CC(5, 6, 5, 0)
#define CC_RGB565_SHIFT   CC(11, 5, 0, 0)

/* One-row (@n pixel) FetchDecode9 source of format bpp/bits/shift. */
static void set_row_src(QTestState *qts, uint64_t gpa, int n, int bpp,
                        uint32_t bits, uint32_t shift)
{
    hif_w2(qts, FD9_BASEADDRESS0, (uint32_t)gpa, (uint32_t)(gpa >> 32));
    hif_w1(qts, FD9_SRCBUFATTR0, ATTR_SRC(n * bpp / 8, bpp));
    hif_w1(qts, FD9_SRCBUFDIM0, DIM(n, 1));
    hif_w1(qts, FD9_CCBITS0, bits);
    hif_w1(qts, FD9_CCSHIFT0, shift);
    hif_w1(qts, FD9_FRAMEDIM, DIM(n, 1));
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE);
}

/* One-row (@n pixel) Store9 destination of format bpp/bits/shift. */
static void set_row_dst(QTestState *qts, uint64_t gpa, int n, int bpp,
                        uint32_t bits, uint32_t shift)
{
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)gpa, (uint32_t)(gpa >> 32));
    hif_w1(qts, STORE9_DSTATTR0, ATTR_DST(n * bpp / 8, bpp));
    hif_w1(qts, STORE9_DSTDIM, DIM(n, 1));
    hif_w1(qts, STORE9_CCBITS, bits);
    hif_w1(qts, STORE9_CCSHIFT, shift);
}

/*
 * The format tests use pixels 0..7 of row 3 of g2d_ref's input pattern and
 * the bytes an i.MX 95 board produced for them (libg2d on the same data).
 */

/* RGB565 -> RGBA8888 copy: 5 and 6-bit components widen by replication. */
static void test_blit_fmt_rgb565_src(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x60, 0x28, 0x60, 0xe0, 0x61, 0x18, 0x61, 0x00,
        0x62, 0xb8, 0x62, 0xe0, 0x63, 0x48, 0x63, 0xe8,
    };
    static const uint8_t want[] = {
        0x29, 0x0c, 0x00, 0xff, 0xe7, 0x0c, 0x00, 0xff,
        0x18, 0x0c, 0x08, 0xff, 0x00, 0x0c, 0x08, 0xff,
        0xbd, 0x0c, 0x10, 0xff, 0xe7, 0x0c, 0x10, 0xff,
        0x4a, 0x0c, 0x18, 0xff, 0xef, 0x0c, 0x18, 0xff,
    };
    uint8_t got[sizeof(want)];

    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    set_row_src(qts, SRC_GPA, 8, 16, CC_RGB565_BITS, CC_RGB565_SHIFT);
    set_row_dst(qts, DST_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), want, sizeof(want));
    qtest_quit(qts);
}

/* RGBA8888 -> RGB888 store: three bytes per pixel, alpha dropped. */
static void test_blit_fmt_rgb888_dst(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x00, 0x0f, 0x2c, 0x00, 0x04, 0x0f, 0xe5, 0x04,
        0x08, 0x0f, 0x1c, 0x08, 0x0c, 0x0f, 0x00, 0x0c,
        0x10, 0x0f, 0xbb, 0x10, 0x14, 0x0f, 0xe7, 0x14,
        0x18, 0x0f, 0x4a, 0x18, 0x1c, 0x0f, 0xef, 0x1c,
    };
    static const uint8_t want[] = {
        0x00, 0x0f, 0x2c, 0x04, 0x0f, 0xe5, 0x08, 0x0f,
        0x1c, 0x0c, 0x0f, 0x00, 0x10, 0x0f, 0xbb, 0x14,
        0x0f, 0xe7, 0x18, 0x0f, 0x4a, 0x1c, 0x0f, 0xef,
    };
    uint8_t got[sizeof(want) + 4];

    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    set_row_src(qts, SRC_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    set_row_dst(qts, DST_GPA, 8, 24, CC_RGB888_BITS, CC_RGB888_SHIFT);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(want), want, sizeof(want));
    /* nothing is written past the row */
    g_assert_cmphex(got[sizeof(want)], ==, 0xcd);
    qtest_quit(qts);
}

/*
 * XRGB8888 source (alpha width 0) blended over RGBA8888 with SRC_OVER: the
 * absent alpha reads as opaque, so the result is the source colour with
 * alpha 0xff whatever the destination holds.
 */
static void test_blit_fmt_x_src_blend(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x00, 0x00, 0x0f, 0x2c, 0x04, 0x04, 0x0f, 0xe5,
        0x08, 0x08, 0x0f, 0x1c, 0x0c, 0x0c, 0x0f, 0x00,
        0x10, 0x10, 0x0f, 0xbb, 0x14, 0x14, 0x0f, 0xe7,
        0x18, 0x18, 0x0f, 0x4a, 0x1c, 0x1c, 0x0f, 0xef,
    };
    static const uint8_t want[] = {
        0x00, 0x0f, 0x2c, 0xff, 0x04, 0x0f, 0xe5, 0xff,
        0x08, 0x0f, 0x1c, 0xff, 0x0c, 0x0f, 0x00, 0xff,
        0x10, 0x0f, 0xbb, 0xff, 0x14, 0x0f, 0xe7, 0xff,
        0x18, 0x0f, 0x4a, 0xff, 0x1c, 0x0f, 0xef, 0xff,
    };
    uint8_t dst[sizeof(want)], got[sizeof(want)];
    int i;

    for (i = 0; i < (int)sizeof(dst); i += 4) {
        dst[i] = 0x90 + i;
        dst[i + 1] = 0x20 + i;
        dst[i + 2] = 0x55;
        dst[i + 3] = 0x30 + i * 4;               /* translucent destination */
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    qtest_memwrite(qts, DST_GPA, dst, sizeof(dst));
    set_row_src(qts, SRC_GPA, 8, 32, CC_XRGB8888_BITS, CC_XRGB8888_SHIFT);
    /* ALPHASRC on the source, as libg2d sets it for a plain blit */
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC);
    set_row_dst(qts, DST_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    set_blend(qts, BLEND_FUNC(GL_ONE, GL_1_SRC_ALPHA));
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), want, sizeof(want));
    qtest_quit(qts);
}

static void test_blit_fill(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint32_t color = 0x11223344;
    uint8_t pre[W * H * BYTESPP];
    uint8_t got[BYTESPP];
    uint32_t status1;
    int x, y;

    /* dirty the destination first so a no-op blit would be caught */
    memset(pre, 0xa5, sizeof(pre));
    qtest_memwrite(qts, DST_GPA, pre, sizeof(pre));

    /* Configure Store9 dest, set fill colour, trigger, signal done. */
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_CONSTCOLOR0, color);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));
    hif_w1(qts, FD9_LAYERPROP0, 0);             /* source disabled => fill */
    trigger(qts);
    hif_w1(qts, COMCTRL_PRESET1, 0x1);           /* completion SW interrupt */

    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            uint64_t gpa = DST_GPA + y * STRIDE + x * BYTESPP;
            qtest_memread(qts, gpa, got, BYTESPP);
            /* CONSTANTCOLOR0 R[31:24]..A[7:0] -> bytes R,G,B,A */
            g_assert_cmphex(got[0], ==, 0x11);
            g_assert_cmphex(got[1], ==, 0x22);
            g_assert_cmphex(got[2], ==, 0x33);
            g_assert_cmphex(got[3], ==, 0x44);
        }
    }

    status1 = qtest_readl(qts, DPU_BASE + COMCTRL_STATUS1);
    g_assert_cmphex(status1 & 0x1, ==, 0x1);

    qtest_quit(qts);
}

static void test_blit_copy(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t src[W * H * BYTESPP];
    uint8_t dst_pre[W * H * BYTESPP];
    uint8_t got[W * H * BYTESPP];
    int i;

    for (i = 0; i < (int)sizeof(src); i++) {
        src[i] = (uint8_t)(i * 7 + 1);
    }
    memset(dst_pre, 0, sizeof(dst_pre));
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    qtest_memwrite(qts, DST_GPA, dst_pre, sizeof(dst_pre));

    /* Configure FetchDecode9 source (enabled) + Store9 dest, then trigger. */
    set_src(qts, SRC_GPA, W, H);
    set_dst(qts, DST_GPA);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i++) {
        g_assert_cmphex(got[i], ==, src[i]);
    }

    qtest_quit(qts);
}

/*
 * Sub-rectangle copy and fill, the way g2d_basic_test's rectangle cases do it:
 * source 0x55, destination 0xaa, a RW x RH rectangle at (RX, RY). The base
 * addresses point at the rectangle, the buffer dimensions stay W x H and the
 * frame is the rectangle; every pixel outside it must keep 0xaa.
 */
enum { RX = 2, RY = 3, RW = 3, RH = 2 };

static void check_rect(QTestState *qts, uint32_t inside)
{
    uint32_t got[W * H];
    int x, y;

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (y = 0; y < H; y++) {
        for (x = 0; x < W; x++) {
            bool in = x >= RX && x < RX + RW && y >= RY && y < RY + RH;
            g_assert_cmphex(le32_to_cpu(got[y * W + x]), ==,
                            in ? inside : 0xaaaaaaaa);
        }
    }
}

static void test_blit_copy_rect(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint32_t off = RY * STRIDE + RX * BYTESPP;
    uint8_t buf[W * H * BYTESPP];

    memset(buf, 0x55, sizeof(buf));
    qtest_memwrite(qts, SRC_GPA, buf, sizeof(buf));
    memset(buf, 0xaa, sizeof(buf));
    qtest_memwrite(qts, DST_GPA, buf, sizeof(buf));

    set_src(qts, SRC_GPA + off, RW, RH);
    set_dst(qts, DST_GPA + off);
    trigger(qts);
    check_rect(qts, 0x55555555);

    /* The same rectangle as a SRC-mode blend (ONE, ZERO) must match. */
    memset(buf, 0xaa, sizeof(buf));
    qtest_memwrite(qts, DST_GPA, buf, sizeof(buf));
    set_blend(qts, BLEND_FUNC(GL_ONE, GL_ZERO));
    trigger(qts);
    check_rect(qts, 0x55555555);

    qtest_quit(qts);
}

static void test_blit_fill_rect(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t buf[W * H * BYTESPP];

    memset(buf, 0xaa, sizeof(buf));
    qtest_memwrite(qts, DST_GPA, buf, sizeof(buf));

    set_dst(qts, DST_GPA + RY * STRIDE + RX * BYTESPP);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(RW, RH));
    hif_w1(qts, FD9_LAYERPROP0, 0);
    trigger(qts);
    check_rect(qts, 0x44332211);                /* bytes 11 22 33 44 */

    qtest_quit(qts);
}

/*
 * g2d_clear of a whole RGBA8888 buffer: libg2d programs Store9 for 64bpp
 * pixels and a frame half as wide, so each pixel stores the colour twice.
 */
static void test_blit_fill_64bpp(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint32_t got[W * H];
    int i;

    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));

    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)DST_GPA, (uint32_t)(DST_GPA >> 32));
    hif_w1(qts, STORE9_DSTATTR0, ATTR_DST(STRIDE, 64));
    hif_w1(qts, STORE9_DSTDIM, DIM(W, H));
    hif_w1(qts, FD9_CONSTCOLOR0, 0xccddeeff);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W / 2, H));
    hif_w1(qts, FD9_LAYERPROP0, 0);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < W * H; i++) {
        g_assert_cmphex(le32_to_cpu(got[i]), ==, 0xffeeddcc);
    }
    qtest_quit(qts);
}

/*
 * SRC_OVER blend (BlitBlend9): dst = src + dst*(1-src_alpha). Byte order per
 * pixel is R,G,B,A. A half-alpha source over an opaque dest must give the
 * SRC_OVER result (10-bit blend arithmetic) exactly once: the
 * TRIGGER_SEQUENCE_COMPLETE write that follows the blit, and a later command
 * list that holds only that write, must not blend a second time.
 */
static void test_blit_blend(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t src[W * H * BYTESPP], dst[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    /* src = (0x80,0x80,0x80, sa), dst = (0x40,0x40,0x40,0xff). */
    for (i = 0; i < (int)sizeof(src); i += 4) {
        src[i] = src[i + 1] = src[i + 2] = 0x80;
        src[i + 3] = 0x80;                       /* source alpha = 128 */
        dst[i] = dst[i + 1] = dst[i + 2] = 0x40;
        dst[i + 3] = 0xff;
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    qtest_memwrite(qts, DST_GPA, dst, sizeof(dst));

    set_src(qts, SRC_GPA, W, H);
    set_dst(qts, DST_GPA);
    set_blend(qts, BLEND_FUNC(GL_ONE, GL_1_SRC_ALPHA));
    trigger(qts);
    hif_w1(qts, STORE9_TRIGGER, SEQ_COMPLETE);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i += 4) {
        /* colour: 0x80 + 0x40*(1-0x80/255) on the fitted 10-bit path = 0xa0 */
        g_assert_cmphex(got[i], ==, 0xa0);
        g_assert_cmphex(got[i + 1], ==, 0xa0);
        g_assert_cmphex(got[i + 2], ==, 0xa0);
        /* alpha: (0x80*255 + 0xff*127)/255 = 65025/255 = 255 = 0xff */
        g_assert_cmphex(got[i + 3], ==, 0xff);
    }
    qtest_quit(qts);
}

/*
 * DST mode (ZERO, ONE) keeps the destination, and a BlitBlend9 that is clocked
 * in but neutral (CONTROL MODE = 0) passes the source through as a copy.
 */
static void test_blit_blend_dst_neutral(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t src[W * H * BYTESPP], dst[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    for (i = 0; i < (int)sizeof(src); i++) {
        src[i] = (uint8_t)(i * 3 + 7);
        dst[i] = (uint8_t)(i * 5 + 1);
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    qtest_memwrite(qts, DST_GPA, dst, sizeof(dst));

    set_src(qts, SRC_GPA, W, H);
    set_dst(qts, DST_GPA);
    set_blend(qts, BLEND_FUNC(GL_ZERO, GL_ONE));
    trigger(qts);
    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i++) {
        g_assert_cmphex(got[i], ==, dst[i]);
    }

    hif_w1(qts, BLEND9_CONTROL, 0);
    trigger(qts);
    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i++) {
        g_assert_cmphex(got[i], ==, src[i]);
    }
    qtest_quit(qts);
}

/*
 * Scaling blits. The source is g2d_ref's 64x48 RGBA image (R = 4x, G = 5y,
 * B = xorshift noise, A = x ramp) and each case's register programming is what
 * libg2d submitted on the board (SETUP1 = scale factor, CONTROL, routing).
 * The expected result is the SHA-256 of the destination surface, as written
 * by libg2d on an i.MX 95 board (tests/blit/g2d-ref-expected.txt); the
 * surface starts as 0xcd. Clipping is done by libg2d: the source rectangle,
 * destination base and sizes already cover only the clipped part.
 */
typedef struct ScaleCase {
    const char *name;
    int sx, sy, sw, sh;         /* source rectangle */
    int ox, oy, w, h;           /* destination rectangle */
    int surf_w, surf_h;         /* destination surface */
    uint32_t hf, vf;            /* SETUP1 scale factors */
    bool hup, vup, vfirst;      /* enlarging per axis, vertical pass first */
    const char *sha256;         /* board result */
} ScaleCase;

static const ScaleCase scale_cases[] = {
    { "up2x", 0, 0, 64, 48, 0, 0, 128, 96, 128, 96, 0x40000, 0x40000,
      true, true, true,
      "d50b5b9f4af9a045ba581d2b0049b106551cc121fbcb4d2eaa77d3cf743916aa" },
    { "down2x", 0, 0, 64, 48, 0, 0, 32, 24, 32, 24, 0x40000, 0x40000,
      false, false, false,
      "4f9e7cb5f8d132e5755006032e341708a0b1618479cc0f30d70e20feccb24aae" },
    { "ratio 40x30", 0, 0, 64, 48, 0, 0, 40, 30, 40, 30, 0x50000, 0x50000,
      false, false, false,
      "0471d195a800ff24c37c625d42def497b49a3a301a637d3481147529da3b40d6" },
    { "crop", 16, 12, 32, 24, 0, 0, 64, 48, 64, 48, 0x40000, 0x40000,
      true, true, true,
      "e2e93025f6b0b8da643373fda8ae9a7b96205326a491e5b94c30b30c01a3d081" },
    { "clip", 6, 6, 41, 28, 10, 10, 60, 40, 96, 72, 0x57777, 0x5999a,
      true, true, true,
      "c764a523c48643c227d0cb600381458db239c67b465098bf92a7aea0eb48be49" },
    { "up 100x75", 0, 0, 64, 48, 0, 0, 100, 75, 100, 75, 0x51eb8, 0x51eb8,
      true, true, true,
      "9a8643c6ae590b53c4c1bfd21b98a6bf5eb5d1cdd8101bdf7b86dedb7d7c8a60" },
    { "up 127x95", 0, 0, 64, 48, 0, 0, 127, 95, 127, 95, 0x40810, 0x40ac7,
      true, true, true,
      "077e74a73e2dd28e26f44121ed6616dc541722352af68d5e3a4f0fe9332d82c6" },
    { "down 21x16", 0, 0, 64, 48, 0, 0, 21, 16, 21, 16, 0x2a000, 0x2aaab,
      false, false, false,
      "626b60d36ade304802a7156d83161e30ee0f38838bf63545d323fc30b8cd47bc" },
    { "down 63x47", 0, 0, 64, 48, 0, 0, 63, 47, 63, 47, 0x7e000, 0x7d555,
      false, false, false,
      "02b274bca5b278238de3d2a9f10e4b67dd26d32d3eae7873d14bb3edf0adb60f" },
    { "down h 50", 0, 0, 64, 48, 0, 0, 50, 48, 50, 48, 0x64000, 0x80000,
      false, true, false,
      "4cbeb6fead1dafd5e8affa2faabae4bfb5c83a1e36fbc80d8ec2797dfe5c3a5b" },
    { "mixed 100x30", 0, 0, 64, 48, 0, 0, 100, 30, 100, 30, 0x51eb8, 0x50000,
      true, false, true,
      "a402a52ee3607b140e60e986513dfdadaacefe9e8a64f40e1aa9d6319fb0c0d4" },
    { "mixed 30x75", 0, 0, 64, 48, 0, 0, 30, 75, 30, 75, 0x3c000, 0x51eb8,
      false, true, false,
      "05456e7274220f5bab05dc43942b35ec61779b9c6a62ac564672a5ac0e110fba" },
    { "crop odd", 5, 3, 33, 26, 7, 9, 80, 61, 96, 72, 0x34ccd, 0x368eb,
      true, true, true,
      "6fa6d848de72f5520fabff75413691b97a950d7fd7e6b44b6bc5ee875981353f" },
};

static void run_scale_case(const ScaleCase *c)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    enum { SW = 64, SH = 48, SSTRIDE = SW * BYTESPP };
    uint8_t src[SW * SH * BYTESPP];
    uint8_t *dst = g_malloc(c->surf_w * c->surf_h * BYTESPP);
    uint32_t rng = 0x1badf00d;
    uint64_t sbase = SRC_GPA + c->sy * SSTRIDE + c->sx * BYTESPP;
    uint64_t dbase = DST_GPA + (c->oy * c->surf_w + c->ox) * BYTESPP;
    g_autofree char *sum = NULL;

    for (int y = 0; y < SH; y++) {
        for (int x = 0; x < SW; x++) {
            uint8_t *p = &src[(y * SW + x) * BYTESPP];

            rng ^= rng << 13;
            rng ^= rng >> 17;
            rng ^= rng << 5;
            p[0] = x * 4;
            p[1] = y * 5;
            p[2] = rng & 0xff;
            p[3] = x * 255 / (SW - 1);
        }
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(dst, 0xcd, c->surf_w * c->surf_h * BYTESPP);
    qtest_memwrite(qts, DST_GPA, dst, c->surf_w * c->surf_h * BYTESPP);

    hif_w2(qts, FD9_BASEADDRESS0, (uint32_t)sbase, (uint32_t)(sbase >> 32));
    hif_w1(qts, FD9_SRCBUFATTR0, ATTR_SRC(SSTRIDE, BPP));
    hif_w1(qts, FD9_SRCBUFDIM0, DIM(SW, SH));
    hif_w1(qts, FD9_FRAMEDIM, DIM(c->sw, c->sh));
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE);
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)dbase, (uint32_t)(dbase >> 32));
    hif_w1(qts, STORE9_DSTATTR0, ATTR_DST(c->surf_w * BYTESPP, BPP));
    hif_w1(qts, STORE9_DSTDIM, DIM(c->surf_w, c->surf_h));
    /* The first scaler in the chain takes the source, the second the first */
    hif_w1(qts, HSCALER9_DYN, CLKEN_ON | (c->vfirst ? LINK_VSCALER9 :
                                                      LINK_FD9));
    hif_w1(qts, VSCALER9_DYN, CLKEN_ON | (c->vfirst ? LINK_FD9 :
                                                      LINK_HSCALER9));
    hif_w1(qts, HSCALER9_SETUP1, c->hf);
    hif_w1(qts, VSCALER9_SETUP1, c->vf);
    hif_w1(qts, HSCALER9_CONTROL, SCALER_CTL(c->w, c->hup));
    hif_w1(qts, VSCALER9_CONTROL, SCALER_CTL(c->h, c->vup));
    trigger(qts);

    qtest_memread(qts, DST_GPA, dst, c->surf_w * c->surf_h * BYTESPP);
    sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, dst,
                                      c->surf_w * c->surf_h * BYTESPP);
    g_test_message("scale case %s", c->name);
    g_assert_cmpstr(sum, ==, c->sha256);
    g_free(dst);
    qtest_quit(qts);
}

/* Enlarge: bilinear on pixel centres; 2x, a clipped part, odd ratios. */
static void test_blit_scale(void)
{
    static const int idx[] = { 0, 3, 4, 5, 6, 12 };

    for (int i = 0; i < ARRAY_SIZE(idx); i++) {
        run_scale_case(&scale_cases[idx[i]]);
    }
}

/* Shrink: box filter over the span, in one and both directions. */
static void test_blit_scale_down(void)
{
    static const int idx[] = { 1, 2, 7, 8, 9 };

    for (int i = 0; i < ARRAY_SIZE(idx); i++) {
        run_scale_case(&scale_cases[idx[i]]);
    }
}

/* Mixed: one axis enlarged, the other shrunk, either pass order. */
static void test_blit_scale_mixed(void)
{
    static const int idx[] = { 10, 11 };

    for (int i = 0; i < ARRAY_SIZE(idx); i++) {
        run_scale_case(&scale_cases[idx[i]]);
    }
}

/*
 * Global alpha (ALPHACONST + RGBALPHACONST, the constant alpha in
 * CONSTANTCOLOR0 [7:0]) scales colour and alpha of a copied pixel.
 */
static void test_blit_global_alpha(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t src[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    for (i = 0; i < (int)sizeof(src); i += 4) {
        src[i] = 0x80; src[i + 1] = 0x40; src[i + 2] = 0x20; src[i + 3] = 0xff;
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));

    set_src(qts, SRC_GPA, W, H);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x00000080);
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC | LP_ALPHACONST |
                                LP_RGBALPHACONST);
    set_dst(qts, DST_GPA);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i += 4) {
        g_assert_cmphex(got[i], ==, 0x40);       /* 0x80 * 128 / 255 */
        g_assert_cmphex(got[i + 1], ==, 0x20);   /* 0x40 * 128 / 255 */
        g_assert_cmphex(got[i + 2], ==, 0x10);   /* 0x20 * 128 / 255 */
        g_assert_cmphex(got[i + 3], ==, 0x80);   /* 0xff * 128 / 255 */
    }
    qtest_quit(qts);
}

/*
 * Premultiplied SRC_OVER: RGBALPHASRC on the source (FetchDecode9) and on the
 * destination read (FetchRot9) multiplies each colour by its own alpha first.
 */
static void test_blit_premultiplied(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t buf[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    memset(buf, 0x80, sizeof(buf));              /* Cs = As = 0x80 */
    qtest_memwrite(qts, SRC_GPA, buf, sizeof(buf));
    memset(buf, 0xc0, sizeof(buf));              /* Cd = Ad = 0xc0 */
    qtest_memwrite(qts, DST_GPA, buf, sizeof(buf));

    set_src(qts, SRC_GPA, W, H);
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC | LP_RGBALPHASRC);
    hif_w1(qts, FR9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC | LP_RGBALPHASRC);
    set_dst(qts, DST_GPA);
    set_blend(qts, BLEND_FUNC(GL_ONE, GL_1_SRC_ALPHA));
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i += 4) {
        /* Cs' = 0x40, Cd' = 0x90 premultiplied; 10-bit blend gives 0x88 */
        g_assert_cmphex(got[i], ==, 0x88);
        g_assert_cmphex(got[i + 1], ==, 0x88);
        g_assert_cmphex(got[i + 2], ==, 0x88);
        /* (128 * 255 + 192 * 127) / 255 = 223 */
        g_assert_cmphex(got[i + 3], ==, 0xdf);
    }
    qtest_quit(qts);
}

/*
 * Global alpha with a SRC_OVER blend: the source alpha scaled by the constant
 * enters the blend with its 8-bit value times four, not the 0..1024 blend
 * factor (they differ from 128 up). Pixels and expected bytes are libg2d's
 * (g2d_ref blend_galpha_80_over) on an i.MX 95 board, alpha 0xff scaled by
 * 0x80 over destination alphas below 0xff.
 */
static void test_blit_global_alpha_over(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0xfc, 0x05, 0x55, 0xff,  0xfc, 0x0a, 0x5c, 0xff,
        0xfc, 0x0f, 0xa0, 0xff,  0xfc, 0x14, 0x2d, 0xff,
    };
    static const uint8_t dst[] = {
        0x08, 0x7e, 0xba, 0xfd,  0x0a, 0x7e, 0xb7, 0xfa,
        0x12, 0x7e, 0xb4, 0xf7,  0x15, 0x7e, 0xb1, 0xf5,
    };
    static const uint8_t want[] = {
        0x83, 0x41, 0x87, 0xfe,  0x84, 0x43, 0x89, 0xfc,
        0x88, 0x46, 0xaa, 0xfb,  0x89, 0x48, 0x6e, 0xfa,
    };
    uint8_t sbuf[W * H * BYTESPP], dbuf[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    for (i = 0; i < (int)sizeof(sbuf); i++) {
        sbuf[i] = src[i % sizeof(src)];
        dbuf[i] = dst[i % sizeof(dst)];
    }
    qtest_memwrite(qts, SRC_GPA, sbuf, sizeof(sbuf));
    qtest_memwrite(qts, DST_GPA, dbuf, sizeof(dbuf));

    set_src(qts, SRC_GPA, W, H);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x00000080);
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC | LP_ALPHACONST |
                                LP_RGBALPHACONST);
    hif_w1(qts, FR9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC);
    set_dst(qts, DST_GPA);
    set_blend(qts, BLEND_FUNC(GL_ONE, GL_1_SRC_ALPHA));
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (i = 0; i < (int)sizeof(got); i += sizeof(want)) {
        g_assert_cmpmem(got + i, sizeof(want), want, sizeof(want));
    }
    qtest_quit(qts);
}

/*
 * ROP9 clocked into the pipeline the way libg2d does (primary input selected,
 * CONTROL left at its neutral reset value) passes the source through.
 */
static void test_blit_rop9_neutral(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint8_t src[W * H * BYTESPP], got[W * H * BYTESPP];
    int i;

    for (i = 0; i < (int)sizeof(src); i++) {
        src[i] = (uint8_t)(i * 3 + 7);
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));

    set_src(qts, SRC_GPA, W, H);
    hif_w1(qts, ROP9_DYN, CLKEN_ON | 0x06);
    set_dst(qts, DST_GPA);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), src, sizeof(src));
    qtest_quit(qts);
}

/* Source pixel (x, y) holds the word y * W + x; check dst(x, y) == src(f). */
/*
 * YUV tests. Inputs and expected bytes are from libg2d on an i.MX 95 board
 * (g2d_ref's YUV patterns, a few pixels of them): the conversion, the chroma
 * resampling and the plane layouts are the board's.
 */

/*
 * YUYV -> RGBA8888: 8 pixels of row 3, from a 10 pixel buffer so that the
 * odd pixels interpolate between their pair's chroma and the next pair's,
 * also for the last one.
 */
static void test_blit_yuv_packed_src(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x18, 0x15, 0x1a, 0x24, 0x1f, 0x22, 0x20, 0x22,
        0x26, 0x2f, 0x28, 0x2e, 0x29, 0x2d, 0x2b, 0x23,
        0x34, 0x3f, 0x31, 0x28,
    };
    static const uint8_t want[] = {
        0x00, 0x7f, 0x00, 0xff, 0x00, 0x7f, 0x00, 0xff,
        0x00, 0x83, 0x00, 0xff, 0x00, 0x7d, 0x00, 0xff,
        0x00, 0x7d, 0x00, 0xff, 0x00, 0x83, 0x00, 0xff,
        0x00, 0x88, 0x00, 0xff, 0x00, 0x85, 0x00, 0xff,
    };
    uint8_t got[sizeof(want)];

    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    hif_w2(qts, FD9_BASEADDRESS0, (uint32_t)SRC_GPA, 0);
    hif_w1(qts, FD9_SRCBUFATTR0, ATTR_SRC(20, 16));
    hif_w1(qts, FD9_SRCBUFDIM0, DIM(10, 1));
    hif_w1(qts, FD9_CCBITS0, CC(8, 8, 8, 0));
    hif_w1(qts, FD9_CCSHIFT0, CC(0, 8, 8, 0));      /* Y0 U Y1 V */
    hif_w1(qts, FD9_FRAMEDIM, DIM(8, 1));
    hif_w1(qts, FD9_CONTROL, FD9_PACKED_YUV422);
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_YUV601F);
    set_row_dst(qts, DST_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), want, sizeof(want));
    qtest_quit(qts);
}

/*
 * NV12 -> RGBA8888: FetchDecode9 reads the luma, FetchEco9 the interleaved
 * U, V plane at half resolution and replicates it over 2 x 2 pixels. Rows
 * 4 and 5 (one chroma row) of g2d_ref's pattern, pixels 0..7.
 */
static void test_blit_yuv_nv12_src(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t luma[] = {
        0x1d, 0x1b, 0x22, 0x21, 0x26, 0x2b, 0x2f, 0x30,
        0x21, 0x1f, 0x25, 0x29, 0x2d, 0x2a, 0x2c, 0x36,
    };
    static const uint8_t chroma[] = {
        0x1b, 0x33, 0x25, 0x30, 0x26, 0x2c, 0x34, 0x30,
    };
    static const uint8_t want[] = {
        0x00, 0x77, 0x00, 0xff, 0x00, 0x75, 0x00, 0xff,
        0x00, 0x7b, 0x00, 0xff, 0x00, 0x7a, 0x00, 0xff,
        0x00, 0x81, 0x00, 0xff, 0x00, 0x86, 0x00, 0xff,
        0x00, 0x82, 0x00, 0xff, 0x00, 0x83, 0x00, 0xff,
        0x00, 0x7b, 0x00, 0xff, 0x00, 0x79, 0x00, 0xff,
        0x00, 0x7e, 0x00, 0xff, 0x00, 0x82, 0x00, 0xff,
        0x00, 0x88, 0x00, 0xff, 0x00, 0x85, 0x00, 0xff,
        0x00, 0x7f, 0x00, 0xff, 0x00, 0x89, 0x00, 0xff,
    };
    uint8_t got[sizeof(want)];

    qtest_memwrite(qts, SRC_GPA, luma, sizeof(luma));
    qtest_memwrite(qts, SRC_GPA + 0x100, chroma, sizeof(chroma));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    hif_w2(qts, FD9_BASEADDRESS0, (uint32_t)SRC_GPA, 0);
    hif_w1(qts, FD9_SRCBUFATTR0, ATTR_SRC(8, 8));
    hif_w1(qts, FD9_SRCBUFDIM0, DIM(8, 2));
    hif_w1(qts, FD9_CCBITS0, CC(8, 0, 0, 0));       /* Y */
    hif_w1(qts, FD9_CCSHIFT0, 0);
    hif_w1(qts, FD9_FRAMEDIM, DIM(8, 2));
    hif_w1(qts, FD9_CONTROL, FD9_COMPPACK);
    hif_w1(qts, FD9_DYNAMIC, LINK_FETCHECO9);
    hif_w1(qts, FD9_LAYERPROP0, SRCBUF_ENABLE | LP_YUV601F);
    hif_w2(qts, FE9_BASEADDRESS0, (uint32_t)(SRC_GPA + 0x100), 0);
    hif_w1(qts, FE9_SRCBUFATTR0, ATTR_SRC(8, 16));
    hif_w1(qts, FE9_SRCBUFDIM0, DIM(4, 1));
    hif_w1(qts, FE9_CCBITS0, CC(0, 8, 8, 0));       /* U, V */
    hif_w1(qts, FE9_CCSHIFT0, CC(0, 0, 8, 0));
    hif_w1(qts, FE9_FRAMEDIM, DIM(8, 2));
    hif_w1(qts, FE9_RESAMPLING, RS(2, 2, 0));       /* half steps */
    set_row_dst(qts, DST_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), want, sizeof(want));
    qtest_quit(qts);
}

/*
 * RGBA8888 -> NV12: Y in plane 0, U and V interleaved in plane 1, filtered
 * horizontally and averaged over row pairs. Rows 0..3 of g2d_ref's pattern,
 * pixels 0..7.
 */
static void test_blit_yuv_nv12_dst(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x00, 0x00, 0xbb, 0x00, 0x04, 0x00, 0xf6, 0x04,
        0x08, 0x00, 0x83, 0x08, 0x0c, 0x00, 0x1f, 0x0c,
        0x10, 0x00, 0x83, 0x10, 0x14, 0x00, 0xb4, 0x14,
        0x18, 0x00, 0x99, 0x18, 0x1c, 0x00, 0x75, 0x1c,
        0x00, 0x05, 0x43, 0x00, 0x04, 0x05, 0x01, 0x04,
        0x08, 0x05, 0xc2, 0x08, 0x0c, 0x05, 0x67, 0x0c,
        0x10, 0x05, 0xd8, 0x10, 0x14, 0x05, 0x71, 0x14,
        0x18, 0x05, 0x1d, 0x18, 0x1c, 0x05, 0xe8, 0x1c,
        0x00, 0x0a, 0x24, 0x00, 0x04, 0x0a, 0xe4, 0x04,
        0x08, 0x0a, 0xd9, 0x08, 0x0c, 0x0a, 0xd4, 0x0c,
        0x10, 0x0a, 0x34, 0x10, 0x14, 0x0a, 0xc4, 0x14,
        0x18, 0x0a, 0x6b, 0x18, 0x1c, 0x0a, 0x3a, 0x1c,
        0x00, 0x0f, 0x2c, 0x00, 0x04, 0x0f, 0xe5, 0x04,
        0x08, 0x0f, 0x1c, 0x08, 0x0c, 0x0f, 0x00, 0x0c,
        0x10, 0x0f, 0xbb, 0x10, 0x14, 0x0f, 0xe7, 0x14,
        0x18, 0x0f, 0x4a, 0x18, 0x1c, 0x0f, 0xef, 0x1c,
    };
    static const uint8_t want_y[] = {
        0x15, 0x1d, 0x11, 0x07, 0x13, 0x1a, 0x18, 0x15,
        0x0a, 0x04, 0x1b, 0x12, 0x20, 0x15, 0x0d, 0x26,
        0x0a, 0x21, 0x21, 0x21, 0x10, 0x22, 0x19, 0x14,
        0x0d, 0x24, 0x0e, 0x0c, 0x23, 0x29, 0x18, 0x2c,
    };
    static const uint8_t want_uv[] = {
        0xbe, 0x75, 0xbf, 0x79, 0xc3, 0x7c, 0xba, 0x81,
        0xa8, 0x74, 0xc3, 0x73, 0xbf, 0x78, 0xbc, 0x7c,
    };
    uint8_t got[0x100 + sizeof(want_uv)];

    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    set_src(qts, SRC_GPA, 8, 4);
    /* Plane 0: Y (R); plane 1: U (G), V (B) at half resolution both ways */
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)DST_GPA, 0);
    hif_w1(qts, STORE9_DSTATTR0, 7 | (0x2u << 20) | (8u << 24));
    hif_w2(qts, STORE9_BASEADDR1, (uint32_t)(DST_GPA + 0x100), 0);
    hif_w1(qts, STORE9_DSTATTR1, 7 | (0xc6u << 16) | (16u << 24));
    hif_w1(qts, STORE9_DSTDIM, DIM(8, 4));
    hif_w1(qts, STORE9_CCBITS, CC(8, 8, 8, 0));
    hif_w1(qts, STORE9_CCSHIFT, CC(0, 0, 8, 0));    /* U then V: NV12 */
    hif_w1(qts, STORE9_CONTROL, 0x00520000);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(want_y), want_y, sizeof(want_y));
    g_assert_cmpmem(got + 0x100, sizeof(want_uv), want_uv, sizeof(want_uv));
    qtest_quit(qts);
}

/*
 * RGBA8888 -> YUYV: U on the even and V on the odd pixels, both filtered
 * across the neighbours. Row 2 of g2d_ref's pattern, pixels 0..7.
 */
static void test_blit_yuv_packed_dst(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const uint8_t src[] = {
        0x00, 0x0a, 0x24, 0x00, 0x04, 0x0a, 0xe4, 0x04,
        0x08, 0x0a, 0xd9, 0x08, 0x0c, 0x0a, 0xd4, 0x0c,
        0x10, 0x0a, 0x34, 0x10, 0x14, 0x0a, 0xc4, 0x14,
        0x18, 0x0a, 0x6b, 0x18, 0x1c, 0x0a, 0x3a, 0x1c,
    };
    static const uint8_t want[] = {
        0x0a, 0xa7, 0x21, 0x76, 0x21, 0xe9, 0x21, 0x6e,
        0x10, 0xba, 0x22, 0x79, 0x19, 0xb3, 0x14, 0x7e,
    };
    uint8_t got[sizeof(want)];

    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    memset(got, 0xcd, sizeof(got));
    qtest_memwrite(qts, DST_GPA, got, sizeof(got));
    set_row_src(qts, SRC_GPA, 8, 32, CC_RGBA8888_BITS, CC_RGBA8888_SHIFT);
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)DST_GPA, 0);
    hif_w1(qts, STORE9_DSTATTR0, 15 | (0xeu << 20) | (16u << 24));
    hif_w1(qts, STORE9_DSTDIM, DIM(8, 1));
    hif_w1(qts, STORE9_CCBITS, CC(8, 8, 8, 0));
    hif_w1(qts, STORE9_CCSHIFT, CC(0, 8, 8, 0));    /* Y U Y V: YUYV */
    hif_w1(qts, STORE9_CONTROL, 0x00160000);
    trigger(qts);

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    g_assert_cmpmem(got, sizeof(got), want, sizeof(want));
    qtest_quit(qts);
}

static void fill_index(QTestState *qts)
{
    uint32_t src[W * H];

    for (int i = 0; i < W * H; i++) {
        src[i] = cpu_to_le32(i);
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
}

static void check_map(QTestState *qts, int (*map)(int x, int y))
{
    uint32_t got[W * H];

    qtest_memread(qts, DST_GPA, got, sizeof(got));
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            g_assert_cmpuint(le32_to_cpu(got[y * W + x]), ==, map(x, y));
        }
    }
}

static int map_rot180(int x, int y) { return (H - 1 - y) * W + (W - 1 - x); }
static int map_flip_h(int x, int y) { return y * W + (W - 1 - x); }
static int map_flip_v(int x, int y) { return (H - 1 - y) * W + x; }
/* clockwise: dst(x, y) = src(y, H-1-x) resp. src(W-1-y, x) */
static int map_rot90(int x, int y) { return (H - 1 - x) * W + y; }
static int map_rot270(int x, int y) { return x * W + (W - 1 - y); }

/*
 * 180 degrees and flips on FetchDecode9: negative FRAMERESAMPLING deltas with a
 * LAYEROFFSET of -(size - 1) on the mirrored axes, as libg2d programs them.
 */
static void test_blit_mirror(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const struct {
        uint32_t rs, off;
        int (*map)(int x, int y);
    } c[] = {
        { RS(M1, M1, 0), LOFF(-(W - 1), -(H - 1)), map_rot180 },
        { RS(M1, P1, 0), LOFF(-(W - 1), 0), map_flip_h },
        { RS(P1, M1, 0), LOFF(0, -(H - 1)), map_flip_v },
    };

    fill_index(qts);
    set_src(qts, SRC_GPA, W, H);
    set_dst(qts, DST_GPA);
    for (int i = 0; i < ARRAY_SIZE(c); i++) {
        hif_w1(qts, FD9_RESAMPLING, c[i].rs);
        hif_w1(qts, FD9_LAYEROFFSET0, c[i].off);
        trigger(qts);
        check_map(qts, c[i].map);
    }
    qtest_quit(qts);
}

/*
 * 90 and 270 degrees on FetchRot9 (Store9 source select = FetchRot9) with
 * SWAPDIRECTION, here as one strip covering the whole H-line source.
 */
static void test_blit_rotate(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    static const struct {
        uint32_t rs, off;
        int (*map)(int x, int y);
    } c[] = {
        { RS(M1, P1, 1), LOFF(0, -(H - 1)), map_rot90 },
        { RS(P1, M1, 1), LOFF(-(W - 1), 0), map_rot270 },
    };

    fill_index(qts);
    hif_w2(qts, FR9_BASEADDRESS0, (uint32_t)SRC_GPA, (uint32_t)(SRC_GPA >> 32));
    hif_w1(qts, FR9_SRCBUFATTR0, ATTR_SRC(STRIDE, BPP));
    hif_w1(qts, FR9_SRCBUFDIM0, DIM(W, H));
    hif_w1(qts, FR9_FRAMEDIM, DIM(H, W));
    hif_w1(qts, FR9_LAYERPROP0, SRCBUF_ENABLE | LP_ALPHASRC);
    hif_w1(qts, STORE9_SRCSEL, SRCSEL_FETCHROT9);
    set_dst(qts, DST_GPA);
    for (int i = 0; i < ARRAY_SIZE(c); i++) {
        hif_w1(qts, FR9_RESAMPLING, c[i].rs);
        hif_w1(qts, FR9_LAYEROFFSET0, c[i].off);
        trigger(qts);
        check_map(qts, c[i].map);
    }
    qtest_quit(qts);
}

/*
 * Warping: FetchRot9 in arbitrary-warp raster mode samples the source at the
 * points a coordinate layer on FetchEco9 gives (libg2d G2D_WARPING). The
 * source is g2d_ref's 64x48 RGBA image, the coordinate layers are those of
 * g2d_ref's warp cases and the register programming is what libg2d submitted
 * on the board. The expected result is the SHA-256 of the destination surface
 * as libg2d wrote it on an i.MX 95 board (tests/blit/g2d-ref-expected.txt);
 * the surface starts as 0xcd.
 */
enum { WARP_PNT_SHIFT, WARP_PNT_OUT, WARP_DD, WARP_DPNT16 };

typedef struct WarpCase {
    const char *name;
    int kind;
    int cx, cy, w, h;           /* source and destination rectangle (w x h) */
    int dx, dy;                 /* destination position */
    const char *sha256;         /* board result */
} WarpCase;

static const WarpCase warp_cases[] = {
    { "pnt shift", WARP_PNT_SHIFT, 0, 0, 64, 48, 0, 0,
      "0358bdbeabb77244c19c2c57c4156abd0afb8e13592e0367fcf183947d779233" },
    /* samples beyond every edge: transparent black */
    { "pnt out", WARP_PNT_OUT, 0, 0, 64, 48, 0, 0,
      "44cae76d756b726671a2ac968e014f0d27bd717cf1f24ceca5702653a68ec3e5" },
    /* second deltas of a sheared grid */
    { "ddpnt 8 bpp", WARP_DD, 0, 0, 64, 48, 0, 0,
      "a2d32384c3d2e6dbb5350b3e7820564da060832b5038cf1b6d45e89c3db99c05" },
    { "dpnt 16 bpp", WARP_DPNT16, 0, 0, 64, 48, 0, 0,
      "fc4a206e115182577b5130ca23888e0d7ceff66faf764420f9a8c0e99aabe3ac" },
    /* a source rectangle: buffer at its origin, clip window = its size */
    { "pnt crop", WARP_PNT_SHIFT, 8, 4, 32, 24, 16, 8,
      "039520b5ed8fe3cb30642528d7b1177ef3fc069dd56d53a0d586d5b345281ad6" },
};

static uint32_t xorshift32(uint32_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 17;
    *s ^= *s << 5;
    return *s;
}

static void run_warp_case(const WarpCase *c)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    enum { SW = 64, SH = 48, SSTRIDE = SW * BYTESPP };
    enum { COORD_GPA = DST_GPA + 0x100000 };
    uint8_t src[SW * SH * BYTESPP];
    uint8_t dst[SW * SH * BYTESPP];
    uint8_t coord[SW * SH * 4] = { };
    uint32_t rng = 0x1badf00d;
    uint64_t sbase = SRC_GPA + c->cy * SSTRIDE + c->cx * BYTESPP;
    uint64_t dbase = DST_GPA + (c->dy * SW + c->dx) * BYTESPP;
    uint32_t wctl, cbpp, start_x = 0, start_y = 0, delta = 0;
    g_autofree char *sum = NULL;

    for (int y = 0; y < SH; y++) {
        for (int x = 0; x < SW; x++) {
            uint8_t *p = &src[(y * SW + x) * BYTESPP];

            p[0] = x * 4;
            p[1] = y * 5;
            p[2] = xorshift32(&rng) & 0xff;
            p[3] = x * 255 / (SW - 1);
        }
    }

    switch (c->kind) {
    case WARP_DD:
        /* WARPCOORDINATEMODE = DDPNT, 8 bpp, start and first vectors */
        wctl = 0x00050208;
        cbpp = 8;
        start_x = 0x1f;
        start_y = 0x1ffffc;
        delta = 0x24fafa22;
        rng = 0x77aa33;
        for (int i = 0; i < c->w * c->h; i++) {
            uint32_t r = xorshift32(&rng);
            uint8_t nx = (r & 7) == 0 ? 1 : (r & 7) == 1 ? 0xf : 0;
            uint8_t ny = ((r >> 8) & 7) == 0 ? 1 :
                         ((r >> 8) & 7) == 1 ? 0xf : 0;

            coord[i] = (nx << 4) | ny;
        }
        break;
    case WARP_DPNT16:
        /* DPNT: vectors, perturbed identity; (x, y) 4.4 each */
        wctl = 0x00050110;
        cbpp = 16;
        start_x = 16;
        start_y = 0x1ffff0;
        rng = 0xd01d01;
        for (int i = 0; i < c->w * c->h; i++) {
            int vx = i % c->w ? 16 : 0, vy = i % c->w ? 0 : 16;

            if (!(xorshift32(&rng) & 3)) {
                vx += (int)(xorshift32(&rng) % 5) - 2;
                vy += (int)(xorshift32(&rng) % 5) - 2;
            }
            stw_le_p(coord + 2 * i, ((vx & 0xff) << 8) | (vy & 0xff));
        }
        break;
    default:
        /* PNT, 32 bpp: x in the upper half, y in the lower, 1/16 pixel */
        wctl = 0x00050020;
        cbpp = 32;
        for (int y = 0; y < c->h; y++) {
            for (int x = 0; x < c->w; x++) {
                int px, py;

                if (c->kind == WARP_PNT_OUT) {
                    px = x * 24 - 160;
                    py = y * 24 - 120;
                } else {
                    px = x * 16 + 8 + 5;
                    py = y * 16 + 8 + 11;
                }
                stl_le_p(coord + 4 * (y * c->w + x),
                         ((uint32_t)(px & 0xffff) << 16) | (py & 0xffff));
            }
        }
        break;
    }
    qtest_memwrite(qts, SRC_GPA, src, sizeof(src));
    qtest_memwrite(qts, COORD_GPA, coord, sizeof(coord));
    memset(dst, 0xcd, sizeof(dst));
    qtest_memwrite(qts, DST_GPA, dst, sizeof(dst));

    /* FetchRot9: the image */
    hif_w2(qts, FR9_BASEADDRESS0, (uint32_t)sbase, (uint32_t)(sbase >> 32));
    hif_w1(qts, FR9_SRCBUFATTR0, ATTR_SRC(SSTRIDE, BPP));
    hif_w1(qts, FR9_SRCBUFDIM0, DIM(SW, SH));
    hif_w1(qts, FR9_CCBITS0, CC_RGBA8888_BITS);
    hif_w1(qts, FR9_CCSHIFT0, CC_RGBA8888_SHIFT);
    hif_w1(qts, FR9_CLIPDIM0, DIM(c->w, c->h));
    hif_w1(qts, FR9_FRAMEDIM, DIM(c->w, c->h));
    hif_w1(qts, FR9_LAYERPROP0, SRCBUF_ENABLE | (1u << 30) | LP_ALPHASRC);
    hif_w1(qts, FR9_WARPCONTROL, wctl);
    hif_w1(qts, FR9_ARBSTARTX, start_x);
    hif_w1(qts, FR9_ARBSTARTY, start_y);
    hif_w1(qts, FR9_ARBDELTA, delta);
    hif_w1(qts, FR9_CONTROL, 0x0040001a);   /* arbitrary raster, coordinates */
    /* FetchEco9: the coordinate layer */
    hif_w2(qts, FE9_BASEADDRESS0, COORD_GPA, 0);
    hif_w1(qts, FE9_SRCBUFATTR0, ATTR_SRC(c->w * cbpp / 8, cbpp));
    hif_w1(qts, FE9_SRCBUFDIM0, DIM(c->w, c->h));
    hif_w1(qts, FE9_LAYEROFFSET0, 0);
    hif_w1(qts, FE9_FRAMEDIM, DIM(c->w, c->h));
    hif_w1(qts, STORE9_SRCSEL, SRCSEL_FETCHROT9);
    hif_w2(qts, STORE9_BASEADDR0, (uint32_t)dbase, (uint32_t)(dbase >> 32));
    hif_w1(qts, STORE9_DSTATTR0, ATTR_DST(SW * BYTESPP, BPP));
    hif_w1(qts, STORE9_DSTDIM, DIM(SW, SH));
    hif_w1(qts, STORE9_CCBITS, CC_RGBA8888_BITS);
    hif_w1(qts, STORE9_CCSHIFT, CC_RGBA8888_SHIFT);
    trigger(qts);

    qtest_memread(qts, DST_GPA, dst, sizeof(dst));
    sum = g_compute_checksum_for_data(G_CHECKSUM_SHA256, dst, sizeof(dst));
    g_test_message("warp case %s", c->name);
    g_assert_cmpstr(sum, ==, c->sha256);
    qtest_quit(qts);
}

static void test_blit_warp(void)
{
    for (int i = 0; i < ARRAY_SIZE(warp_cases); i++) {
        run_warp_case(&warp_cases[i]);
    }
}

static uint32_t dpu_rd(QTestState *qts, uint32_t off)
{
    return qtest_readl(qts, DPU_BASE + off);
}

static void dpu_wr(QTestState *qts, uint32_t off, uint32_t val)
{
    qtest_writel(qts, DPU_BASE + off, val);
}

/* Registers the sequencer tests write; any plain configuration word will do. */
#define SCRATCH           FD9_CONSTCOLOR0
#define SCRATCH2          0xa0010

/*
 * STATUS: the reset value, the FIFO space following BUFFERSIZE, a sequencer
 * stalled on a SYNC (not idle, words queue up and the space shrinks), the
 * release of the stall by the event, and CONTROL clearing a stalled sequencer.
 */
static void test_cmdseq_status(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");

    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS), ==, 0x41000080);

    /* 64 KiB, as the driver programs it: 16384 words */
    dpu_wr(qts, CMDSEQ_BUFSIZE, 0x4000);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS), ==,
                    STATUS_IDLE | STATUS_FIFOEMPTY | 0x4000);

    /* Wait for SW0: nothing presets it, so the sequencer stalls */
    hif(qts, SYNC(EV_SW0, 1));
    hif_w1(qts, SCRATCH, 0x1234);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS), ==, 0x4000 - 3);
    g_assert_cmphex(dpu_rd(qts, SCRATCH), ==, 0);

    /* The event releases it and the queued write runs */
    dpu_wr(qts, COMCTRL_PRESET1, EV_SW0_BIT);
    g_assert_cmphex(dpu_rd(qts, SCRATCH), ==, 0x1234);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS), ==,
                    STATUS_IDLE | STATUS_FIFOEMPTY | 0x4000);
    /* a SYNC for a level 0 passes once the status is cleared */
    hif(qts, SYNC(EV_SW0, 0));
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, 0);
    dpu_wr(qts, COMCTRL_CLEAR1, EV_SW0_BIT);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, STATUS_IDLE);

    /* CONTROL.CLEAR throws away what a stalled sequencer holds */
    hif(qts, SYNC(EV_SW0, 1));
    hif_w1(qts, SCRATCH, 0x5678);
    dpu_wr(qts, CMDSEQ_CONTROL, 1u << 4);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS), ==,
                    STATUS_IDLE | STATUS_FIFOEMPTY | 0x4000);
    dpu_wr(qts, COMCTRL_PRESET1, EV_SW0_BIT);
    g_assert_cmphex(dpu_rd(qts, SCRATCH), ==, 0x1234);
    qtest_quit(qts);
}

/* LockUnlock: a lock key blocks writes to the sequencer registers. */
static void test_cmdseq_lock(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");

    g_assert_cmphex(dpu_rd(qts, CMDSEQ_LOCKSTATUS), ==, 0);
    dpu_wr(qts, CMDSEQ_LOCKUNLOCK, 0x5651f763);         /* lock */
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_LOCKSTATUS), ==, 1);
    dpu_wr(qts, CMDSEQ_BUFSIZE, 0x4000);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_BUFSIZE), ==, 0x80);
    dpu_wr(qts, CMDSEQ_LOCKUNLOCK, 0x691db936);         /* unlock */
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_LOCKSTATUS), ==, 0);
    dpu_wr(qts, CMDSEQ_BUFSIZE, 0x4000);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_BUFSIZE), ==, 0x4000);
    qtest_quit(qts);
}

/*
 * WRITE with the destination fixed, COPY from memory, CCOPY between
 * registers, NOP, and a CALLed list in memory that ends with RET (the
 * words after the CALL run once it returns).
 */
static void test_cmdseq_opcodes(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint32_t list[] = {
        cpu_to_le32(0x14000001), cpu_to_le32(SCRATCH + 0x1c),
        cpu_to_le32(0xcafe0001), cpu_to_le32(0x10000000),
    };
    uint32_t data[] = {
        cpu_to_le32(0x11111111), cpu_to_le32(0x22222222),
        cpu_to_le32(0x33333333),
    };

    /* WRITE 3 words with the destination fixed: the last one stays */
    hif(qts, 0x16000003);
    hif(qts, SCRATCH);
    hif(qts, 1);
    hif(qts, 2);
    hif(qts, 3);
    g_assert_cmphex(dpu_rd(qts, SCRATCH), ==, 3);
    g_assert_cmphex(dpu_rd(qts, SCRATCH + 4), ==, 0);

    /* COPY 3 words from memory to consecutive registers */
    qtest_memwrite(qts, SRC_GPA, data, sizeof(data));
    hif(qts, 0x08000003);
    hif(qts, (uint32_t)SRC_GPA);
    hif(qts, SCRATCH);
    g_assert_cmphex(dpu_rd(qts, SCRATCH), ==, 0x11111111);
    g_assert_cmphex(dpu_rd(qts, SCRATCH + 4), ==, 0x22222222);
    g_assert_cmphex(dpu_rd(qts, SCRATCH + 8), ==, 0x33333333);

    /* CCOPY 2 registers, and CCOPY with a fixed destination */
    hif(qts, 0x28000002);
    hif(qts, SCRATCH + 4);
    hif(qts, SCRATCH2);
    g_assert_cmphex(dpu_rd(qts, SCRATCH2), ==, 0x22222222);
    g_assert_cmphex(dpu_rd(qts, SCRATCH2 + 4), ==, 0x33333333);
    hif(qts, 0x2a000002);
    hif(qts, SCRATCH);
    hif(qts, SCRATCH2 + 8);
    g_assert_cmphex(dpu_rd(qts, SCRATCH2 + 8), ==, 0x22222222);

    /* NOP, then CALL a list that writes a register and returns */
    qtest_memwrite(qts, DST_GPA, list, sizeof(list));
    hif(qts, 0x00000100);
    hif(qts, 0x0c000000);
    hif(qts, (uint32_t)DST_GPA);
    hif_w1(qts, SCRATCH + 0x20, 0xcafe0002);
    g_assert_cmphex(dpu_rd(qts, SCRATCH + 0x1c), ==, 0xcafe0001);
    g_assert_cmphex(dpu_rd(qts, SCRATCH + 0x20), ==, 0xcafe0002);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, STATUS_IDLE);
    qtest_quit(qts);
}

/* Route a displaymix irqsteer input to the status register and read it. */
static void irqsteer_unmask(QTestState *qts, int line)
{
    /* register order is reversed: line 0..31 is in the last register */
    qtest_writel(qts, IRQSTEER_BASE + 0x4 + 4 * (16 - line / 32 - 1),
                 0xffffffff);
}

static uint32_t irqsteer_status(QTestState *qts, int line)
{
    return qtest_readl(qts, IRQSTEER_BASE + 0x84 + 4 * (16 - line / 32 - 1));
}

/*
 * The Store9 events raise irqsteer inputs 448..450 (shadow load, frame
 * complete, sequence complete) through the ComCtrl enable bits and stay
 * asserted until cleared; the SW events use inputs 1..4.
 */
static void test_blit_store9_irq(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");

    irqsteer_unmask(qts, 448);
    irqsteer_unmask(qts, 1);
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_LAYERPROP0, 0);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));

    /* the events set their status, but without the enable no line rises */
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    hif_w1(qts, STORE9_START, 1);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==,
                    EV_SHDLOAD | EV_FRAMECOMPLETE);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 0);

    dpu_wr(qts, COMCTRL_ENABLE0, EV_SHDLOAD | EV_FRAMECOMPLETE |
                                 EV_SEQCOMPLETE);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 3);
    hif_w1(qts, STORE9_TRIGGER, SEQ_COMPLETE);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 7);

    /* CLEAR through the sequencer's alias drops them one by one */
    hif_w1(qts, SEQ_CLEAR0, EV_SHDLOAD);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 6);
    dpu_wr(qts, COMCTRL_CLEAR0, EV_FRAMECOMPLETE | EV_SEQCOMPLETE);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 0);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, 0);

    /* SW0 follows its enable bit in bank 1, like the driver's fence */
    hif_w1(qts, COMCTRL_PRESET1, EV_SW0_BIT);
    g_assert_cmphex(irqsteer_status(qts, 1) & (1u << 1), ==, 0);
    dpu_wr(qts, COMCTRL_ENABLE1, EV_SW0_BIT);
    g_assert_cmphex(irqsteer_status(qts, 1) & (1u << 1), ==, 1u << 1);
    dpu_wr(qts, COMCTRL_CLEAR1, EV_SW0_BIT);
    g_assert_cmphex(irqsteer_status(qts, 1) & (1u << 1), ==, 0);
    qtest_quit(qts);
}

/*
 * STORE9_START starts the frame; the trigger alone only readies the shadow
 * load. In SINGLE mode (the default) a START without a trigger runs the frame
 * with no shadow load; in AUTO mode every START loads the shadows.
 */
static void test_blit_start_condition(void)
{
    QTestState *qts = qtest_initf("-machine imx95-19x19-evk -accel qtest");
    uint32_t px[W * H];
    int i;

    for (i = 0; i < W * H; i++) {
        px[i] = cpu_to_le32(0xdeadbeef);
    }
    qtest_memwrite(qts, DST_GPA, px, sizeof(px));
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_LAYERPROP0, 0);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));

    /* trigger alone: nothing runs */
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    qtest_memread(qts, DST_GPA, px, sizeof(px));
    g_assert_cmphex(le32_to_cpu(px[0]), ==, 0xdeadbeef);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, 0);

    /* START after it: shadow load, the frame, frame complete */
    hif_w1(qts, STORE9_START, 1);
    qtest_memread(qts, DST_GPA, px, sizeof(px));
    g_assert_cmphex(le32_to_cpu(px[0]), ==, 0x44332211);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==,
                    EV_SHDLOAD | EV_FRAMECOMPLETE);
    dpu_wr(qts, COMCTRL_CLEAR0, 7);

    /* SINGLE mode, no trigger: the frame runs without a shadow load */
    for (i = 0; i < W * H; i++) {
        px[i] = cpu_to_le32(0xdeadbeef);
    }
    qtest_memwrite(qts, DST_GPA, px, sizeof(px));
    hif_w1(qts, STORE9_START, 1);
    qtest_memread(qts, DST_GPA, px, sizeof(px));
    g_assert_cmphex(le32_to_cpu(px[0]), ==, 0x44332211);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, EV_FRAMECOMPLETE);
    dpu_wr(qts, COMCTRL_CLEAR0, 7);

    /* AUTO mode: every START loads the shadows */
    hif_w1(qts, STORE9_STATIC, SYNC_MODE_AUTO);
    hif_w1(qts, STORE9_START, 1);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==,
                    EV_SHDLOAD | EV_FRAMECOMPLETE);
    qtest_quit(qts);
}

/*
 * Timed completion (blit-timing). At 1 MHz an 8x8 fill (2 pixels per clock)
 * takes 32 clocks, 32000 ns; a copy takes 64 clocks.
 */
#define TIMED_ARGS \
    "-machine imx95-19x19-evk -accel qtest " \
    "-global driver=imx95.dpu,property=blit-timing,value=on " \
    "-global driver=imx95.dpu,property=blit-clock-hz,value=1000000"

static uint32_t first_px(QTestState *qts, uint64_t gpa)
{
    uint32_t px;

    qtest_memread(qts, gpa, &px, sizeof(px));
    return le32_to_cpu(px);
}

static void dirty(QTestState *qts, uint64_t gpa, uint8_t v)
{
    uint8_t pre[W * H * BYTESPP];

    memset(pre, v, sizeof(pre));
    qtest_memwrite(qts, gpa, pre, sizeof(pre));
}

/* The output, the events, the interrupt and STATUS follow the timer. */
static void test_blit_timed_completion(void)
{
    QTestState *qts = qtest_init(TIMED_ARGS);

    irqsteer_unmask(qts, 448);
    dpu_wr(qts, COMCTRL_ENABLE0, EV_SHDLOAD | EV_FRAMECOMPLETE);
    dirty(qts, DST_GPA, 0xa5);
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));
    hif_w1(qts, FD9_LAYERPROP0, 0);
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    hif_w1(qts, STORE9_START, 1);

    /* started: the shadow load is signalled, the frame is not done */
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, EV_SHDLOAD);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 1);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, 0);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0xa5a5a5a5);

    qtest_clock_step(qts, 31000);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, EV_SHDLOAD);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, 0);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0xa5a5a5a5);

    qtest_clock_step(qts, 2000);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0x44332211);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==,
                    EV_SHDLOAD | EV_FRAMECOMPLETE);
    g_assert_cmphex(irqsteer_status(qts, 448), ==, 3);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==,
                    STATUS_IDLE);
    qtest_quit(qts);
}

/* The program's SYNCs stall until the blit is done; seq-complete follows it. */
static void test_blit_timed_sync(void)
{
    QTestState *qts = qtest_init(TIMED_ARGS);

    dirty(qts, DST_GPA, 0xa5);
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));
    hif_w1(qts, FD9_LAYERPROP0, 0);
    trigger(qts);
    hif_w1(qts, SCRATCH2, 0x5a5a);          /* behind the seq-complete SYNC */

    /* stalled on the sequence-complete event, the write has not run */
    g_assert_cmphex(dpu_rd(qts, SCRATCH2), ==, 0);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==, 0);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0) & EV_SEQCOMPLETE, ==, 0);
    qtest_clock_step(qts, 10000);
    g_assert_cmphex(dpu_rd(qts, SCRATCH2), ==, 0);

    qtest_clock_step(qts, 30000);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0x44332211);
    g_assert_cmphex(dpu_rd(qts, SCRATCH2), ==, 0x5a5a);
    /* the program cleared the shadow-load and seq-complete events */
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0), ==, EV_FRAMECOMPLETE);
    g_assert_cmphex(dpu_rd(qts, CMDSEQ_STATUS) & STATUS_IDLE, ==,
                    STATUS_IDLE);
    qtest_quit(qts);
}

/* The blit uses the registers latched at START, not later writes. */
static void test_blit_timed_latch(void)
{
    QTestState *qts = qtest_init(TIMED_ARGS);

    dirty(qts, DST_GPA, 0xa5);
    dirty(qts, DST_GPA + 0x1000, 0xa5);
    set_dst(qts, DST_GPA);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x11223344);
    hif_w1(qts, FD9_FRAMEDIM, DIM(W, H));
    hif_w1(qts, FD9_LAYERPROP0, 0);
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    hif_w1(qts, STORE9_START, 1);

    /* the next blit's registers go in while the first one runs */
    set_dst(qts, DST_GPA + 0x1000);
    hif_w1(qts, FD9_CONSTCOLOR0, 0x99887766);

    qtest_clock_step(qts, 40000);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0x44332211);
    g_assert_cmphex(first_px(qts, DST_GPA + 0x1000), ==, 0xa5a5a5a5);

    /* START while busy completes the earlier blit first */
    hif_w1(qts, STORE9_START, 1);
    qtest_clock_step(qts, 40000);
    g_assert_cmphex(first_px(qts, DST_GPA + 0x1000), ==, 0x66778899);
    qtest_quit(qts);
}

/* A copy is counted at one pixel per clock: twice the fill's time. */
static void test_blit_timed_copy(void)
{
    QTestState *qts = qtest_init(TIMED_ARGS);
    uint32_t px[W * H];
    int i;

    for (i = 0; i < W * H; i++) {
        px[i] = cpu_to_le32(0x01020304 + i);
    }
    qtest_memwrite(qts, SRC_GPA, px, sizeof(px));
    dirty(qts, DST_GPA, 0xa5);
    set_dst(qts, DST_GPA);
    set_src(qts, SRC_GPA, W, H);
    hif_w1(qts, STORE9_TRIGGER, SYNC_TRIGGER);
    hif_w1(qts, STORE9_START, 1);

    qtest_clock_step(qts, 63000);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0xa5a5a5a5);
    qtest_clock_step(qts, 2000);
    g_assert_cmphex(first_px(qts, DST_GPA), ==, 0x01020304);
    g_assert_cmphex(dpu_rd(qts, COMCTRL_STATUS0) & EV_FRAMECOMPLETE, ==,
                    EV_FRAMECOMPLETE);
    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("imx95/blit/fill", test_blit_fill);
    qtest_add_func("imx95/blit/fill-rect", test_blit_fill_rect);
    qtest_add_func("imx95/blit/fill-64bpp", test_blit_fill_64bpp);
    qtest_add_func("imx95/blit/copy", test_blit_copy);
    qtest_add_func("imx95/blit/copy-rect", test_blit_copy_rect);
    qtest_add_func("imx95/blit/blend", test_blit_blend);
    qtest_add_func("imx95/blit/blend-dst-neutral", test_blit_blend_dst_neutral);
    qtest_add_func("imx95/blit/scale", test_blit_scale);
    qtest_add_func("imx95/blit/scale_down", test_blit_scale_down);
    qtest_add_func("imx95/blit/scale_mixed", test_blit_scale_mixed);
    qtest_add_func("imx95/blit/global-alpha", test_blit_global_alpha);
    qtest_add_func("imx95/blit/global-alpha-over", test_blit_global_alpha_over);
    qtest_add_func("imx95/blit/rop9-neutral", test_blit_rop9_neutral);
    qtest_add_func("imx95/blit/premultiplied", test_blit_premultiplied);
    qtest_add_func("imx95/blit/mirror", test_blit_mirror);
    qtest_add_func("imx95/blit/rotate", test_blit_rotate);
    qtest_add_func("imx95/blit/warp", test_blit_warp);
    qtest_add_func("imx95/blit/fmt-rgb565-src", test_blit_fmt_rgb565_src);
    qtest_add_func("imx95/blit/fmt-rgb888-dst", test_blit_fmt_rgb888_dst);
    qtest_add_func("imx95/blit/fmt-x-src-blend", test_blit_fmt_x_src_blend);
    qtest_add_func("imx95/blit/yuv-packed-src", test_blit_yuv_packed_src);
    qtest_add_func("imx95/blit/yuv-nv12-src", test_blit_yuv_nv12_src);
    qtest_add_func("imx95/blit/yuv-nv12-dst", test_blit_yuv_nv12_dst);
    qtest_add_func("imx95/blit/yuv-packed-dst", test_blit_yuv_packed_dst);
    qtest_add_func("imx95/blit/cmdseq-status", test_cmdseq_status);
    qtest_add_func("imx95/blit/cmdseq-lock", test_cmdseq_lock);
    qtest_add_func("imx95/blit/cmdseq-opcodes", test_cmdseq_opcodes);
    qtest_add_func("imx95/blit/store9-irq", test_blit_store9_irq);
    qtest_add_func("imx95/blit/start-condition", test_blit_start_condition);
    qtest_add_func("imx95/blit/timed-completion", test_blit_timed_completion);
    qtest_add_func("imx95/blit/timed-sync", test_blit_timed_sync);
    qtest_add_func("imx95/blit/timed-latch", test_blit_timed_latch);
    qtest_add_func("imx95/blit/timed-copy", test_blit_timed_copy);
    return g_test_run();
}
