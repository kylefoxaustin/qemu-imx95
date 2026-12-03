/*
 * NXP i.MX 95 DPU (Display Processing Unit) — framebuffer scanout + 2D blit
 *
 * Copyright (c) 2026, Kyle Fox
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The i.MX 95 display controller is a Socionext display-controller IP (two
 * pixel pipelines plus a 2D blit engine), driven by Linux's dpu95 driver
 * (drivers/gpu/drm/imx/dpu95) through a large register file in one 4 MiB window.
 * This models two functional datapaths and leaves the rest as permission stubs:
 *
 * 1. SCANOUT + COMPOSITING (the display side). FetchLayer units read plane
 *    framebuffers out of guest DRAM, a chain of LayerBlend units composites
 *    them, and the FrameGen times the result out:
 *      - FetchLayer (DPU+0x1d0000 / 0x1e0000): BASEADDRESS(+MSB) = FB address,
 *        SOURCEBUFFERATTRIBUTES (stride+bpp), SOURCEBUFFERDIMENSION (w x h),
 *        LAYERPROPERTY (SOURCEBUFFERENABLE);
 *      - LayerBlend (DPU+0x170000..0x1c0000): PIXENGCFG dynamic routes its two
 *        inputs (a ConstFrame / previous LayerBlend as primary, a plane as
 *        secondary), POSITION places the plane, BLENDCONTROL.ALPHA blends it;
 *      - FrameGen (DPU+0x2b0000): HTCFG1/VTCFG1 (active w/h), FGINCTRL (mode).
 *    On each console refresh we walk the LayerBlend chain bottom-up and
 *    composite the planes (primary + overlays) to the QEMU console, honouring
 *    each LayerBlend's BLENDCONTROL funcs + constant alpha (Porter-Duff; the
 *    opaque path is e2e-validated, the const-alpha path reuses the blit's
 *    g2d-validated factors). The connector chain (pixel-interleaver /
 *    pixel-link / LDB / LVDS PHY / panel) registers a DRM connector when the
 *    dtb enables it, but carries no pixels here.
 *
 * 2. 2D BLIT (the "9"-suffixed pipeline: FetchDecode9 source -> ROP9 /
 *    BlitBlend9 / scalers -> Store9 dest writeback, sequenced by the Command
 *    Sequencer). Linux exposes it as a DRM render node (dpu95-blit.c); a
 *    userspace G2D library submits a CmdSeq HIF program that configures the
 *    pipeline and triggers Store9, and the engine writes the destination buffer
 *    back to DRAM and signals a fence via a ComCtrl SW interrupt. We decode the
 *    HIF command stream, run the configured operation, and write the result:
 *    same-format copy, constant-colour fill, Porter-Duff alpha-blend
 *    (BlitBlend9), bilinear / box-filter scaling (H/VScaler9), rotation
 *    (FetchRot9)
 *    and RGBA<->YUV colour conversion (CSC). qtest coverage in
 *    tests/qtest/imx95-blit-test.c (fill/copy/blend/scale, integrity oracles).
 *    By default a blit completes inside its STORE9_START write. With the
 *    blit-timing property it completes after a delay derived from the
 *    engine's throughput, from a timer (see imx95_blit_start()).
 *    ROP9 is modelled as the neutral passthrough the RM defines for
 *    CONTROL.Mode = 0 (reset): the primary input goes through unchanged. A
 *    trace of every libg2d call the BSP samples make, and of the reference
 *    suite, shows libg2d never writes ROP9_CONTROL or STATICCONTROL and only
 *    clocks ROP9 into the pipeline (dynamic 0x01000006: primary input
 *    selected, secondary and tertiary disabled), so raster operations and
 *    the add / divide-by-two modes are not implemented; a blit that selects
 *    them or a second input is logged as unimplemented. The G2D_BLUR
 *    capability is accepted by libg2d but has no effect on the output of the
 *    DPU back end, so nothing here models blur.
 *
 * The full 4 MiB MMIO is backed by a plain register store (read-back-what-was-
 * written) so the driver's many other writes (layerblend, extdst, etc.) are
 * harmless. Set IMX95_DPU_TRACE=1 to log writes into the FetchLayer/FrameGen
 * blocks and the blit command stream while refining offsets against a live boot.
 */

#include "qemu/osdep.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "qemu/module.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "qom/object.h"
#include "ui/console.h"
#include "ui/pixel_ops.h"
#include "hw/display/framebuffer.h"
#include "system/address-spaces.h"
#include "exec/cpu-common.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "hw/misc/dma-account.h"

#define TYPE_IMX95_DPU "imx95.dpu"
OBJECT_DECLARE_SIMPLE_TYPE(IMX95DPUState, IMX95_DPU)

#define IMX95_DPU_REG_SIZE 0x400000

/* sub-block bases within the DPU MMIO (dpu95-core.c offset tables) */
#define DPU_FETCHLAYER0   0x1d0000   /* primary-plane fetch unit */
#define DPU_FRAMEGEN0     0x2b0000   /* stream-0 frame generator */
#define DPU_FRAMEGEN1     0x330000   /* stream-1 frame generator (fg_ofss[1]) */
#define DPU_BLOCK_SIZE    0x1000
#define DPU_NUM_STREAMS   2
/* per-stream FrameGen base; stream 1 is the 2nd pixel pipeline / CRTC. */
#define DPU_FRAMEGEN(st)  ((st) ? DPU_FRAMEGEN1 : DPU_FRAMEGEN0)
/* a stream's LayerBlend chain roots at its own ConstFrame(s) (dpu95.h ids). */
#define DPU_LINK_IS_CF_STREAM(l, st) \
    ((st) ? ((l) == 0x10 || (l) == 0x11) : ((l) == 0x0c || (l) == 0x0d))

/*
 * FetchLayer registers (dpu95-fetchunit.h: reg + sub_id*0x38 + reg_offset1).
 * FetchLayer's reg_offset1 = 0x18 (confirmed by tracing a live modeset: the
 * BASEADDRESS write lands at FetchLayer+0x18, LAYERPROPERTY at +0x48).
 */
#define FL_REG_OFFSET1            0x18
#define FL_BASEADDRESS            (0x00 + FL_REG_OFFSET1)  /* 0x18: FB addr lo */
#define FL_BASEADDRESSMSB         (0x04 + FL_REG_OFFSET1)  /* 0x1c: FB addr hi */
#define FL_SOURCEBUFFERATTRIBUTES (0x10 + FL_REG_OFFSET1)  /* 0x28: stride+bpp */
#define FL_SOURCEBUFFERDIMENSION  (0x14 + FL_REG_OFFSET1)  /* 0x2c: w | h<<16 */
#define FL_LAYERPROPERTY          (0x30 + FL_REG_OFFSET1)  /* 0x48: enable */
#define FL_SOURCEBUFFERENABLE     (1u << 31)
/* SOURCEBUFFERATTRIBUTES: STRIDE = (field & 0xffff) + 1 (bytes); BPP in [21:16] */
#define FL_ATTR_STRIDE(v)         (((v) & 0xffff) + 1)

/* FrameGen registers (dpu95-framegen.c) */
#define FG_HTCFG1   0x0c   /* HACT (active width)  in [13:0] */
#define FG_VTCFG1   0x14   /* VACT (active height) in [13:0] */
#define FG_FGINCTRL 0x80   /* FGDM[2:0] display mode; non-zero => scanning out */
#define FG_FGENABLE 0x8c   /* FGEN (bit0): FrameGen running */
#define FG_FGEN     (1u << 0)
#define FG_FGCHSTAT 0x9c   /* channel status: PRIMSYNCSTAT (bit8) = primary synced */
#define FG_PRIMSYNCSTAT (1u << 8)
#define FG_FGTIMESTAMP 0x98   /* FRAMEINDEX in [..:14] - the HW vblank counter */
#define FG_FRAMEINDEX_SHIFT 14

/*
 * Display compositing. The dpu95 driver builds a LayerBlend chain per CRTC:
 * ConstFrame (background) -> LayerBlend1 (secondary = primary plane) ->
 * LayerBlend2 (primary = LB1, secondary = an overlay plane) -> ... -> ExtDst ->
 * FrameGen. Each plane is fed by a FetchLayer; the LayerBlend's POSITION places
 * it and BLENDCONTROL.ALPHA blends it. We walk that chain and composite the
 * planes (opaque, matching DRM atomic plane composition; alpha-blend is TODO).
 */
#define DPU_FETCHLAYER1   0x1e0000   /* second FetchLayer = overlay plane */
#define DPU_LINK_FETCHLAYER0 0x1a    /* pixengcfg link ids (dpu95.h) */
#define DPU_LINK_FETCHLAYER1 0x1b
/*
 * FetchYUV planes (Y) + their FetchEco companions (chroma) for NV12 overlays.
 * FetchYUV register offsets differ from FetchLayer: BASEADDRESS +0x28, ATTR
 * +0x38, DIM +0x3c, LAYERPROPERTY +0x58, and its pixengcfg dynamic (+0x1008)
 * selects the FetchEco that holds the interleaved UV plane (BASEADDRESS +0x10).
 */
#define FY_BASEADDRESS    0x28
#define FY_BASEADDRESSMSB 0x2c
#define FY_ATTR           0x38       /* [15:0] stride-1 */
#define FY_DIM            0x3c       /* w-1 | (h-1)<<16 */
#define FY_LAYERPROPERTY  0x58       /* bit31 SOURCEBUFFERENABLE */
#define FY_PEC_DYNAMIC    0x1008     /* SEC_SEL[..] = the FetchEco link id */
#define FE_BASEADDRESS    0x10
#define FE_BASEADDRESSMSB 0x14
#define FE_ATTR           0x20       /* [15:0] stride-1 */
#define FE_DIM            0x24       /* chroma w-1 | (h-1)<<16 (half-res) */
/* LayerBlend per-unit regs: pixengcfg DYNAMIC at +0x1008, rest at low offs. */
#define DPU_LB_DYNAMIC    0x1008   /* PRIM_SEL[5:0] SEC_SEL[13:8] CLKEN[25:24]*/
#define DPU_LB_BLENDCTL   0x10     /* PRIM_C[3:0] SEC_C[7:4] ALPHA[23:16] */
#define DPU_LB_POSITION   0x14     /* XPOS[15:0] YPOS[31:16] */
#define DPU_LB_ALPHA(v)   (((v) >> 16) & 0xff)   /* const alpha */
#define DPU_LB_PRIM_FUNC(v) ((v) & 0xf)
#define DPU_LB_SEC_FUNC(v)  (((v) >> 4) & 0xf)
#define DPU_LB_PRIM(v)    ((v) & 0x3f)
#define DPU_LB_SEC(v)     (((v) >> 8) & 0x3f)
#define DPU_LB_CLKEN(v)   (((v) >> 24) & 0x3)
#define DPU_LINK_IS_CONSTFRAME(l) \
    ((l) == 0x0c || (l) == 0x0d || (l) == 0x10 || (l) == 0x11)
/* FetchLayer SOURCEBUFFERDIMENSION (+0x2c): w-1 [13:0], h-1 [29:16]. */
#define FL_DIM_W(v)       (((v) & 0x3fff) + 1)
#define FL_DIM_H(v)       ((((v) >> 16) & 0x3fff) + 1)

/*
 * Display H/VScaler units (dpu95-core.c hs_ofss[0]/vs_ofss[0], link ids from
 * dpu95.h). A scaled plane chains FetchUnit -> [VScaler4] -> [HScaler4] ->
 * LayerBlend: the LB secondary is the scaler link, the scaler's pixengcfg
 * DYNAMIC (+0x1008, SRC_SEL[5:0]) points at its source, and CONTROL (+0x14)
 * OUTPUT_SIZE[29:16] holds the (dst-1) line/pixel count.
 */
#define DPU_HSCALER4      0x270000
#define DPU_VSCALER4      0x280000
#define DPU_LINK_HSCALER4 0x24
#define DPU_LINK_VSCALER4 0x25
#define SC_PEC_DYNAMIC    0x1008
#define SC_CONTROL        0x14
#define SC_OUTPUT_SIZE(v) ((((v) >> 16) & 0x3fff) + 1)

/*
 * Stream-0 display interrupt-status block (dpu95-core.c: disp_irq0_reg =
 * dpu_base + 0x381000). Register n covers IRQs [n*32, n*32+32); the four
 * sources the dpu95 CRTC waits on during an atomic commit all live in n=0:
 *   bit 3  EXTDST0_SHDLOAD        bit 18 DISENGCFG_SHDLOAD0
 *   bit 15 DOMAINBLEND0_SHDLOAD   bit 19 DISENGCFG_FRAMECOMPLETE0 (vblank)
 * Each enabled source drives a dedicated displaymix-irqsteer input line (the
 * dpu node's interrupts map index->line: 3->64, 15->70, 18->73, 19->74),
 * which the irqsteer funnels onto GIC SPI 215. The driver acks by writing
 * INTERRUPTCLEAR; handle_level_irq masks via INTERRUPTENABLE.
 */
#define DPU_DISP_IRQ0_BASE      0x381000
#define DPU_INT_ENABLE0         (DPU_DISP_IRQ0_BASE + 0x08)
#define DPU_INT_PRESET0         (DPU_DISP_IRQ0_BASE + 0x14)
#define DPU_INT_CLEAR0          (DPU_DISP_IRQ0_BASE + 0x20)
#define DPU_INT_STATUS0         (DPU_DISP_IRQ0_BASE + 0x2c)
/* stream-1 block (disp_irq2): two registers n=0,1 (ENABLE 0x08+4n, etc.) */
#define DPU_INT2_ENABLE(n)      (DPU_DISP_IRQ2_BASE + 0x08 + 4 * (n))
#define DPU_INT2_PRESET(n)      (DPU_DISP_IRQ2_BASE + 0x14 + 4 * (n))
#define DPU_INT2_CLEAR(n)       (DPU_DISP_IRQ2_BASE + 0x20 + 4 * (n))
#define DPU_INT2_STATUS(n)      (DPU_DISP_IRQ2_BASE + 0x2c + 4 * (n))

#define DPU_IRQ_EXTDST0_SHDLOAD      (1u << 3)
#define DPU_IRQ_DOMAINBLEND0_SHDLOAD (1u << 15)
#define DPU_IRQ_DISENGCFG_SHDLOAD0   (1u << 18)
#define DPU_IRQ_DISENGCFG_FRAMECOMP0 (1u << 19)   /* vblank */
#define DPU_IRQ_SOURCES (DPU_IRQ_EXTDST0_SHDLOAD | DPU_IRQ_DOMAINBLEND0_SHDLOAD |\
                         DPU_IRQ_DISENGCFG_SHDLOAD0 | DPU_IRQ_DISENGCFG_FRAMECOMP0)

/*
 * Stream-1 display interrupt block (disp_irq2_reg = dpu_base + 0x3a1000), the
 * 2nd pixel pipeline's. Its sources span two 32-bit registers: register-index n
 * has ENABLE at 0x08+4n, PRESET 0x14+4n, CLEAR 0x20+4n, STATUS 0x2c+4n
 * (dpu95.h). The four the CRTC commit waits on (global IRQ ids from dpu95.h):
 *   n=0: bit 9  EXTDST1_SHDLOAD
 *   n=1: bit 6  DOMAINBLEND1_SHDLOAD   bit 9  DISENGCFG_SHDLOAD1
 *        bit 10 DISENGCFG_FRAMECOMPLETE1 (vblank)
 * Each drives a displaymix-irqsteer line (dpu interrupts: 9->192, 38->198,
 * 41->201, 42->202), all in irqsteer group 3 -> GIC SPI 217.
 */
#define DPU_DISP_IRQ2_BASE   0x3a1000
#define DPU_IRQ2_EXTDST1_SHDLOAD      (1u << 9)    /* register n=0 */
#define DPU_IRQ2_DOMAINBLEND1_SHDLOAD (1u << 6)    /* register n=1 */
#define DPU_IRQ2_DISENGCFG_SHDLOAD1   (1u << 9)    /* register n=1 */
#define DPU_IRQ2_DISENGCFG_FRAMECOMP1 (1u << 10)   /* register n=1, vblank */
#define DPU_IRQ2_SOURCES0 (DPU_IRQ2_EXTDST1_SHDLOAD)
#define DPU_IRQ2_SOURCES1 (DPU_IRQ2_DOMAINBLEND1_SHDLOAD | \
                           DPU_IRQ2_DISENGCFG_SHDLOAD1 | \
                           DPU_IRQ2_DISENGCFG_FRAMECOMP1)

#define DPU_NUM_IRQ_OUT  4   /* one irqsteer line per stream-0 source */
#define DPU_NUM_IRQ_OUT2 4   /* stream-1 sources (lines 192/198/201/202) */

/* ~60 Hz frame tick that drives the shadow-load + frame-complete interrupts. */
#define DPU_VBLANK_PERIOD_NS  16666667

/*
 * 2D Blit engine register map (dpu95-blit-registers.h). All offsets are within
 * the same 4 MiB DPU window. The Command Sequencer's HIF (host interface) is a
 * FIFO command port: userspace pushes a word stream the sequencer executes.
 * The instruction set is in the i.MX 8QM RM (same IP family), 15.7.3.4.5.3;
 * bits [31:26] of the first word select the instruction:
 *   - 0x00 NOP (c24 wait cycles), 0x08 COPY (memory -> registers),
 *     0x0c CALL (run a command list from memory), 0x10 RET,
 *     0x14 WRITE (c24 values to registers), 0x20 SYNC (wait for an event),
 *     0x28 CCOPY (registers -> registers);
 *   - bit 25 ("fix") of COPY, WRITE and CCOPY keeps the destination fixed;
 *   - WRITE: next word is the target byte offset, then c24 values; COPY and
 *     CCOPY: a source and a destination word; CALL: an address word.
 * The program ends by writing PIXENGCFG_STORE9_TRIGGER (sequence complete)
 * then a ComCtrl SW-interrupt preset that signals the driver's completion
 * fence.
 */
#define BLIT_CMDSEQ_HIF          0x10000   /* FIFO command port */
#define BLIT_CMDSEQ_HIF_END      0x10100   /* the port is 64 aliased words */
#define BLIT_HIF_OP(w)           ((w) >> 26)
#define BLIT_HIF_OP_NOP          0x00
#define BLIT_HIF_OP_COPY         0x02
#define BLIT_HIF_OP_CALL         0x03
#define BLIT_HIF_OP_RET          0x04
#define BLIT_HIF_OP_WRITE        0x05
#define BLIT_HIF_OP_SYNC         0x08
#define BLIT_HIF_OP_CCOPY        0x0a
#define BLIT_HIF_FIX             (1u << 25)
#define BLIT_HIF_C24(w)          ((w) & 0xffffff)
#define BLIT_SYNC_ID(w)          ((w) & 0xff)
#define BLIT_SYNC_LEVEL(w)       (((w) >> 8) & 1)

/*
 * Command sequencer control registers (8QM RM 15.7.3.5.1.24 - 15.7.3.5.1.35;
 * the i.MX 95 block adds BUFFERADDRESSMSB, so the registers after it sit four
 * bytes higher than in the 8QM).
 */
#define BLIT_CMDSEQ_LOCKUNLOCKHIF   0x10100
#define BLIT_CMDSEQ_LOCKSTATUSHIF   0x10104
#define BLIT_CMDSEQ_LOCKUNLOCK      0x10180
#define BLIT_CMDSEQ_LOCKSTATUS      0x10184
#define BLIT_CMDSEQ_BUFFERADDRESS   0x10188
#define BLIT_CMDSEQ_BUFFERADDRMSB   0x1018c
#define BLIT_CMDSEQ_BUFFERSIZE      0x10190
#define BLIT_CMDSEQ_WATERMARK       0x10194
#define BLIT_CMDSEQ_CONTROL         0x10198
#define BLIT_CMDSEQ_STATUS          0x1019c
#define BLIT_CMDSEQ_PREFETCHEND     0x101a4
#define BLIT_CMDSEQ_LAST            0x101a4

#define BLIT_CMDSEQ_CTRL_CLRAXIW    (1u << 0)
#define BLIT_CMDSEQ_CTRL_CLRRBUF    (1u << 2)
#define BLIT_CMDSEQ_CTRL_CLRCMDBUF  (1u << 3)
#define BLIT_CMDSEQ_CTRL_CLEAR      (1u << 4)

#define BLIT_CMDSEQ_ST_IDLE         (1u << 30)
#define BLIT_CMDSEQ_ST_FIFOFULL     (1u << 25)
#define BLIT_CMDSEQ_ST_FIFOEMPTY    (1u << 24)
#define BLIT_CMDSEQ_ST_SPACE_MASK   0x1ffffu

/* BUFFERSIZE: the field is [15:3] in units of 32 bytes (8 words) */
#define BLIT_CMDSEQ_SIZE_WORDS(v)   ((v) & 0xfff8u)
#define BLIT_CMDSEQ_SIZE_RESET      0x80u            /* 512 bytes */
#define BLIT_CMDSEQ_WATERMARK_RESET 0x00600020u

/* Protection keys of all lockable address blocks (8QM RM 15.7.3.4.1.3) */
#define BLIT_KEY_LOCK               0x5651f763u
#define BLIT_KEY_UNLOCK             0x691db936u
#define BLIT_KEY_PRIVILEGE          0xaee95cdcu
#define BLIT_KEY_UNPRIVILEGE        0xb5e2466eu
#define BLIT_KEY_FREEZE             0xfbe8b1e6u
#define BLIT_LOCK_MAX               15
#define BLIT_LOCK_MAIN              0
#define BLIT_LOCK_HIF               1

/*
 * Words the sequencer can hold while it is stalled, and the depth of nested
 * CALLs and words a CALLed list may run before the model gives up on it.
 */
#define BLIT_CS_QUEUE_MAX        0x10000
#define BLIT_CS_CALL_DEPTH       4
#define BLIT_CS_CALL_WORDS       (1u << 20)

/*
 * ComCtrl interrupt block (blit completion path). It has one 32-bit register
 * per bank n of 32 events: ENABLE, PRESET, CLEAR and STATUS. The event
 * numbers are the dpu95 driver's enum dpu95_irq; a SYNC instruction names
 * them as well (8QM RM 15.7.3.4.1.1, 15.7.3.4.5.3.7).
 */
#define BLIT_COMCTRL_INTENABLE(n) (0x1008 + 4 * (n))
#define BLIT_COMCTRL_INTPRESET(n) (0x1014 + 4 * (n))
#define BLIT_COMCTRL_INTCLEAR(n)  (0x1020 + 4 * (n))
#define BLIT_COMCTRL_INTSTATUS(n) (0x102c + 4 * (n))
#define BLIT_COMCTRL_BANKS        3
#define BLIT_COMCTRL_EVENTS       86
/*
 * The command sequencer sees the ComCtrl interrupt registers a second time,
 * 64 KiB higher: the driver clears events through 0x11020.
 */
#define BLIT_COMCTRL_SEQ_ALIAS    0x11000
#define BLIT_COMCTRL_SEQ_ALIAS_END 0x12000
/*
 * Store9 events: 0 shadow load, 1 frame complete, 2 sequence complete. Their
 * displaymix irqsteer inputs are 448..450 (dtsi dpu interrupts); the ComCtrl
 * SW events 54..57 sit in bank 1, bits 22..25, and use irqsteer inputs 1..4.
 */
#define BLIT_EV_STORE9_SHDLOAD   0
#define BLIT_EV_STORE9_FRAMECOMP 1
#define BLIT_EV_STORE9_SEQCOMP   2
#define BLIT_SW0_BIT             22
#define DPU_NUM_BLIT_IRQ         4
#define DPU_NUM_STORE9_IRQ       3

/* FetchDecode9 — blit source 0 (sub-block 0x90000) */
#define BLIT_FD9_BASEADDRESS0    0x90028
#define BLIT_FD9_BASEADDRESSMSB0 0x9002c
#define BLIT_FD9_SRCBUFATTR0     0x90038   /* [15:0] stride-1; [21:16] bits/px */
#define BLIT_FD9_SRCBUFDIM0      0x9003c   /* [13:0] w-1; [29:16] h-1 */
#define BLIT_FD9_CONSTANTCOLOR0  0x90054   /* fill colour (RGBA, 8b/comp) */
#define BLIT_FD9_LAYERPROPERTY0  0x90058   /* bit31 SOURCEBUFFERENABLE */
/*
 * FRAMEDIMENSIONS: the size of the frame FetchDecode9 feeds down the pipeline,
 * (w-1) | (h-1)<<16, and so the size of the blit. For a sub-rectangle libg2d
 * points BASEADDRESS0 (and the Store9 base) at the rectangle's first pixel,
 * leaves SOURCEBUFFERDIMENSION0 / DESTINATIONBUFFERDIMENSION at the whole
 * buffer and puts the rectangle size here (and in the clip window, 0x90050).
 */
#define BLIT_FD9_FRAMEDIM        0x90060

/*
 * BlitBlend9: alpha blend (sub-block 0x70000). When the pixengcfg routes the
 * source through BlitBlend9 (CLKEN set in its PIXENGCFG dynamic reg) and its
 * CONTROL MODE bit is set, the blit blends the source (FetchDecode9, the
 * primary input) with the destination's current contents (FetchRot9, the
 * secondary input): out = src*Fsrc OP dst*Fdst, per channel. With MODE clear
 * the unit is neutral and passes the source through.
 *
 * Each channel has its own blend-function register holding two OpenGL
 * blend-factor codes, the source factor in [15:0] and the destination factor
 * in [31:16] (GL_ZERO, GL_ONE, GL_SRC_ALPHA = 0x302, ...), and BLENDMODE1/2
 * hold one OpenGL blend equation per channel (GL_FUNC_ADD = 0x8006). Observed
 * in libg2d-dpu command lists: SRC = 0x00000001, DST = 0x00010000, SRC_OVER =
 * 0x03030001, XOR = 0x03030305, with both mode registers 0x80068006.
 */
#define BLIT_PIXENGCFG_BLEND9_DYN 0x71008
#define BLIT_BLEND9_CONTROL      0x7000c   /* bit0 MODE: 0 neutral, 1 blend */
#define BLIT_BLEND9_CONSTCOLOR   0x70014   /* R[31:24] G[23:16] B[15:8] A */
#define BLIT_BLEND9_REDFUNC      0x70018   /* + 4 * channel (R, G, B, A) */
#define BLIT_BLEND9_BLENDMODE1   0x70028   /* red [15:0], green [31:16] */
#define BLIT_BLEND9_BLENDMODE2   0x7002c   /* blue [15:0], alpha [31:16] */
#define BLIT_BLEND9_MODE_BLEND   (1u << 0)
#define BLIT_BLEND9_CLKEN(v)     (((v) >> 24) & 0x3)   /* PIXENGCFG CLKEN */
#define BLIT_BLEND_SRC_FUNC(v)   ((v) & 0xffff)
#define BLIT_BLEND_DST_FUNC(v)   ((v) >> 16)

/* OpenGL blend-factor and blend-equation codes used by BlitBlend9. */
#define GL_ZERO                     0x0000
#define GL_ONE                      0x0001
#define GL_SRC_COLOR                0x0300
#define GL_ONE_MINUS_SRC_COLOR      0x0301
#define GL_SRC_ALPHA                0x0302
#define GL_ONE_MINUS_SRC_ALPHA      0x0303
#define GL_DST_ALPHA                0x0304
#define GL_ONE_MINUS_DST_ALPHA      0x0305
#define GL_DST_COLOR                0x0306
#define GL_ONE_MINUS_DST_COLOR      0x0307
#define GL_SRC_ALPHA_SATURATE       0x0308
#define GL_CONSTANT_COLOR           0x8001
#define GL_ONE_MINUS_CONSTANT_COLOR 0x8002
#define GL_CONSTANT_ALPHA           0x8003
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#define GL_FUNC_ADD                 0x8006
#define GL_MIN                      0x8007
#define GL_MAX                      0x8008
#define GL_FUNC_SUBTRACT            0x800a
#define GL_FUNC_REVERSE_SUBTRACT    0x800b

/*
 * Blit scaling: a transforming blit routes FetchDecode9 -> HScaler9 (0xb0000)
 * -> VScaler9 (0xc0000) -> Store9. Each scaler's pixengcfg DYNAMIC (+0x1008)
 * CLKEN [25:24] is set when it is in the pipeline; a scaler in scaling mode
 * (CONTROL below) resizes the frame to its OUTPUT_SIZE. The scaler's source
 * select (DYNAMIC [5:0]) holds the link id of the unit feeding it, which gives
 * the order of the two passes: libg2d routes the vertical scaler first when
 * enlarging and the horizontal one first when shrinking.
 */
#define BLIT_HSCALER9_DYN   0xb1008
#define BLIT_VSCALER9_DYN   0xc1008
#define BLIT_SCALER_CLKEN(v) (((v) >> 24) & 0x3)
/*
 * Scaler CONTROL: MODE [0] (0 = neutral, 1 = scaling) and OUTPUT_SIZE [29:16]
 * (size - 1). libg2d leaves both scalers clocked in every blit and sets MODE
 * only when it scales, e.g. 0x003f0111 for a 32 -> 64 pixel upscale.
 */
#define BLIT_HSCALER9_CONTROL 0xb0014
#define BLIT_VSCALER9_CONTROL 0xc0014
#define BLIT_SCALER_ACTIVE(v) ((v) & 1u)
#define BLIT_SCALER_UP(v)     (((v) >> 4) & 1u)   /* SCALE_MODE: 1 = enlarge */
#define BLIT_SCALER_LINEAR(v) (((v) >> 8) & 1u)   /* FILTER_MODE: 1 = linear */
#define BLIT_LINK_VSCALER9    0x09
/* SETUP1 [19:0]: smaller / larger size, 1.0 = 0x80000. SETUP2 is the phase. */
#define BLIT_HSCALER9_SETUP1  0xb000c
#define BLIT_VSCALER9_SETUP1  0xc000c
#define BLIT_HSCALER9_SETUP2  0xb0010
#define BLIT_VSCALER9_SETUP2  0xc0010

/*
 * Rotation / format conversion route the source through FetchRot9 (0x80000)
 * instead of FetchDecode9: the Store9 source-select (PIXENGCFG_STORE9_DYNAMIC,
 * 0xe100c) then reads the FetchRot9 link id (0x05). libg2d does a 90 or 270
 * degree rotate as a sequence of 16-row source bands, one Store9 trigger each,
 * and FetchRot9's FRAMERESAMPLING / LAYEROFFSET turn each band into a
 * 16-column destination strip (see imx95_blit_fetch_line()). A YUV source on
 * FetchRot9 (a rotate with colour conversion) is not modelled. FetchRot9
 * register layout from dpu95-blit-registers.h.
 */
#define BLIT_STORE9_SRCSEL        0xe100c
#define BLIT_STORE9_SRC_FETCHROT9 0x05
#define BLIT_FR9_BASEADDRESS0     0x80020
#define BLIT_FR9_BASEADDRESSMSB0  0x80024
#define BLIT_FR9_SRCBUFATTR0      0x80030   /* [15:0] stride-1; [21:16] bpp */
#define BLIT_FR9_LAYERPROPERTY0   0x80050
#define BLIT_FR9_WARPCONTROL      0x80060
#define BLIT_FR9_ARBSTARTX        0x8007c
#define BLIT_FR9_ARBSTARTY        0x80080
#define BLIT_FR9_ARBDELTA         0x80084
#define BLIT_FR9_CONTROL          0x80090

/* Store9 — blit destination (sub-block 0xe0000) + the trigger */
#define BLIT_STORE9_BASEADDRESS0    0xe0020
#define BLIT_STORE9_BASEADDRESSMSB0 0xe0024
#define BLIT_STORE9_DSTBUFATTR0     0xe0030   /* [15:0] stride-1; [31:24] bpp */
#define BLIT_STORE9_DSTBUFDIM       0xe0054   /* [13:0] w-1; [29:16] h-1 */
#define BLIT_STORE9_CCBITS          0xe005c   /* component widths */
#define BLIT_STORE9_CCSHIFT         0xe0060   /* component bit positions */
/*
 * STORE9_START [0] starts a frame (8QM RM 15.7.3.4.3.1 and the Store9 Start
 * register). PIXENGCFG_STORE9_TRIGGER SYNC_TRIGGER [0] only starts the
 * synchronizer that reconfigures the pipeline and loads the shadow registers
 * for the next start (15.7.3.4.3.2.2): in SINGLE mode (STATIC SYNC_MODE [8]
 * clear) after an explicit trigger, in AUTO mode on every start. SEQ_COMPLETE
 * [4] requests a sequence complete event once the pipeline is empty.
 */
#define BLIT_STORE9_TRIGGER         0xe1014
#define BLIT_STORE9_SYNC_TRIGGER    (1u << 0)
#define BLIT_STORE9_SEQ_COMPLETE    (1u << 4)
#define BLIT_STORE9_START           0xe0068   /* bit 0 starts a frame */
#define BLIT_PIXENGCFG_STORE9_STATIC 0xe1008
#define BLIT_STORE9_SYNC_MODE_AUTO  (1u << 8)
#define BLIT_STORE9_STATIC_RESET    0x00800010u
/*
 * YUV buffers. A YUV source goes through FetchDecode9 (LAYERPROPERTY
 * YUVCONVERSIONMODE [18:17] set), which converts it to RGB; the colour-space
 * converter (Matrix9) is not used. FetchDecode9's CONTROL tells how the
 * samples arrive: RasterMode [2:0] bit 2 = packed 4:2:2 (bit 1 then swaps the
 * U and V positions), YUV422UpsamplingMode [5] = interpolate the chroma of
 * the odd pixels, InputSelect [4:3] = 1 takes the chroma planes from the unit
 * its PIXENGCFG DYNAMIC source select names: FetchEco9 (0xa0000) directly, or
 * FetchRot9 which in turn takes FetchEco9 (I420 / YV12 put one plane in each).
 * A YUV destination is Store9 with CONTROL YUVCONVERSIONMODE [17:16] set; see
 * imx95_blit_copy_to_yuv().
 */
#define BLIT_FD9_CONTROL            0x90070
#define BLIT_FD9_DYNAMIC            0x91008
#define BLIT_FR9_DYNAMIC            0x86008
#define BLIT_LINK_FETCHROT9         0x05
#define BLIT_LINK_FETCHECO9         0x07
#define BLIT_FD9_RASTER_YUV422      (1u << 2)
#define BLIT_FD9_RASTER_SWAP        (1u << 1)
#define BLIT_FD9_UPSAMPLE_INTERP    (1u << 5)
#define BLIT_FD9_INPUT_COMPPACK     1   /* InputSelect [4:3] */
#define BLIT_STORE9_CONTROL         0xe0064
#define BLIT_STORE9_DSTBUFATTR(p)   (BLIT_STORE9_DSTBUFATTR0 + 0x10 * (p))
#define BLIT_STORE9_BASE(p)         ((p) ? 0xe0038 + 0x10 * ((p) - 1) : 0xe0020)

#define BLIT_SRCBUF_ENABLE       (1u << 31)
#define BLIT_FR9_CONSTANTCOLOR0  0x8004c

/*
 * Fetch-unit LAYERPROPERTY alpha controls (FetchDecode9 source, FetchRot9
 * destination read). The output alpha is the product of the enabled alpha
 * sources (pixel alpha, the CONSTANTCOLOR alpha byte); RGB is multiplied by
 * the product of the enabled RGB-alpha sources. libg2d sets ALPHASRC for a
 * plain blit (0xc0000100), adds ALPHACONST + RGBALPHACONST for global alpha
 * (0xc0002300) and RGBALPHASRC, on both source and destination, for a
 * premultiplied blend (0xc0001100). The mask and transparency sources (bits
 * 10, 11, 14, 15) are not modelled.
 */
#define BLIT_LP_ALPHASRC         (1u << 8)
#define BLIT_LP_ALPHACONST       (1u << 9)
#define BLIT_LP_RGBALPHASRC      (1u << 12)
#define BLIT_LP_RGBALPHACONST    (1u << 13)
#define BLIT_LP_ALPHA_MASK       0xff00u
#define BLIT_LP_YUVCONV          (3u << 17)  /* YUV conversion mode */
#define BLIT_ATTR_STRIDE(v)      (((v) & 0xffff) + 1)        /* bytes (n-1) */
/*
 * BITSPERPIXEL lives at different bit positions in the two units: the
 * FetchDecode9 source (fetchunit layout, dpu95-fetchunit.h) puts it at [21:16];
 * the Store9 destination puts it at [31:24] (observed against live libg2d-dpu
 * cmdlists). Same STRIDE [15:0] = bytes-1 in both.
 */
#define BLIT_FETCH_BPP(v)        (((v) >> 16) & 0x3f)        /* source */
#define BLIT_STORE_BPP(v)        (((v) >> 24) & 0xff)        /* destination */
#define BLIT_DIM_W(v)            (((v) & 0x3fff) + 1)
#define BLIT_DIM_H(v)            ((((v) >> 16) & 0x3fff) + 1)

/* per-console scanout context so one gfx_ops can serve both pixel pipelines */
typedef struct {
    IMX95DPUState *s;
    int stream;
} DPUConsoleCtx;

struct IMX95DPUState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq_out[DPU_NUM_IRQ_OUT];   /* stream-0 -> irqsteer input lines */
    qemu_irq irq_out2[DPU_NUM_IRQ_OUT2]; /* stream-1 -> irqsteer input lines */
    QemuConsole *con;                    /* stream-0 (CRTC 0) scanout */
    QemuConsole *con1;                   /* stream-1 (CRTC 1) scanout */
    DPUConsoleCtx ctx[DPU_NUM_STREAMS];  /* per-console gfx_ops opaque */
    uint32_t *regs;                 /* full 4 MiB register-file backing */
    MemoryRegionSection fbsection;
    bool invalidate;
    bool trace;
    bool pipe_trace;
    uint64_t fb_base;
    int rows;
    int src_width;

    /* stream-0 display interrupt block (n=0) + the frame tick */
    uint32_t int_status;
    uint32_t int_enable;
    /* stream-1 display interrupt block (disp_irq2), registers n=0 and n=1 */
    uint32_t int_status2[2];
    uint32_t int_enable2[2];
    uint32_t frame_index;       /* HW vblank counter (FGTIMESTAMP) */
    QEMUTimer *vblank_timer;
    int64_t vblank_next_ns;     /* next tick deadline; 0 = not scheduled */

    /* 2D blit engine: CmdSeq HIF decoder state + ComCtrl completion status */
    uint32_t hif_count;         /* words still to consume for a write opcode */
    uint32_t hif_off;           /* current target offset for the burst write */
    bool     hif_have_off;      /* next HIF word is the target offset */
    uint32_t comctrl_status0;   /* Store9 events live here */
    uint32_t comctrl_status1;   /* SW interrupts (blit completion) live here */
    qemu_irq comctrl_irq[DPU_NUM_BLIT_IRQ];   /* -> irqsteer lines 1..4 */

    /* Store9 events -> irqsteer lines 448..450 */
    qemu_irq store9_irq[DPU_NUM_STORE9_IRQ];
    uint32_t comctrl_status2;
    bool store9_sync_pending;   /* SYNC_TRIGGER seen, no START since */

    /*
     * Command sequencer. Words pushed to the HIF wait in cs_queue while the
     * sequencer is stalled on a SYNC; cs_opw/cs_arg/cs_args_left hold an
     * instruction whose operand words are still arriving (WRITE uses
     * hif_have_off, hif_off and hif_count). A CALLed list is read from guest
     * memory through cs_pc[cs_depth - 1] until its RET.
     */
    uint32_t *cs_queue;
    uint32_t cs_queue_count;
    uint32_t cs_opw;
    uint32_t cs_args_left;
    uint32_t cs_arg[2];
    bool     cs_fix;            /* WRITE in progress keeps its destination */
    bool     cs_wait;           /* stalled on a SYNC ... */
    uint32_t cs_wait_word;      /* ... this one */
    uint32_t cs_depth;
    uint32_t cs_pc[BLIT_CS_CALL_DEPTH];
    bool     cs_running;        /* executor active (not migrated) */
    uint8_t  cs_lock_cnt[2];    /* unlock counters, main and HIF block */
    bool     cs_lock_priv[2];
    bool     cs_lock_freeze[2];

    /*
     * Timed blit completion (property blit-timing). A started blit is held
     * as a copy of the register file taken at STORE9_START (what the shadow
     * load would have latched) and executes when blit_timer fires; the
     * frame-complete event follows, and so does a sequence-complete event
     * requested while the blit was in flight. A save completes it first.
     */
    bool     blit_timing;
    uint32_t blit_clock_hz;
    QEMUTimer *blit_timer;
    bool     blit_busy;
    bool     blit_seqcomp_pending;
    uint32_t *blit_regs;
};

/* Drive each modelled source's irqsteer line from (status & enable). */
static void imx95_dpu_update_irq(IMX95DPUState *s)
{
    uint32_t active = s->int_status & s->int_enable;
    uint32_t a0 = s->int_status2[0] & s->int_enable2[0];
    uint32_t a1 = s->int_status2[1] & s->int_enable2[1];

    qemu_set_irq(s->irq_out[0], !!(active & DPU_IRQ_EXTDST0_SHDLOAD));
    qemu_set_irq(s->irq_out[1], !!(active & DPU_IRQ_DOMAINBLEND0_SHDLOAD));
    qemu_set_irq(s->irq_out[2], !!(active & DPU_IRQ_DISENGCFG_SHDLOAD0));
    qemu_set_irq(s->irq_out[3], !!(active & DPU_IRQ_DISENGCFG_FRAMECOMP0));

    /* stream 1: EXTDST1 in register n=0; the others in register n=1 */
    qemu_set_irq(s->irq_out2[0], !!(a0 & DPU_IRQ2_EXTDST1_SHDLOAD));
    qemu_set_irq(s->irq_out2[1], !!(a1 & DPU_IRQ2_DOMAINBLEND1_SHDLOAD));
    qemu_set_irq(s->irq_out2[2], !!(a1 & DPU_IRQ2_DISENGCFG_SHDLOAD1));
    qemu_set_irq(s->irq_out2[3], !!(a1 & DPU_IRQ2_DISENGCFG_FRAMECOMP1));
}

/*
 * Re-arm (or stop) the frame tick. It only needs to run while one of our
 * sources is enabled — i.e. during a modeset or while DRM holds a vblank
 * reference. When DRM disables vblank on idle the tick stops, so a quiescent
 * display costs nothing (and doesn't steal guest cycles from the rest of boot).
 */
static bool imx95_dpu_want_vblank(IMX95DPUState *s)
{
    return (s->int_enable & DPU_IRQ_SOURCES) ||
           (s->int_enable2[0] & DPU_IRQ2_SOURCES0) ||
           (s->int_enable2[1] & DPU_IRQ2_SOURCES1);
}

/*
 * Start the tick if it is not already running, leaving an existing deadline
 * alone. Called from the register writes that enable a source: a guest that
 * rewrites INTERRUPTENABLE must not be able to push the next vblank out.
 */
static void imx95_dpu_arm_vblank(IMX95DPUState *s)
{
    int64_t now;

    if (!imx95_dpu_want_vblank(s)) {
        /*
         * Stop ticking, but KEEP the phase in vblank_next_ns. Linux masks and
         * unmasks the display interrupt once per frame inside
         * handle_level_irq, so forgetting the deadline here restarted the
         * frame clock on every vblank - and the restart happens after the
         * composite has run, making the effective period PERIOD + composite.
         * That measured 46.7 Hz against a configured 60, scaling with scene
         * complexity, and FGTIMESTAMP advanced at the same wrong rate.
         */
        timer_del(s->vblank_timer);
        return;
    }
    if (timer_pending(s->vblank_timer)) {
        return;                 /* already ticking: do not disturb the phase */
    }

    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (s->vblank_next_ns == 0) {
        s->vblank_next_ns = now + DPU_VBLANK_PERIOD_NS;      /* cold start */
    } else if (s->vblank_next_ns <= now) {
        /*
         * Resume on the existing cadence, stepping over whole frames missed
         * while the source was off. Computed rather than looped: a display
         * left idle for an hour would be 200k iterations.
         */
        int64_t missed = (now - s->vblank_next_ns) / DPU_VBLANK_PERIOD_NS + 1;

        s->vblank_next_ns += missed * DPU_VBLANK_PERIOD_NS;
    }
    timer_mod(s->vblank_timer, s->vblank_next_ns);
}

/*
 * Re-arm after a tick, one period on from the PREVIOUS DEADLINE rather than
 * from now. Arming from now adds the frame's own compositing time to every
 * period: at 1080x1920 that measured 46.7 Hz against a configured 60, and the
 * error grew with scene complexity, so FGTIMESTAMP advanced at a rate no real
 * panel has. If we have fallen more than a period behind, resync to now
 * instead of firing a burst of catch-up ticks.
 */
static void imx95_dpu_next_vblank(IMX95DPUState *s)
{
    int64_t now;

    if (!imx95_dpu_want_vblank(s)) {
        timer_del(s->vblank_timer);     /* keep the phase; see arm_vblank() */
        return;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->vblank_next_ns += DPU_VBLANK_PERIOD_NS;
    if (s->vblank_next_ns <= now) {
        s->vblank_next_ns = now + DPU_VBLANK_PERIOD_NS;
    }
    timer_mod(s->vblank_timer, s->vblank_next_ns);
}

/*
 * Frame tick: raise the status for whichever of our sources the driver has
 * enabled. The driver acks each (INTERRUPTCLEAR) inside handle_level_irq, so a
 * source re-fires once per tick while it stays enabled — a steady ~60 Hz
 * vblank plus the shadow-load completions an atomic commit blocks on. Without
 * this the dpu95 commit falls through its ~10 s flip_done/SHDLD timeouts.
 */
static void imx95_dpu_vblank_tick(void *opaque)
{
    IMX95DPUState *s = opaque;

    s->frame_index++;   /* advance the HW vblank counter (FGTIMESTAMP) */
    s->int_status |= s->int_enable & DPU_IRQ_SOURCES;
    s->int_status2[0] |= s->int_enable2[0] & DPU_IRQ2_SOURCES0;
    s->int_status2[1] |= s->int_enable2[1] & DPU_IRQ2_SOURCES1;
    imx95_dpu_update_irq(s);
    /*
     * Drive scanout from the frame tick: with -display none there is no UI
     * refresh loop, so re-composite each active stream's console here while its
     * vblank is enabled (the tick only runs then) — this keeps both pixel
     * pipelines' surfaces current for a QMP screendump of either head.
     */
    if (s->int_enable & DPU_IRQ_DISENGCFG_FRAMECOMP0) {
        qemu_console_hw_update(s->con);
    }
    if (s->int_enable2[1] & DPU_IRQ2_DISENGCFG_FRAMECOMP1) {
        qemu_console_hw_update(s->con1);
    }
    imx95_dpu_next_vblank(s);
}

static inline uint32_t dpu_r(IMX95DPUState *s, hwaddr off)
{
    return s->regs[off >> 2];
}

static inline bool in_block(hwaddr off, hwaddr base)
{
    return off >= base && off < base + DPU_BLOCK_SIZE;
}

/* Output geometry from a stream's FrameGen (the display-timing active area). */
static bool imx95_dpu_display_on(IMX95DPUState *s, hwaddr fg, uint32_t *w,
                                 uint32_t *h)
{
    uint32_t fgdm = dpu_r(s, fg + FG_FGINCTRL) & 0x7;

    *w = dpu_r(s, fg + FG_HTCFG1) & 0x3fff;
    *h = dpu_r(s, fg + FG_VTCFG1) & 0x3fff;
    return fgdm != 0 && *w != 0 && *h != 0;
}

/* pixengcfg link id -> FetchLayer sub-block base (the RGB planes we model). */
static hwaddr imx95_dpu_plane_base(uint32_t link)
{
    switch (link) {
    case DPU_LINK_FETCHLAYER0: return DPU_FETCHLAYER0;
    case DPU_LINK_FETCHLAYER1: return DPU_FETCHLAYER1;
    default:                   return 0;   /* not a FetchLayer */
    }
}

/*
 * pixengcfg link id -> FetchYUV sub-block base (NV12 luma plane). (dpu95-core.c
 * fy_ofss[], indexed by fy_ids {0,1,2,3}; link ids from dpu95.h.)
 */
static hwaddr imx95_dpu_fetchyuv_base(uint32_t link)
{
    switch (link) {
    case 0x1d: return 0x200000;   /* FETCHYUV0 */
    case 0x1f: return 0x220000;   /* FETCHYUV1 */
    case 0x21: return 0x240000;   /* FETCHYUV2 */
    case 0x1c: return 0x1f0000;   /* FETCHYUV3 */
    default:   return 0;          /* not a FetchYUV */
    }
}

/* pixengcfg link id -> FetchEco sub-block base (interleaved-UV companion). */
static hwaddr imx95_dpu_fetcheco_base(uint32_t link)
{
    switch (link) {
    case 0x1e: return 0x210000;   /* FETCHECO0 */
    case 0x20: return 0x230000;   /* FETCHECO1 */
    case 0x22: return 0x250000;   /* FETCHECO2 */
    default:   return 0;          /* not a FetchEco */
    }
}

/*
 * LayerBlend colour blend factor as a numerator over 255. ca = the LayerBlend's
 * constant alpha (BLENDCONTROL.ALPHA); sa = the secondary pixel's alpha.
 * (dpu95-layerblend.c: ZERO=0 ONE=1 SEC_ALPHA=4 1-SEC_ALPHA=5 CONST_ALPHA=6
 * 1-CONST_ALPHA=7.)
 */
static uint32_t imx95_lb_factor(uint32_t f, uint8_t ca, uint8_t sa)
{
    switch (f & 0x7) {
    case 1:  return 255;        /* ONE */
    case 4:  return sa;         /* SEC_ALPHA */
    case 5:  return 255 - sa;   /* ONE_MINUS_SEC_ALPHA */
    case 6:  return ca;         /* CONST_ALPHA */
    case 7:  return 255 - ca;   /* ONE_MINUS_CONST_ALPHA */
    default: return 0;          /* ZERO */
    }
}

/*
 * Composite one enabled FetchLayer plane onto the surface at (px,py), XRGB8888,
 * blending per its LayerBlend's BLENDCONTROL (lb = the LayerBlend base, or 0
 * for a plain opaque copy). dw/dh are the on-screen size (0 = native source
 * size); when they differ from the source the plane is nearest-neighbour
 * scaled. The surface is the standard 32bpp xRGB console fmt.
 */
static int imx95_dpu_blit_plane(IMX95DPUState *s, DisplaySurface *surface,
                                hwaddr fl, hwaddr lb, int px, int py,
                                uint32_t dw, uint32_t dh)
{
    uint32_t prop = dpu_r(s, fl + FL_LAYERPROPERTY);
    uint64_t base = dpu_r(s, fl + FL_BASEADDRESS) |
                    ((uint64_t)dpu_r(s, fl + FL_BASEADDRESSMSB) << 32);
    uint32_t stride = FL_ATTR_STRIDE(dpu_r(s, fl + FL_SOURCEBUFFERATTRIBUTES));
    uint32_t dim = dpu_r(s, fl + FL_SOURCEBUFFERDIMENSION);
    uint32_t pw = FL_DIM_W(dim), ph = FL_DIM_H(dim);
    uint32_t ow = dw ? dw : pw, oh = dh ? dh : ph;
    uint8_t *sd = surface_data(surface);
    int sstride = surface_stride(surface);
    int sw = surface_width(surface), sh = surface_height(surface);
    uint32_t bc = lb ? dpu_r(s, lb + DPU_LB_BLENDCTL) : 0;
    uint8_t ca = DPU_LB_ALPHA(bc);
    uint32_t pf = DPU_LB_PRIM_FUNC(bc), sf = DPU_LB_SEC_FUNC(bc);
    /* opaque fast path: no LB, or PRIM=ZERO + SEC=CONST_ALPHA at full alpha */
    bool opaque = lb == 0 || (pf == 0 && sf == 6 && ca == 0xff);
    g_autofree uint8_t *row = NULL;

    if (!(prop & FL_SOURCEBUFFERENABLE) || base == 0 || pw == 0 || ph == 0) {
        return 0;
    }
    row = g_malloc((size_t)pw * 4);
    for (uint32_t oy = 0; oy < oh; oy++) {
        int dy = py + (int)oy;
        uint32_t sy = (uint32_t)((uint64_t)oy * ph / oh);   /* nearest source */
        uint32_t *d;
        if (dy < 0 || dy >= sh) {
            continue;
        }
        cpu_physical_memory_read(base + (uint64_t)sy * stride, row,
                                 (size_t)pw * 4);
        dma_account("dpu", "scanout", false, (size_t)pw * 4);
        d = (uint32_t *)(sd + (size_t)dy * sstride);
        for (uint32_t ox = 0; ox < ow; ox++) {
            int dx = px + (int)ox;
            uint32_t sx = (uint32_t)((uint64_t)ox * pw / ow);
            uint32_t p;
            uint8_t sr, sg, sb;
            if (dx < 0 || dx >= sw) {
                continue;
            }
            p = ldl_le_p(row + sx * 4);
            sr = (p >> 16) & 0xff; sg = (p >> 8) & 0xff; sb = p & 0xff;
            if (opaque) {
                d[dx] = rgb_to_pixel32(sr, sg, sb);
            } else {
                /*
                 * We model XRGB8888 planes (no per-pixel alpha), so each source
                 * pixel is fully opaque; the secondary-alpha funcs see 0xff and
                 * translucency comes from the constant alpha.
                 */
                uint8_t sa = 0xff;
                uint32_t fp = imx95_lb_factor(pf, ca, sa);
                uint32_t fs = imx95_lb_factor(sf, ca, sa);
                uint32_t pp = d[dx];   /* primary already in the surface */
                uint32_t r = (((pp >> 16) & 0xff) * fp + sr * fs) / 255;
                uint32_t g = (((pp >> 8) & 0xff) * fp + sg * fs) / 255;
                uint32_t b = ((pp & 0xff) * fp + sb * fs) / 255;
                d[dx] = rgb_to_pixel32(r > 255 ? 255 : r, g > 255 ? 255 : g,
                                       b > 255 ? 255 : b);
            }
        }
    }
    if (s->trace) {
        qemu_log("imx95-dpu: plane fl=0x%" HWADDR_PRIx " %ux%u->%ux%u (%d,%d) "
                 "%s a=%u\n", fl, pw, ph, ow, oh, px, py,
                 opaque ? "opaque" : "blend", ca);
    }
    return 1;
}

/* BT.601 limited-range NV12 -> RGB for one pixel. */
static inline void imx95_yuv601_to_rgb(int y, int u, int v,
                                       uint8_t *r, uint8_t *g, uint8_t *b)
{
    int c = y - 16, d = u - 128, e = v - 128;
    int rr = (298 * c + 409 * e + 128) >> 8;
    int gg = (298 * c - 100 * d - 208 * e + 128) >> 8;
    int bb = (298 * c + 516 * d + 128) >> 8;

    *r = rr < 0 ? 0 : rr > 255 ? 255 : rr;
    *g = gg < 0 ? 0 : gg > 255 ? 255 : gg;
    *b = bb < 0 ? 0 : bb > 255 ? 255 : bb;
}

/* BT.601 limited-range RGB -> YUV for one pixel (inverse of the above). */
static inline void imx95_rgb_to_yuv601(int r, int g, int b,
                                       uint8_t *y, uint8_t *u, uint8_t *v)
{
    *y = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
    *u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
    *v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
}

/*
 * Composite a plane fed by a FetchYUV unit (fy) onto the surface at (px,py).
 * FetchYUV is the unit a scaled plane always uses (only FetchYUV units have
 * scalers), so it carries either NV12 (a FetchEco companion holds interleaved
 * chroma) or plain RGB (no FetchEco). dw/dh are the on-screen size (0 =
 * native); differ => nearest-neighbour scaled. Same LayerBlend blend as
 * imx95_dpu_blit_plane; pixels are fully opaque.
 */
static int imx95_dpu_blit_yuv(IMX95DPUState *s, DisplaySurface *surface,
                              hwaddr fy, hwaddr lb, int px, int py,
                              uint32_t dw, uint32_t dh)
{
    uint32_t prop = dpu_r(s, fy + FY_LAYERPROPERTY);
    uint64_t ybase = dpu_r(s, fy + FY_BASEADDRESS) |
                     ((uint64_t)dpu_r(s, fy + FY_BASEADDRESSMSB) << 32);
    uint32_t ystride = FL_ATTR_STRIDE(dpu_r(s, fy + FY_ATTR));
    uint32_t dim = dpu_r(s, fy + FY_DIM);
    uint32_t pw = (dim & 0x3fff) + 1, ph = ((dim >> 16) & 0x3fff) + 1;
    uint32_t ow = dw ? dw : pw, oh = dh ? dh : ph;
    uint32_t eco = dpu_r(s, fy + FY_PEC_DYNAMIC) & 0x3f;
    hwaddr fe = imx95_dpu_fetcheco_base(eco);
    bool yuv = fe != 0;   /* FetchEco companion => NV12; else RGB */
    uint64_t cbase = 0;
    uint32_t cstride = 0;
    uint8_t *sd = surface_data(surface);
    int sstride = surface_stride(surface);
    int sw = surface_width(surface), sh = surface_height(surface);
    uint32_t bc = lb ? dpu_r(s, lb + DPU_LB_BLENDCTL) : 0;
    uint8_t ca = DPU_LB_ALPHA(bc);
    uint32_t pf = DPU_LB_PRIM_FUNC(bc), sf = DPU_LB_SEC_FUNC(bc);
    bool opaque = lb == 0 || (pf == 0 && sf == 6 && ca == 0xff);
    g_autofree uint8_t *yrow = NULL;
    g_autofree uint8_t *crow = NULL;

    if (!(prop & FL_SOURCEBUFFERENABLE) || ybase == 0 || pw == 0 || ph == 0) {
        return 0;
    }
    if (yuv) {
        cbase = dpu_r(s, fe + FE_BASEADDRESS) |
                ((uint64_t)dpu_r(s, fe + FE_BASEADDRESSMSB) << 32);
        cstride = FL_ATTR_STRIDE(dpu_r(s, fe + FE_ATTR));
        if (cbase == 0) {
            return 0;
        }
    }
    yrow = g_malloc((size_t)pw * (yuv ? 1 : 4));
    crow = g_malloc((size_t)(pw / 2 + 1) * 2);   /* interleaved Cb,Cr (YUV) */
    for (uint32_t oy = 0; oy < oh; oy++) {
        int dy = py + (int)oy;
        uint32_t sy = (uint32_t)((uint64_t)oy * ph / oh);   /* nearest source */
        uint32_t *d;
        if (dy < 0 || dy >= sh) {
            continue;
        }
        cpu_physical_memory_read(ybase + (uint64_t)sy * ystride, yrow,
                                 (size_t)pw * (yuv ? 1 : 4));
        dma_account("dpu", "scanout", false, (size_t)pw * (yuv ? 1 : 4));
        if (yuv) {
            cpu_physical_memory_read(cbase + (uint64_t)(sy / 2) * cstride, crow,
                                     (size_t)(pw / 2) * 2);
            dma_account("dpu", "scanout", false, (size_t)(pw / 2) * 2);
        }
        d = (uint32_t *)(sd + (size_t)dy * sstride);
        for (uint32_t ox = 0; ox < ow; ox++) {
            int dx = px + (int)ox;
            uint32_t sx = (uint32_t)((uint64_t)ox * pw / ow);
            uint8_t sr, sg, sb;
            if (dx < 0 || dx >= sw) {
                continue;
            }
            if (yuv) {
                uint32_t ci = (sx / 2) * 2;
                imx95_yuv601_to_rgb(yrow[sx], crow[ci], crow[ci + 1],
                                    &sr, &sg, &sb);
            } else {
                uint32_t p = ldl_le_p(yrow + sx * 4);
                sr = (p >> 16) & 0xff; sg = (p >> 8) & 0xff; sb = p & 0xff;
            }
            if (opaque) {
                d[dx] = rgb_to_pixel32(sr, sg, sb);
            } else {
                uint8_t sa = 0xff;
                uint32_t fp = imx95_lb_factor(pf, ca, sa);
                uint32_t fs = imx95_lb_factor(sf, ca, sa);
                uint32_t pp = d[dx];
                uint32_t r = (((pp >> 16) & 0xff) * fp + sr * fs) / 255;
                uint32_t g = (((pp >> 8) & 0xff) * fp + sg * fs) / 255;
                uint32_t b = ((pp & 0xff) * fp + sb * fs) / 255;
                d[dx] = rgb_to_pixel32(r > 255 ? 255 : r, g > 255 ? 255 : g,
                                       b > 255 ? 255 : b);
            }
        }
    }
    if (s->trace) {
        qemu_log("imx95-dpu: fy=0x%" HWADDR_PRIx " %s eco=0x%" HWADDR_PRIx
                 " %ux%u->%ux%u @ (%d,%d) %s a=%u\n", fy, yuv ? "nv12" : "rgb",
                 fe, pw, ph, ow, oh, px, py, opaque ? "opaque" : "blend", ca);
    }
    return 1;
}

/*
 * Resolve a LayerBlend secondary link to the fetch unit that ultimately feeds
 * it, walking through any H/VScaler in the chain (FetchUnit -> [VScaler4] ->
 * [HScaler4] -> LB). Returns the fetch-unit link id and, via dw/dh, the scaled
 * on-screen size each scaler imposes (0 = that axis is not scaled).
 */
static uint32_t imx95_dpu_resolve_chain(IMX95DPUState *s, uint32_t sec,
                                        uint32_t *dw, uint32_t *dh)
{
    *dw = 0;
    *dh = 0;
    if (sec == DPU_LINK_HSCALER4) {
        *dw = SC_OUTPUT_SIZE(dpu_r(s, DPU_HSCALER4 + SC_CONTROL));
        sec = dpu_r(s, DPU_HSCALER4 + SC_PEC_DYNAMIC) & 0x3f;
    }
    if (sec == DPU_LINK_VSCALER4) {
        *dh = SC_OUTPUT_SIZE(dpu_r(s, DPU_VSCALER4 + SC_CONTROL));
        sec = dpu_r(s, DPU_VSCALER4 + SC_PEC_DYNAMIC) & 0x3f;
    }
    return sec;   /* the fetch-unit link feeding the (possibly scaled) plane */
}

static bool imx95_dpu_gfx_update(void *opaque)
{
    DPUConsoleCtx *ctx = opaque;
    IMX95DPUState *s = ctx->s;
    int st = ctx->stream;
    QemuConsole *con = st ? s->con1 : s->con;
    DisplaySurface *surface = qemu_console_surface(con);
    hwaddr fg = DPU_FRAMEGEN(st);
    static const hwaddr lb_ofs[6] = { 0x170000, 0x180000, 0x190000,
                                      0x1a0000, 0x1b0000, 0x1c0000 };
    uint32_t w, h;
    int cur, guard, planes = 0;

    if (!imx95_dpu_display_on(s, fg, &w, &h)) {
        return true;   /* this CRTC not driving a display yet */
    }
    if (surface_width(surface) != (int)w || surface_height(surface) != (int)h) {
        qemu_console_resize(con, w, h);
        surface = qemu_console_surface(con);
    }
    /* Background (ConstFrame): clear to black; opaque planes paint over it. */
    memset(surface_data(surface), 0, (size_t)surface_stride(surface) * h);

    /*
     * Composite this stream's LayerBlend chain bottom-up: the bottom LayerBlend
     * takes a ConstFrame as its primary input and the primary plane as
     * secondary; each one above takes the previous LayerBlend's output as
     * primary and another plane as secondary. Each stream roots at its own
     * ConstFrame(s), so the chains for the two pixel pipelines stay separate.
     */
    cur = -1;
    for (int i = 0; i < 6; i++) {
        uint32_t dyn = dpu_r(s, lb_ofs[i] + DPU_LB_DYNAMIC);
        if (DPU_LB_CLKEN(dyn) &&
            DPU_LINK_IS_CF_STREAM(DPU_LB_PRIM(dyn), st)) {
            cur = i;
            break;
        }
    }
    for (guard = 0; cur >= 0 && guard < 6; guard++) {
        uint32_t dyn = dpu_r(s, lb_ofs[cur] + DPU_LB_DYNAMIC);
        uint32_t pos = dpu_r(s, lb_ofs[cur] + DPU_LB_POSITION);
        uint32_t dw, dh;
        uint32_t sec = imx95_dpu_resolve_chain(s, DPU_LB_SEC(dyn), &dw, &dh);
        hwaddr fl = imx95_dpu_plane_base(sec);
        hwaddr fy = imx95_dpu_fetchyuv_base(sec);
        int px = pos & 0xffff, py = (pos >> 16) & 0xffff;
        int next = -1;

        if (fl) {
            planes += imx95_dpu_blit_plane(s, surface, fl, lb_ofs[cur],
                                           px, py, dw, dh);
        } else if (fy) {
            planes += imx95_dpu_blit_yuv(s, surface, fy, lb_ofs[cur],
                                         px, py, dw, dh);
        }
        for (int j = 0; j < 6; j++) {
            uint32_t dj = dpu_r(s, lb_ofs[j] + DPU_LB_DYNAMIC);
            if (DPU_LB_CLKEN(dj) && DPU_LB_PRIM(dj) == 0x14 + cur) {
                next = j;
                break;
            }
        }
        cur = next;
    }

    /*
     * Fallback (stream 0 only): if no LayerBlend chain was active, scan the
     * primary directly (keeps the plain boot-logo path working regardless of LB
     * programming). Stream 1 has no boot-logo path — it stays blank until its
     * chain is programmed.
     */
    if (planes == 0 && st == 0) {
        imx95_dpu_blit_plane(s, surface, DPU_FETCHLAYER0, 0, 0, 0, 0, 0);
    }

    qemu_console_update(con, 0, 0, w, h);
    return true;
}

static void imx95_dpu_invalidate(void *opaque)
{
    DPUConsoleCtx *ctx = opaque;

    ctx->s->invalidate = true;
}

static const GraphicHwOps imx95_dpu_gfx_ops = {
    .invalidate = imx95_dpu_invalidate,
    .gfx_update = imx95_dpu_gfx_update,
};

/* ---- 2D blit engine ------------------------------------------------------ */

/*
 * Run the configured blit. If the source layer (FetchDecode9) is enabled with a
 * base address we copy the source rectangle to the destination (Store9);
 * otherwise we treat it as a constant-colour fill (FetchDecode9 CONSTANTCOLOR0).
 * First cut handles a same-format rectangular copy + fill honouring the source/
 * destination strides; ROP, alpha-blend and scaling come in later commits.
 */
/*
 * Blit pixel arithmetic. The blend engine computes with 10 bits per channel.
 * The conversions and roundings below were fitted against the output of
 * i.MX 95 silicon (alpha ramps, global alpha and premultiply cases), not
 * taken from documentation; they reproduce every sampled pixel.
 *
 * An 8-bit colour c becomes 10 bits by bit replication. An 8-bit alpha a
 * becomes a blend factor on a 0..1024 scale (1024 = 1.0) as 4 * (a + (a >> 7)),
 * and a product of a 10-bit value with a factor is (x * f + 512) >> 10.
 */
typedef struct BlitPix {
    uint16_t c[4];  /* R, G, B and the alpha channel's blend input, 10 bits */
    uint16_t f;     /* alpha as a blend factor, 0..1024 */
    uint8_t a;      /* alpha after the layer controls, 8 bits */
} BlitPix;

static uint32_t blit_expand10(uint32_t c)
{
    return (c << 2) | (c >> 6);
}

/* Blend factor (0..1024) of an 8-bit value. */
static uint32_t blit_factor8(uint32_t a)
{
    return (a + (a >> 7)) << 2;
}

static uint32_t blit_scale10(uint32_t x, uint32_t f)
{
    return (x * f + 512) >> 10;
}

/*
 * Buffer pixel formats. Each fetch unit and Store9 describe their buffer with
 * the bits per pixel (a multiple of 8, at most 32), COLORCOMPONENTBITS (the
 * width of each component) and COLORCOMPONENTSHIFT (its bit position in the
 * pixel, a little-endian word of bpp / 8 bytes). In both registers one byte
 * holds each component: red in [31:24], green [23:16], blue [15:8] and alpha
 * [7:0]. libg2d programs for example 8/8/8/8 at 24/16/8/0 for RGBA8888 (bytes
 * R, G, B, A) and 5/6/5/0 at 11/5/0/0 for RGB565. A width of 0 marks an absent
 * component: the fetch side reads an absent alpha as opaque and absent colour
 * as 0, the store side writes absent components as 0 (the X byte of an
 * XRGB8888 buffer becomes 0). Component widths below 10 bits are widened by
 * bit replication (0 -> 0, maximum -> maximum, alpha to 8 bits) and a store
 * keeps the top bits of the 10-bit value. This was confirmed against the
 * output of i.MX 95 silicon for the 8, 16 and 24 bits-per-pixel RGB formats.
 */
typedef struct BlitFmt {
    uint8_t bpp;
    uint8_t bits[4];    /* R, G, B, A widths */
    uint8_t shift[4];   /* R, G, B, A bit positions */
} BlitFmt;

/*
 * Decode a format; false if the registers do not describe a valid layout.
 * @yuv allows the component widths to add up to more than the pixel holds.
 */
static bool blit_fmt_decode(BlitFmt *f, uint32_t bpp, uint32_t bits,
                            uint32_t shift, bool yuv)
{
    uint32_t total = 0;

    if (!bits && bpp == 32) {
        /* Never programmed: the RGBA8888 layout libg2d uses */
        bits = 0x08080808;
        shift = 0x00081018;
    }
    if (bpp < 8 || bpp > 32 || bpp % 8) {
        return false;
    }
    f->bpp = bpp;
    for (int c = 0; c < 4; c++) {
        uint32_t sh = 24 - 8 * c;

        f->bits[c] = (bits >> sh) & 0x1f;
        f->shift[c] = (shift >> sh) & 0x1f;
        if (f->bits[c] > 10 ||
            (f->bits[c] && f->shift[c] + f->bits[c] > bpp)) {
            return false;
        }
        total += f->bits[c];
    }
    /* A packed YUV layout (e.g. YUYV) has more component bits than the pixel */
    return total && (yuv || total <= bpp);
}

/* Widen the @w-bit value @v to @n bits by bit replication. */
static uint32_t blit_replicate(uint32_t v, uint32_t w, uint32_t n)
{
    uint32_t r = 0;
    int sh = n;

    if (w > n) {
        v >>= w - n;
        w = n;
    }
    while (sh > 0) {
        sh -= w;
        r |= sh >= 0 ? v << sh : v >> -sh;
    }
    return r;
}

static uint32_t blit_ld_px(const uint8_t *p, uint32_t n)
{
    uint32_t v = 0;

    while (n--) {
        v = (v << 8) | p[n];
    }
    return v;
}

static void blit_st_px(uint8_t *p, uint32_t n, uint32_t v)
{
    for (uint32_t i = 0; i < n; i++) {
        p[i] = v >> (8 * i);
    }
}

/* A pixel value of format @f as a 10-bit pixel. */
static void blit_unpack_px(const BlitFmt *f, uint32_t v, BlitPix *o)
{
    uint32_t a = 255;

    for (int c = 0; c < 3; c++) {
        uint32_t w = f->bits[c];

        o->c[c] = w ? blit_replicate((v >> f->shift[c]) & ((1u << w) - 1),
                                     w, 10) : 0;
    }
    if (f->bits[3]) {
        a = blit_replicate((v >> f->shift[3]) & ((1u << f->bits[3]) - 1),
                           f->bits[3], 8);
    }
    o->c[3] = a << 2;
    o->f = blit_factor8(a);
    o->a = a;
}

/* A row of @w pixels of format @f in @raw to 10-bit pixels. */
static void blit_unpack_row(const BlitFmt *f, const uint8_t *raw,
                            BlitPix *out, uint32_t w)
{
    uint32_t n = f->bpp / 8;

    for (uint32_t x = 0; x < w; x++) {
        blit_unpack_px(f, blit_ld_px(raw + x * n, n), out + x);
    }
}

/* 10-bit pixels (colour c[0..2], alpha a) to a row of format @f in @raw. */
static void blit_pack_row(const BlitFmt *f, const BlitPix *px, uint8_t *raw,
                          uint32_t w)
{
    uint32_t n = f->bpp / 8;

    for (uint32_t x = 0; x < w; x++) {
        uint32_t v = 0;

        for (int c = 0; c < 3; c++) {
            if (f->bits[c]) {
                v |= (uint32_t)(px[x].c[c] >> (10 - f->bits[c])) << f->shift[c];
            }
        }
        if (f->bits[3]) {
            uint32_t a = px[x].a;

            a = f->bits[3] <= 8 ? a >> (8 - f->bits[3])
                                : a << (f->bits[3] - 8);
            v |= a << f->shift[3];
        }
        blit_st_px(raw + x * n, n, v);
    }
}

/* An 8-bit R, G, B, A colour as a 10-bit pixel. */
static void blit_px_from8(BlitPix *o, const uint8_t *rgba)
{
    for (int c = 0; c < 3; c++) {
        o->c[c] = blit_expand10(rgba[c]);
    }
    o->c[3] = rgba[3] << 2;
    o->f = blit_factor8(rgba[3]);
    o->a = rgba[3];
}

/*
 * Blend factor for channel @c (0..2 = R,G,B, 3 = A) on the 0..1024 scale.
 * @cc is the constant colour as bytes R,G,B,A.
 */
static uint32_t blit_blend_factor(uint32_t f, int c, const BlitPix *sp,
                                  const BlitPix *dp, const uint8_t *cc)
{
    switch (f) {
    case GL_ZERO:
        return 0;
    case GL_ONE:
        return 1024;
    case GL_SRC_COLOR:
        return c == 3 ? sp->f : blit_factor8(sp->c[c] >> 2);
    case GL_ONE_MINUS_SRC_COLOR:
        return 1024 - (c == 3 ? sp->f : blit_factor8(sp->c[c] >> 2));
    case GL_SRC_ALPHA:
        return sp->f;
    case GL_ONE_MINUS_SRC_ALPHA:
        return 1024 - sp->f;
    case GL_DST_ALPHA:
        return dp->f;
    case GL_ONE_MINUS_DST_ALPHA:
        return 1024 - dp->f;
    case GL_DST_COLOR:
        return c == 3 ? dp->f : blit_factor8(dp->c[c] >> 2);
    case GL_ONE_MINUS_DST_COLOR:
        return 1024 - (c == 3 ? dp->f : blit_factor8(dp->c[c] >> 2));
    case GL_SRC_ALPHA_SATURATE:
        return c == 3 ? 1024 : MIN(sp->f, 1024 - dp->f);
    case GL_CONSTANT_COLOR:
        return blit_factor8(cc[c]);
    case GL_ONE_MINUS_CONSTANT_COLOR:
        return 1024 - blit_factor8(cc[c]);
    case GL_CONSTANT_ALPHA:
        return blit_factor8(cc[3]);
    case GL_ONE_MINUS_CONSTANT_ALPHA:
        return 1024 - blit_factor8(cc[3]);
    default:
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit blend factor 0x%x\n", f);
        return 0;
    }
}

/*
 * One channel of a BlitBlend9 blend: a 10-bit colour, or for the alpha channel
 * (c == 3) an 8-bit value.
 */
static uint32_t blit_blend_channel(uint32_t func, uint32_t mode, int c,
                                  const BlitPix *sp, const BlitPix *dp,
                                  const uint8_t *cc)
{
    uint32_t x = sp->c[c], y = dp->c[c];
    /* The alpha channel sums without the rounding term, colours with it. */
    uint32_t rnd = c == 3 ? 0 : 512;
    uint32_t s = x * blit_blend_factor(BLIT_BLEND_SRC_FUNC(func), c,
                                       sp, dp, cc);
    uint32_t d = y * blit_blend_factor(BLIT_BLEND_DST_FUNC(func), c,
                                       sp, dp, cc);
    uint32_t v;

    switch (mode) {
    case GL_FUNC_ADD:
        v = (s + d + rnd) >> 10;
        break;
    case GL_FUNC_SUBTRACT:
        v = s > d ? (s - d + rnd) >> 10 : 0;
        break;
    case GL_FUNC_REVERSE_SUBTRACT:
        v = d > s ? (d - s + rnd) >> 10 : 0;
        break;
    case GL_MIN:
        v = MIN(x, y);
        break;
    case GL_MAX:
        v = MAX(x, y);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit blend mode 0x%x\n", mode);
        v = (s + d + rnd) >> 10;
        break;
    }
    v = MIN(v, 1023);
    return c == 3 ? MIN(255, (v + 2) >> 2) : v;
}

/*
 * Size of the blit: the frame FetchDecode9 produces, which for a sub-rectangle
 * is smaller than the source and destination buffers (see BLIT_FD9_FRAMEDIM).
 */
/*
 * Apply a fetch unit's LAYERPROPERTY alpha controls to a row of @w unpacked
 * pixels. @color is the unit's CONSTANTCOLOR0, alpha in [7:0]. RGBALPHASRC
 * premultiplies the colour by the pixel's alpha, RGBALPHACONST scales it by
 * the constant, ALPHACONST scales the alpha by the constant (ALPHASRC selects
 * the pixel's alpha instead of opaque as its input). A LAYERPROPERTY with no
 * alpha control set at all passes the pixels through unchanged.
 */
static void blit_layer_px(BlitPix *px, uint32_t w, uint32_t prop,
                          uint32_t color)
{
    uint32_t k = color & 0xff;

    if (!(prop & BLIT_LP_ALPHA_MASK)) {
        return;
    }
    for (uint32_t x = 0; x < w; x++) {
        BlitPix *o = px + x;
        uint32_t f = o->f;

        for (int c = 0; c < 3; c++) {
            if (prop & BLIT_LP_RGBALPHASRC) {
                o->c[c] = blit_scale10(o->c[c], f);
            }
            if (prop & BLIT_LP_RGBALPHACONST) {
                o->c[c] = blit_scale10(o->c[c], blit_factor8(k));
            }
        }
        uint32_t a = (prop & BLIT_LP_ALPHASRC) ? o->a : 255;

        if (prop & BLIT_LP_ALPHACONST) {
            /* Scale on the 0..256 range, then back to 8 bits for the factor */
            uint32_t m = ((a + (a >> 7)) * (k + (k >> 7)) + 128) >> 8;

            a = m - (m >> 7);
            o->c[3] = a << 2;
        } else {
            o->c[3] = a << 2;
        }
        o->f = blit_factor8(a);
        o->a = a;
    }
}

static void imx95_blit_frame_size(IMX95DPUState *s, uint32_t *w, uint32_t *h)
{
    uint32_t fdim = dpu_r(s, BLIT_FD9_FRAMEDIM);

    *w = BLIT_DIM_W(fdim);
    *h = BLIT_DIM_H(fdim);
}

/*
 * The blit fetch units FetchDecode9 (source) and FetchRot9 (rotation source,
 * and the destination read of a blend) share one register layout, FetchDecode9
 * sitting 8 bytes higher in its block. Offsets from the unit base:
 */
#define BLIT_FU_FD9              0x90008
#define BLIT_FU_FR9              0x80000
#define BLIT_FU_FE9              0x9fff0   /* FetchEco9, chroma planes */
#define BLIT_FU_BASEADDRESS0     0x20
#define BLIT_FU_BASEADDRESSMSB0  0x24
#define BLIT_FU_SRCBUFATTR0      0x30
#define BLIT_FU_SRCBUFDIM0       0x34
#define BLIT_FU_CCBITS0          0x38   /* COLORCOMPONENTBITS0 */
#define BLIT_FU_CCSHIFT0         0x3c   /* COLORCOMPONENTSHIFT0 */
#define BLIT_FU_LAYEROFFSET0     0x40   /* X [14:0], Y [30:16], signed */
#define BLIT_FU_CLIPOFFSET0      0x44   /* CLIPWINDOWOFFSET0, as LAYEROFFSET */
#define BLIT_FU_CLIPDIM0         0x48   /* CLIPWINDOWDIMENSIONS0 */
#define BLIT_FU_CONSTANTCOLOR0   0x4c
#define BLIT_FU_LAYERPROPERTY0   0x50
#define BLIT_FU_FRAMEDIM         0x58
/*
 * FRAMERESAMPLING: DELTAX [17:12], DELTAY [23:18], signed with two fraction
 * bits (0x04 = +1, 0x3c = -1), SWAPDIRECTION [24]; STARTX/STARTY [11:0] are
 * sub-pixel start phases (always 0 from libg2d, ignored). Frame pixel (fx, fy)
 * samples layer coordinate (fx * DELTAX, fy * DELTAY), or with SWAPDIRECTION
 * (fy * DELTAY, fx * DELTAX), and the buffer pixel is that minus LAYEROFFSET.
 * That is how libg2d mirrors and rotates: 180 = (-1, -1) with offset
 * (-(w-1), -(h-1)), flip-h = (-1, +1), flip-v = (+1, -1) on FetchDecode9; 90
 * and 270 degrees run on FetchRot9 in 16-line strips with SWAPDIRECTION and
 * (-1, +1) resp. (+1, -1). A zero delta (the register's reset value here)
 * counts as +1.
 */
#define BLIT_FU_FRAMERESAMPLING  0x5c
#define BLIT_RS_DELTA(v, sh)     (sextract32((v), (sh), 6) ?: 4)
#define BLIT_RS_SWAP             (1u << 24)

/* Format of a blit fetch unit's source buffer. */
static bool imx95_blit_fu_format(IMX95DPUState *s, hwaddr fu, BlitFmt *f,
                                 bool yuv)
{
    return blit_fmt_decode(f,
                           BLIT_FETCH_BPP(dpu_r(s, fu + BLIT_FU_SRCBUFATTR0)),
                           dpu_r(s, fu + BLIT_FU_CCBITS0),
                           dpu_r(s, fu + BLIT_FU_CCSHIFT0), yuv);
}

/* Format of the Store9 destination buffer, @bpp being its bits per pixel. */
static bool imx95_blit_store_format(IMX95DPUState *s, uint32_t bpp,
                                    BlitFmt *f)
{
    return blit_fmt_decode(f, bpp, dpu_r(s, BLIT_STORE9_CCBITS),
                           dpu_r(s, BLIT_STORE9_CCSHIFT), false);
}

/*
 * The buffer pixel (@sx, @sy) that frame pixel (@fx, @fy) samples, from the
 * unit's FRAMERESAMPLING @rs and LAYEROFFSET @lo (see above); it may lie
 * outside the buffer.
 */
static void blit_frame_to_buf(uint32_t rs, uint32_t lo, uint32_t fx,
                              uint32_t fy, int32_t *sx, int32_t *sy)
{
    int32_t dx = BLIT_RS_DELTA(rs, 12), dy = BLIT_RS_DELTA(rs, 18);

    if (rs & BLIT_RS_SWAP) {
        *sx = (int32_t)fy * dy / 4;
        *sy = (int32_t)fx * dx / 4;
    } else {
        *sx = (int32_t)fx * dx / 4;
        *sy = (int32_t)fy * dy / 4;
    }
    *sx -= sextract32(lo, 0, 15);
    *sy -= sextract32(lo, 16, 15);
}

/*
 * Fetch frame line @fy (@fw pixels of format @f) from a blit fetch unit into
 * @px, applying its FRAMERESAMPLING / LAYEROFFSET mirror and rotation but not
 * its alpha controls. Pixels that land outside the source buffer take the
 * unit's constant colour. @raw is scratch space for @fw * 4 bytes.
 */
static void imx95_blit_fetch_raw(IMX95DPUState *s, hwaddr fu,
                                 const BlitFmt *f, uint32_t fy,
                                 BlitPix *px, uint8_t *raw, uint32_t fw)
{
    uint64_t base = dpu_r(s, fu + BLIT_FU_BASEADDRESS0) |
                    ((uint64_t)dpu_r(s, fu + BLIT_FU_BASEADDRESSMSB0) << 32);
    uint32_t stride = BLIT_ATTR_STRIDE(dpu_r(s, fu + BLIT_FU_SRCBUFATTR0));
    uint32_t dim = dpu_r(s, fu + BLIT_FU_SRCBUFDIM0);
    uint32_t lo = dpu_r(s, fu + BLIT_FU_LAYEROFFSET0);
    uint32_t rs = dpu_r(s, fu + BLIT_FU_FRAMERESAMPLING);
    uint32_t color = dpu_r(s, fu + BLIT_FU_CONSTANTCOLOR0);
    int32_t bw = BLIT_DIM_W(dim), bh = BLIT_DIM_H(dim);
    uint8_t cpix[4] = { color >> 24, color >> 16, color >> 8, color };
    uint32_t n = f->bpp / 8;

    if (BLIT_RS_DELTA(rs, 12) == 4 && BLIT_RS_DELTA(rs, 18) == 4 &&
        !(rs & BLIT_RS_SWAP) && lo == 0) {
        cpu_physical_memory_read(base + (uint64_t)fy * stride, raw,
                                 (size_t)fw * n);
        blit_unpack_row(f, raw, px, fw);
    } else {
        for (uint32_t fx = 0; fx < fw; fx++) {
            int32_t sx, sy;

            blit_frame_to_buf(rs, lo, fx, fy, &sx, &sy);
            if (sx < 0 || sy < 0 || sx >= bw || sy >= bh) {
                blit_px_from8(px + fx, cpix);
            } else {
                uint8_t one[4];

                cpu_physical_memory_read(base + (uint64_t)sy * stride +
                                         (uint64_t)sx * n, one, n);
                blit_unpack_px(f, blit_ld_px(one, n), px + fx);
            }
        }
    }
    dma_account("dpu", "blit", false, (size_t)fw * n);
}

/*
 * YUV <-> RGB. The fetch units and Store9 convert with a full-range ITU-R
 * BT.601 matrix on 10-bit values, as the i.MX 95 silicon does it; the 11-bit
 * coefficients (the usual ones rounded to 1/2048), the rounding constants and
 * the filters below were fitted to its output (libg2d YUV <-> RGBA8888 on
 * every packed, semi-planar and planar format, all bytes identical), not
 * taken from documentation. Mode 1 (limited range) and 3 (BT.709) of the
 * conversion fields are not modelled and use the same matrix.
 *
 * To RGB, with y, u, v 8-bit components widened to 10 bits by replication:
 *   R = y + ((2871 * (v - 514) + 872) >> 11)
 *   G = y + ((-705 * (u - 514) - 1463 * (v - 514) + 686) >> 11)
 *   B = y + ((3629 * (u - 514) + 995) >> 11)
 * clamped to 0..1023 (514 is the widened 128).
 */
static void blit_yuv_to_rgb(BlitPix *o, uint32_t y, uint32_t u, uint32_t v)
{
    int32_t cu = (int32_t)u - 514, cv = (int32_t)v - 514;
    int32_t rgb[3] = {
        y + ((2871 * cv + 872) >> 11),
        y + ((-705 * cu - 1463 * cv + 686) >> 11),
        y + ((3629 * cu + 995) >> 11),
    };

    for (int c = 0; c < 3; c++) {
        o->c[c] = MAX(0, MIN(1023, rgb[c]));
    }
}

/*
 * Frame line @fy of a YUV source on FetchDecode9 into @px as RGB. The source
 * is packed 4:2:2, planar (luma here, chroma on FetchEco9 / FetchRot9) or
 * plain 4:4:4 (Y, U, V in the R, G, B slots of a pixel). Packed chroma
 * is co-sited with the even pixels: an odd pixel interpolates (average, rounded
 * up) between its pair's chroma and the next pair's, the last pair repeats;
 * planar chroma is replicated by the chroma units' own FRAMERESAMPLING.
 */
static void imx95_blit_fetch_yuv(IMX95DPUState *s, hwaddr fu,
                                 const BlitFmt *f, uint32_t fy,
                                 BlitPix *px, uint8_t *raw, uint32_t fw)
{
    uint32_t ctl = dpu_r(s, BLIT_FD9_CONTROL);

    if (ctl & BLIT_FD9_RASTER_YUV422) {
        uint64_t base = dpu_r(s, fu + BLIT_FU_BASEADDRESS0) |
            ((uint64_t)dpu_r(s, fu + BLIT_FU_BASEADDRESSMSB0) << 32);
        uint32_t stride = BLIT_ATTR_STRIDE(dpu_r(s, fu + BLIT_FU_SRCBUFATTR0));
        uint32_t dim = dpu_r(s, fu + BLIT_FU_SRCBUFDIM0);
        uint32_t lo = dpu_r(s, fu + BLIT_FU_LAYEROFFSET0);
        uint32_t rs = dpu_r(s, fu + BLIT_FU_FRAMERESAMPLING);
        uint32_t color = dpu_r(s, fu + BLIT_FU_CONSTANTCOLOR0);
        uint8_t cpix[4] = { color >> 24, color >> 16, color >> 8, color };
        int32_t bw = BLIT_DIM_W(dim), bh = BLIT_DIM_H(dim);
        bool swap = ctl & BLIT_FD9_RASTER_SWAP;

        for (uint32_t fx = 0; fx < fw; fx++) {
            int32_t sx, sy;
            uint8_t buf[8];
            BlitPix p[4] = { };
            uint32_t pb, avail, e0, o0, e1, o1, u, v;

            blit_frame_to_buf(rs, lo, fx, fy, &sx, &sy);
            if (sx < 0 || sy < 0 || sx >= bw || sy >= bh) {
                blit_px_from8(px + fx, cpix);
                continue;
            }
            /* The pair holding the pixel and the pair after it, 2 bytes each */
            pb = sx & ~1;
            avail = MIN(4, bw - pb);
            cpu_physical_memory_read(base + (uint64_t)sy * stride + pb * 2,
                                     buf, avail * 2);
            for (uint32_t i = 0; i < avail; i++) {
                blit_unpack_px(f, lduw_le_p(buf + i * 2), &p[i]);
            }
            /* Even pixels carry U (V when swapped), odd pixels the other */
            e0 = p[0].c[1];
            o0 = avail > 1 ? p[1].c[1] : e0;
            e1 = avail > 2 ? p[2].c[1] : e0;
            o1 = avail > 3 ? p[3].c[1] : o0;
            u = swap ? o0 : e0;
            v = swap ? e0 : o0;
            if ((ctl & BLIT_FD9_UPSAMPLE_INTERP) && (sx & 1)) {
                u = (u + (swap ? o1 : e1) + 1) >> 1;
                v = (v + (swap ? e1 : o1) + 1) >> 1;
            }
            px[fx] = p[sx & 1];
            blit_yuv_to_rgb(px + fx, p[sx & 1].c[0], u, v);
        }
        dma_account("dpu", "blit", false, (size_t)fw * 2);
        return;
    }

    imx95_blit_fetch_raw(s, fu, f, fy, px, raw, fw);
    if (((ctl >> 3) & 3) == BLIT_FD9_INPUT_COMPPACK) {
        /* Chroma planes: FetchEco9 first, FetchRot9 (nearer to us) over it */
        g_autofree BlitPix *cpx = g_new(BlitPix, fw);
        uint32_t link = dpu_r(s, BLIT_FD9_DYNAMIC) & 0x3f;
        hwaddr chain[2];
        int n = 0;

        if (link == BLIT_LINK_FETCHROT9) {
            link = dpu_r(s, BLIT_FR9_DYNAMIC) & 0x3f;
            if (link == BLIT_LINK_FETCHECO9) {
                chain[n++] = BLIT_FU_FE9;
            }
            chain[n++] = BLIT_FU_FR9;
        } else if (link == BLIT_LINK_FETCHECO9) {
            chain[n++] = BLIT_FU_FE9;
        }
        for (uint32_t x = 0; x < fw; x++) {
            px[x].c[1] = px[x].c[2] = 514;      /* no chroma: neutral */
        }
        for (int i = 0; i < n; i++) {
            BlitFmt cf;

            if (!imx95_blit_fu_format(s, chain[i], &cf, true)) {
                continue;
            }
            imx95_blit_fetch_raw(s, chain[i], &cf, fy, cpx, raw, fw);
            for (uint32_t x = 0; x < fw; x++) {
                if (cf.bits[1]) {
                    px[x].c[1] = cpx[x].c[1];
                }
                if (cf.bits[2]) {
                    px[x].c[2] = cpx[x].c[2];
                }
            }
        }
    }
    for (uint32_t x = 0; x < fw; x++) {
        blit_yuv_to_rgb(px + x, px[x].c[0], px[x].c[1], px[x].c[2]);
    }
}

/* Same, with the unit's LAYERPROPERTY alpha controls applied. */
static void imx95_blit_fetch_line(IMX95DPUState *s, hwaddr fu,
                                  const BlitFmt *f, uint32_t fy,
                                  BlitPix *px, uint8_t *raw, uint32_t fw)
{
    if (fu == BLIT_FU_FD9 &&
        (dpu_r(s, fu + BLIT_FU_LAYERPROPERTY0) & BLIT_LP_YUVCONV)) {
        imx95_blit_fetch_yuv(s, fu, f, fy, px, raw, fw);
    } else {
        imx95_blit_fetch_raw(s, fu, f, fy, px, raw, fw);
    }
    blit_layer_px(px, fw, dpu_r(s, fu + BLIT_FU_LAYERPROPERTY0),
                  dpu_r(s, fu + BLIT_FU_CONSTANTCOLOR0));
}

/*
 * FetchRot9 path (Store9 fed by FetchRot9): one rotated strip per trigger.
 * FetchRot9's frame (FRAMEDIMENSIONS) is fetched line by line through its
 * resampling and written to the Store9 base. Any RGB source and destination
 * format works; a YUV source is not modelled.
 */
static void imx95_blit_rotate(IMX95DPUState *s, uint32_t dbpp)
{
    uint32_t fdim = dpu_r(s, BLIT_FU_FR9 + BLIT_FU_FRAMEDIM);
    uint32_t dattr = dpu_r(s, BLIT_STORE9_DSTBUFATTR0);
    uint64_t dbase = dpu_r(s, BLIT_STORE9_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_STORE9_BASEADDRESSMSB0) << 32);
    uint32_t dstride = BLIT_ATTR_STRIDE(dattr);
    uint32_t fw = BLIT_DIM_W(fdim), fh = BLIT_DIM_H(fdim);
    g_autofree uint8_t *raw = NULL;
    g_autofree BlitPix *px = NULL;
    BlitFmt sf, df;

    if (dpu_r(s, BLIT_FR9_BASEADDRESS0) == 0 || dbase == 0) {
        return;
    }
    if (!imx95_blit_fu_format(s, BLIT_FU_FR9, &sf, false) ||
        !imx95_blit_store_format(s, dbpp, &df) ||
        (dpu_r(s, BLIT_FR9_LAYERPROPERTY0) & BLIT_LP_YUVCONV) ||
        ((dpu_r(s, BLIT_STORE9_CONTROL) >> 16) & 3)) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit FetchRot9 convert (src "
                      "%ubpp -> dst %ubpp) not modelled - skipped\n",
                      BLIT_FETCH_BPP(dpu_r(s, BLIT_FR9_SRCBUFATTR0)), dbpp);
        return;
    }
    raw = g_malloc((size_t)fw * 4);
    px = g_new(BlitPix, fw);
    for (uint32_t y = 0; y < fh; y++) {
        imx95_blit_fetch_line(s, BLIT_FU_FR9, &sf, y, px, raw, fw);
        blit_pack_row(&df, px, raw, fw);
        cpu_physical_memory_write(dbase + (uint64_t)y * dstride, raw,
                                  (size_t)fw * (df.bpp / 8));
        dma_account("dpu", "blit", true, (size_t)fw * (df.bpp / 8));
    }
    if (s->trace) {
        qemu_log("imx95-dpu: blit ROTATE strip %ux%u resampling=0x%08x "
                 "dst=0x%" PRIx64 "\n", fw, fh,
                 dpu_r(s, BLIT_FU_FR9 + BLIT_FU_FRAMERESAMPLING), dbase);
    }
}

/*
 * Warping (libg2d G2D_WARPING + g2d_set_warp_coordinates). FetchRot9 runs in
 * arbitrary-warp raster mode (CONTROL RASTERMODE [2:0] = 2, INPUTSELECT [4:3]
 * = 3) and takes one sample point per output pixel from a coordinate layer
 * that FetchEco9 reads (RAWPIXEL, same frame size as FetchRot9; its
 * LAYEROFFSET0 shifts the coordinate layer under the frame, as libg2d does for
 * each strip of a wide frame). The source is bilinearly interpolated at the
 * sample point. The layout of the coordinate layer is WARPCONTROL: bits per
 * coordinate pixel [5:0] (8, 16 or 32), WARPCOORDINATEMODE [9:8] and
 * WARPSYMMETRICOFFSET [12]. The names and field meanings are those of the
 * FetchWarp9 unit in the i.MX 8QM reference manual; every number below was
 * fitted to the output of i.MX 95 silicon (libg2d warp sample, PNT 32 bpp and
 * DDPNT 8 bpp), not taken from documentation.
 *
 * A coordinate pixel holds x and y, x in the upper half, as two's complement
 * values with four fraction bits: 12.4 (32 bpp), 4.4 (16 bpp), 0.4 (8 bpp).
 * Sample points are kept with five fraction bits internally (1/32 pixel):
 *   PNT   (0): the sample point itself.
 *   DPNT  (1): the vector from the previous sample point in the row (from the
 *              point above for the first pixel of a row); the start is
 *              ARBSTARTX/Y (16.5, 21 bits) before the first pixel.
 *   DDPNT (2): the change of that vector, starting from ARBDELTA (3.5 each:
 *              XX [7:0], XY [15:8] the vector to the right, YX [23:16], YY
 *              [31:24] the vector down). The vector of column 0 accumulates
 *              down the column, that of column 1 down its column and, for
 *              column 2 onwards, along the row from column 1.
 * With WARPSYMMETRICOFFSET each coordinate value gets +1/32 first.
 *
 * The sample point is rounded to 1/16 pixel, (p + 1) >> 1 in 1/16 units; pixel
 * (i, j) has its centre at (i + 1/2, j + 1/2), so the four neighbours are
 * those around q - 8 with weights (16 - f) and f. The RGB result of the sum
 * is taken on the 10-bit pixel values and rounded, (sum + 128) >> 8; the alpha
 * channel is interpolated on its 8 bits with the same rounding. Neighbours
 * outside the source buffer or its clip window read as transparent black
 * (all zero), so edge pixels fade out. Every other FetchRot9 option (FIR
 * filters, nearest mode) is not modelled.
 */
#define BLIT_FR9_RASTER_WARP(c)  (((c) & 7) == 2 && (((c) >> 3) & 3) == 3)
#define BLIT_WARP_MODE(c)        (((c) >> 8) & 3)
#define BLIT_WARP_SYMOFS         (1u << 12)
#define BLIT_WARP_MAX_SRC        (128u << 20)  /* source copy cap, bytes */

typedef struct BlitWarpSrc {
    const uint8_t *buf;
    const BlitFmt *f;
    uint32_t stride;
    int32_t w, h;       /* buffer size */
    int32_t lx, ly;     /* layer offset */
    int32_t cx0, cy0, cx1, cy1;     /* clip window, layer coordinates */
} BlitWarpSrc;

/* One source pixel, transparent black outside the buffer. */
static void blit_warp_px(const BlitWarpSrc *src, int32_t x, int32_t y,
                         BlitPix *o)
{
    uint32_t n = src->f->bpp / 8;

    if (x < src->cx0 || y < src->cy0 || x >= src->cx1 || y >= src->cy1) {
        *o = (BlitPix){ };
        return;
    }
    x -= src->lx;
    y -= src->ly;
    if (x < 0 || y < 0 || x >= src->w || y >= src->h) {
        *o = (BlitPix){ };
        return;
    }
    blit_unpack_px(src->f, blit_ld_px(src->buf + (size_t)y * src->stride +
                                      (size_t)x * n, n), o);
}

/* Bilinear sample at (@qx, @qy), 1/16 pixel, pixel centres at +8. */
static void blit_warp_sample(const BlitWarpSrc *src, int32_t qx, int32_t qy,
                             BlitPix *o)
{
    int32_t x = qx - 8, y = qy - 8;
    int32_t x0 = x >> 4, y0 = y >> 4;
    uint32_t fx = x & 15, fy = y & 15;
    uint32_t wt[4] = { (16 - fx) * (16 - fy), fx * (16 - fy),
                       (16 - fx) * fy, fx * fy };
    uint32_t acc[4] = { };
    BlitPix p[4];

    blit_warp_px(src, x0, y0, &p[0]);
    blit_warp_px(src, x0 + 1, y0, &p[1]);
    blit_warp_px(src, x0, y0 + 1, &p[2]);
    blit_warp_px(src, x0 + 1, y0 + 1, &p[3]);
    for (int i = 0; i < 4; i++) {
        for (int c = 0; c < 3; c++) {
            acc[c] += p[i].c[c] * wt[i];
        }
        acc[3] += p[i].a * wt[i];
    }
    for (int c = 0; c < 3; c++) {
        o->c[c] = (acc[c] + 128) >> 8;
    }
    o->a = (acc[3] + 128) >> 8;
    o->c[3] = o->a << 2;
    o->f = blit_factor8(o->a);
}

/* A coordinate value (x or y, 1/16 pixel) as 1/32 pixel, see above. */
static int32_t blit_warp_coord(uint32_t bpp, uint32_t raw, bool y, bool sym)
{
    int32_t v;

    switch (bpp) {
    case 32:
        v = sextract32(raw, y ? 0 : 16, 16);
        break;
    case 16:
        v = sextract32(raw, y ? 0 : 8, 8);
        break;
    default:
        v = sextract32(raw, y ? 0 : 4, 4);
        break;
    }
    return v * 2 + sym;
}

static void imx95_blit_warp(IMX95DPUState *s, uint32_t dbpp)
{
    uint32_t fdim = dpu_r(s, BLIT_FU_FR9 + BLIT_FU_FRAMEDIM);
    uint32_t dattr = dpu_r(s, BLIT_STORE9_DSTBUFATTR0);
    uint64_t dbase = dpu_r(s, BLIT_STORE9_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_STORE9_BASEADDRESSMSB0) << 32);
    uint32_t dstride = BLIT_ATTR_STRIDE(dattr);
    uint32_t fw = BLIT_DIM_W(fdim), fh = BLIT_DIM_H(fdim);
    uint32_t wc = dpu_r(s, BLIT_FR9_WARPCONTROL);
    uint32_t wbpp = wc & 0x3f, mode = BLIT_WARP_MODE(wc);
    bool sym = wc & BLIT_WARP_SYMOFS;
    uint32_t cn = wbpp / 8;
    uint32_t cattr = dpu_r(s, BLIT_FU_FE9 + BLIT_FU_SRCBUFATTR0);
    uint32_t cdim = dpu_r(s, BLIT_FU_FE9 + BLIT_FU_SRCBUFDIM0);
    uint32_t clo = dpu_r(s, BLIT_FU_FE9 + BLIT_FU_LAYEROFFSET0);
    uint64_t cbase = dpu_r(s, BLIT_FU_FE9 + BLIT_FU_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_FU_FE9 + BLIT_FU_BASEADDRESSMSB0)
                      << 32);
    uint32_t cstride = BLIT_ATTR_STRIDE(cattr);
    int32_t cw = MIN(BLIT_DIM_W(cdim), cn ? cstride / cn : 0);
    int32_t ch = BLIT_DIM_H(cdim);
    uint64_t sbase = dpu_r(s, BLIT_FR9_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_FR9_BASEADDRESSMSB0) << 32);
    uint32_t sdim = dpu_r(s, BLIT_FU_FR9 + BLIT_FU_SRCBUFDIM0);
    uint32_t slo = dpu_r(s, BLIT_FU_FR9 + BLIT_FU_LAYEROFFSET0);
    uint32_t sprop = dpu_r(s, BLIT_FR9_LAYERPROPERTY0);
    uint32_t sstride = BLIT_ATTR_STRIDE(dpu_r(s, BLIT_FR9_SRCBUFATTR0));
    BlitWarpSrc src;
    BlitFmt sf, df;
    g_autofree uint8_t *sbuf = NULL;
    g_autofree uint8_t *craw = NULL;
    g_autofree uint8_t *raw = NULL;
    g_autofree BlitPix *px = NULL;
    g_autofree int32_t *pos = NULL;
    uint64_t ssize;
    int32_t st[2] = { sextract32(dpu_r(s, BLIT_FR9_ARBSTARTX), 0, 21),
                      sextract32(dpu_r(s, BLIT_FR9_ARBSTARTY), 0, 21) };
    uint32_t dlt = dpu_r(s, BLIT_FR9_ARBDELTA);
    /* per axis, kept from row to row: vector of column 0 and 1, row start */
    int32_t v0[2], v1[2], p0[2];

    src.w = BLIT_DIM_W(sdim);
    src.h = BLIT_DIM_H(sdim);
    src.lx = sextract32(slo, 0, 15);
    src.ly = sextract32(slo, 16, 15);
    src.stride = sstride;
    /*
     * libg2d crops by pointing the buffer at the crop origin and clipping:
     * only the clip window of the layer, a source rectangle, is sampled.
     */
    src.cx0 = sextract32(dpu_r(s, BLIT_FU_FR9 + BLIT_FU_CLIPOFFSET0), 0, 15);
    src.cy0 = sextract32(dpu_r(s, BLIT_FU_FR9 + BLIT_FU_CLIPOFFSET0), 16, 15);
    src.cx1 = src.cx0 +
        BLIT_DIM_W(dpu_r(s, BLIT_FU_FR9 + BLIT_FU_CLIPDIM0));
    src.cy1 = src.cy0 +
        BLIT_DIM_H(dpu_r(s, BLIT_FU_FR9 + BLIT_FU_CLIPDIM0));

    if (sbase == 0 || dbase == 0 || cbase == 0 ||
        !imx95_blit_fu_format(s, BLIT_FU_FR9, &sf, false) ||
        !imx95_blit_store_format(s, dbpp, &df) ||
        (sprop & BLIT_LP_YUVCONV) ||
        ((dpu_r(s, BLIT_STORE9_CONTROL) >> 16) & 3) ||
        mode == 3 || (wbpp != 8 && wbpp != 16 && wbpp != 32)) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit warp (coordinate mode %u, "
                      "%u bpp, %ux%u) not modelled\n", mode, wbpp, fw, fh);
        return;
    }
    ssize = (uint64_t)sstride * (src.h - 1) + (uint64_t)src.w * (sf.bpp / 8);
    if (ssize > BLIT_WARP_MAX_SRC) {
        qemu_log_mask(LOG_GUEST_ERROR, "imx95-dpu: blit warp source of %"
                      PRIu64 " bytes too large\n", ssize);
        return;
    }
    src.f = &sf;
    sbuf = g_malloc(ssize);
    cpu_physical_memory_read(sbase, sbuf, ssize);
    dma_account("dpu", "blit", false, ssize);
    src.buf = sbuf;

    craw = g_malloc0((size_t)MAX(cw, 1) * cn);
    raw = g_malloc((size_t)fw * 4);
    px = g_new(BlitPix, fw);
    pos = g_new(int32_t, 2 * (size_t)fw);
    for (int k = 0; k < 2; k++) {
        /* ARBDELTA: dx = (XX, XY), dy = (YX, YY), signed 3.5 */
        v1[k] = (int8_t)(dlt >> (8 * k));
        v0[k] = (int8_t)(dlt >> (16 + 8 * k));
        p0[k] = st[k];
    }
    for (uint32_t y = 0; y < fh; y++) {
        int32_t cy = (int32_t)y - sextract32(clo, 16, 15);
        int32_t cx0 = -sextract32(clo, 0, 15);

        if (cy >= 0 && cy < ch && cw > 0) {
            cpu_physical_memory_read(cbase + (uint64_t)cy * cstride, craw,
                                     (size_t)cw * cn);
            dma_account("dpu", "blit", false, (size_t)cw * cn);
        } else {
            memset(craw, 0, (size_t)MAX(cw, 1) * cn);
        }
        for (int k = 0; k < 2; k++) {
            int32_t v = 0, p = 0;

            for (uint32_t x = 0; x < fw; x++) {
                int32_t cx = (int32_t)x + cx0;
                int32_t c = 0;

                if (cx >= 0 && cx < cw) {
                    c = blit_warp_coord(wbpp, blit_ld_px(craw + cx * cn, cn),
                                        k, sym);
                }
                if (mode == 0) {
                    p = c;
                } else if (mode == 1) {
                    if (x == 0) {
                        p0[k] += c;
                        p = p0[k];
                    } else {
                        p += c;
                    }
                } else if (x == 0) {
                    v0[k] += c;
                    p0[k] += v0[k];
                    p = p0[k];
                } else if (x == 1) {
                    v1[k] += c;
                    v = v1[k];
                    p += v;
                } else {
                    v += c;
                    p += v;
                }
                pos[2 * (size_t)x + k] = p;
            }
        }
        for (uint32_t x = 0; x < fw; x++) {
            blit_warp_sample(&src, (pos[2 * (size_t)x] + 1) >> 1,
                             (pos[2 * (size_t)x + 1] + 1) >> 1, px + x);
        }
        blit_layer_px(px, fw, sprop, dpu_r(s, BLIT_FR9_CONSTANTCOLOR0));
        blit_pack_row(&df, px, raw, fw);
        cpu_physical_memory_write(dbase + (uint64_t)y * dstride, raw,
                                  (size_t)fw * (df.bpp / 8));
        dma_account("dpu", "blit", true, (size_t)fw * (df.bpp / 8));
    }
    if (s->trace) {
        qemu_log("imx95-dpu: blit WARP strip %ux%u mode=%u bpp=%u dst=0x%"
                 PRIx64 "\n", fw, fh, mode, wbpp, dbase);
    }
}

/*
 * Destination planes of a YUV Store9. Each of the three planes (base address,
 * DESTINATIONBUFFERATTRIBUTES0..2) has its stride [15:0], its bits per pixel
 * [31:24], the components it holds in [23:20] (alpha, R = Y, G = U, B = V;
 * the Y plane of NV12 reads 0x2, the UV plane 0xc, I420's U and V planes 0x4
 * and 0x8) and the chroma sub-sampling in [18:17] (bit 17 horizontal, bit 18
 * vertical). The components sit in the plane's pixel as COLORCOMPONENTBITS /
 * COLORCOMPONENTSHIFT say, so NV12 and NV21 differ only in those shifts.
 */
typedef struct BlitYuvPlane {
    uint64_t base;
    uint32_t stride;
    BlitFmt f;
    bool hsub, vsub;
} BlitYuvPlane;

static bool blit_yuv_plane(IMX95DPUState *s, int p, BlitYuvPlane *pl)
{
    uint32_t attr = dpu_r(s, BLIT_STORE9_DSTBUFATTR(p));
    uint32_t comps = (attr >> 20) & 0xf;
    uint32_t bits = dpu_r(s, BLIT_STORE9_CCBITS);
    uint32_t shift = dpu_r(s, BLIT_STORE9_CCSHIFT);
    BlitFmt *f = &pl->f;

    pl->base = dpu_r(s, BLIT_STORE9_BASE(p)) |
               ((uint64_t)dpu_r(s, BLIT_STORE9_BASE(p) + 4) << 32);
    pl->stride = BLIT_ATTR_STRIDE(attr);
    pl->hsub = attr & (1u << 17);
    pl->vsub = attr & (1u << 18);
    f->bpp = BLIT_STORE_BPP(attr);
    if (!comps || !pl->base || f->bpp < 8 || f->bpp > 32 || f->bpp % 8) {
        return false;
    }
    for (int c = 0; c < 4; c++) {
        int sh = 24 - 8 * c;
        bool present = comps & (1u << (c == 3 ? 0 : c + 1));

        f->bits[c] = present ? (bits >> sh) & 0x1f : 0;
        f->shift[c] = (shift >> sh) & 0x1f;
        if (f->bits[c] > 10 || (f->bits[c] &&
                                f->shift[c] + f->bits[c] > f->bpp)) {
            return false;
        }
    }
    return true;
}

/*
 * Copy to a YUV destination: the frame from FetchDecode9 (@sfmt, RGB or YUV)
 * becomes 4:2:2 packed (Store9 CONTROL RasterMode [19:18] = 1, or 3 for V
 * before U) or planar, in the Store9 planes. Per pixel the 10-bit RGB turns
 * into Y, U and V with the full-range BT.601 matrix (11-bit coefficients),
 *   Y = (612 R + 1202 G + 234 B + 1024) >> 11
 *   U = ((-346 R - 678 G + 1024 B + 1024) >> 11) + 514
 *   V = ((1024 R - 858 G - 166 B + 1024) >> 11) + 514
 * clamped to 0..1023, and the top 8 bits are stored. Chroma is sub-sampled
 * horizontally with a 1-2-1 filter ((a + 2 b + c + 2) >> 2, edges repeated)
 * centred on the even pixels. Packed formats store the U sample in the even
 * and the V sample in the odd pixel. Planar formats additionally average each
 * chroma row with the row above ((a + b + 1) >> 1, the first row with
 * itself) and a plane with the vertical sub-sampling flag keeps the odd rows
 * only. Fitted to the output of i.MX 95 silicon for all ten libg2d YUV
 * destination formats. 4:4:4 planes get the unfiltered values.
 */
typedef struct BlitYuvStore {
    uint32_t w, ns;
    bool packed, swap;
    BlitYuvPlane pl[3];
    bool used[3];
    BlitPix *spx, *out;
    uint8_t *raw;
    uint16_t *yy, *u1, *v1, *uf, *vf, *pu, *pv, *cu, *cv;
} BlitYuvStore;

static void blit_yuv_store_free(BlitYuvStore *st)
{
    g_free(st->spx);
    g_free(st->out);
    g_free(st->raw);
    g_free(st->yy);
}

/* Set up the store of @w pixel rows; false if the planes are not usable. */
static bool blit_yuv_store_init(IMX95DPUState *s, BlitYuvStore *st,
                                uint32_t w)
{
    uint32_t ctl = dpu_r(s, BLIT_STORE9_CONTROL);

    *st = (BlitYuvStore){ .w = w, .ns = (w + 1) / 2,
                          .packed = (ctl >> 18) & 1,
                          .swap = ((ctl >> 18) & 3) == 3 };
    if (((ctl >> 20) & 3) != 1) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit YUV422 downsampling mode "
                      "%u (only 1, linear co-aligned, is modelled)\n",
                      (ctl >> 20) & 3);
    }
    for (int p = 0; p < (st->packed ? 1 : 3); p++) {
        st->used[p] = blit_yuv_plane(s, p, &st->pl[p]);
    }
    if (!st->used[0]) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit YUV destination without "
                      "a luma plane not modelled - skipped\n");
        return false;
    }
    st->spx = g_new(BlitPix, w);
    st->out = g_new(BlitPix, w);
    st->raw = g_malloc((size_t)w * 4);
    st->yy = g_new0(uint16_t, 3 * w + 6 * st->ns);
    st->u1 = st->yy + w;
    st->v1 = st->u1 + w;
    st->uf = st->v1 + w;
    st->vf = st->uf + st->ns;
    st->pu = st->vf + st->ns;
    st->pv = st->pu + st->ns;
    st->cu = st->pv + st->ns;
    st->cv = st->cu + st->ns;
    return true;
}

/* Store row @y, the 10-bit RGB pixels @spx, in the planes. */
static void blit_yuv_store_row(BlitYuvStore *st, uint32_t y,
                               const BlitPix *spx)
{
    uint32_t w = st->w, ns = st->ns;
    uint16_t *yy = st->yy, *u1 = st->u1, *v1 = st->v1;
    uint16_t *uf = st->uf, *vf = st->vf, *pu = st->pu, *pv = st->pv;
    uint16_t *cu = st->cu, *cv = st->cv;
    BlitPix *out = st->out;

    for (uint32_t x = 0; x < w; x++) {
        int32_t r = spx[x].c[0], g = spx[x].c[1], b = spx[x].c[2];

        yy[x] = MIN(1023, (612 * r + 1202 * g + 234 * b + 1024) >> 11);
        u1[x] = MAX(0, MIN(1023, ((-346 * r - 678 * g + 1024 * b + 1024)
                                  >> 11) + 514));
        v1[x] = MAX(0, MIN(1023, ((1024 * r - 858 * g - 166 * b + 1024)
                                  >> 11) + 514));
    }
    for (uint32_t i = 0; i < ns; i++) {
        uint32_t x = 2 * i, l = x ? x - 1 : 0, r = MIN(x + 1, w - 1);

        uf[i] = (u1[l] + 2 * u1[x] + u1[r] + 2) >> 2;
        vf[i] = (v1[l] + 2 * v1[x] + v1[r] + 2) >> 2;
        cu[i] = (pu[i] + uf[i] + 1) >> 1;
        cv[i] = (pv[i] + vf[i] + 1) >> 1;
        if (!y) {
            cu[i] = uf[i];
            cv[i] = vf[i];
        }
    }
    for (int p = 0; p < (st->packed ? 1 : 3); p++) {
        const BlitFmt *f = &st->pl[p].f;
        uint32_t n = st->pl[p].hsub ? ns : w;
        uint32_t row = y;

        if (!st->used[p] || (st->pl[p].vsub && !(y & 1))) {
            continue;
        }
        for (uint32_t i = 0; i < n; i++) {
            BlitPix *o = out + i;

            o->a = 0;
            if (st->packed) {
                /* U on the even pixels (V when swapped), V on the odd */
                o->c[0] = yy[i];
                o->c[1] = o->c[2] = ((i & 1) ^ st->swap) ? vf[i / 2]
                                                         : uf[i / 2];
            } else if (st->pl[p].hsub) {
                o->c[0] = yy[2 * i];
                o->c[1] = cu[i];
                o->c[2] = cv[i];
            } else {
                o->c[0] = yy[i];
                o->c[1] = u1[i];
                o->c[2] = v1[i];
            }
        }
        if (st->pl[p].vsub) {
            row = y / 2;
        }
        blit_pack_row(f, out, st->raw, n);
        cpu_physical_memory_write(st->pl[p].base +
                                  (uint64_t)row * st->pl[p].stride,
                                  st->raw, (size_t)n * (f->bpp / 8));
        dma_account("dpu", "blit", true, (size_t)n * (f->bpp / 8));
    }
    memcpy(pu, uf, ns * sizeof(*pu));
    memcpy(pv, vf, ns * sizeof(*pv));
}

static void imx95_blit_copy_to_yuv(IMX95DPUState *s, const BlitFmt *sfmt,
                                   uint32_t w, uint32_t h)
{
    BlitYuvStore st;

    if (!blit_yuv_store_init(s, &st, w)) {
        return;
    }
    for (uint32_t y = 0; y < h; y++) {
        imx95_blit_fetch_line(s, BLIT_FU_FD9, sfmt, y, st.spx, st.raw, w);
        blit_yuv_store_row(&st, y, st.spx);
    }
    if (s->trace) {
        qemu_log("imx95-dpu: blit YUV store %ux%u %s dst=0x%" PRIx64 "\n",
                 w, h, st.packed ? "packed" : "planar", st.pl[0].base);
    }
    blit_yuv_store_free(&st);
}

/*
 * HScaler9 / VScaler9 arithmetic, fitted to the output of i.MX 95 silicon (the
 * register semantics are the documented ones, the numbers below are not).
 *
 * The frame goes through the two scalers one after the other, each one
 * rounding its result to the pixel precision (10 bits for colour, 8 for
 * alpha). SETUP1 holds the scale factor F = smaller size / larger size with
 * 1.0 = 0x80000; SETUP2 (the start phase) is always 0 for libg2d and is not
 * modelled. A scaler pass is a list of taps per output pixel: input index and
 * a weight on a 1.0 = 16384 scale. Every pixel's weights add up to 16384.
 *
 * Enlarging (CONTROL.SCALE_MODE = 1), linear: output x samples the input at
 * (x + 1/2) / F - 1/2 (pixel centres, clamped to the first and last pixel)
 * between its two neighbours; the weight of the right one is the fraction
 * truncated to 14 bits. The result is (v0 w0 + v1 w1 + 8192) >> 14.
 *
 * Shrinking, linear: a box filter over the input span [x, x + 1) / F in input
 * pixels (a super-sampling filter). A pixel's weight is its overlap with the
 * span times F, truncated to 14 bits; the last pixel of the span takes what
 * remains of 16384. Each product is truncated to 4 fractional bits, summed
 * and rounded: (sum (v w >> 10) + 8) >> 4. Pixels past the frame edge repeat
 * the edge pixel.
 *
 * FILTER_MODE 0 (nearest) was not sampled on the board: it takes the input
 * pixel under the output pixel's centre.
 */
#define BLIT_SC_FRAC      14
#define BLIT_SC_ONE       (1u << BLIT_SC_FRAC)
#define BLIT_SC_MAX_DIM   4096u             /* scaler width limit */
#define BLIT_SC_MAX_PIX   (16u << 20)       /* intermediate frame cap */

typedef struct BlitSc {
    uint16_t c[4];  /* R, G, B (10 bits) and A (8 bits) */
} BlitSc;

typedef struct BlitScTaps {
    uint32_t *start;    /* first tap of output pixel i; start[n_out] = count */
    uint32_t *idx;      /* input pixel */
    uint32_t *wt;       /* weight, 1.0 = BLIT_SC_ONE */
    bool up;            /* enlarging arithmetic */
} BlitScTaps;

static void blit_sc_taps_free(BlitScTaps *t)
{
    if (t) {
        g_free(t->start);
        g_free(t->idx);
        g_free(t->wt);
        g_free(t);
    }
}

/* Taps that map @n_in pixels to @n_out with scale factor @F (see above). */
static BlitScTaps *blit_sc_taps(uint32_t n_in, uint32_t n_out, uint32_t F,
                                bool up, bool linear)
{
    BlitScTaps *t = g_new0(BlitScTaps, 1);
    uint32_t cap = n_in + 2 * n_out + 8, n = 0;

    t->up = up;
    t->start = g_new(uint32_t, n_out + 1);
    t->idx = g_new(uint32_t, cap);
    t->wt = g_new(uint32_t, cap);
    for (uint32_t x = 0; x < n_out; x++) {
        t->start[x] = n;
        if (!linear) {
            /* centre of output pixel x in input pixels */
            uint64_t i = up ? ((2 * (uint64_t)x + 1) * F) >> 20
                            : ((2 * (uint64_t)x + 1) << 18) / F;

            t->idx[n] = MIN(i, n_in - 1);
            t->wt[n++] = BLIT_SC_ONE;
        } else if (up) {
            int64_t pos = (2 * (int64_t)x + 1) * F - (1 << 19);   /* 2^-20 */
            uint64_t i0 = pos < 0 ? 0 : pos >> 20;

            if (i0 + 1 >= n_in) {
                t->idx[n] = n_in - 1;
                t->wt[n++] = BLIT_SC_ONE;
            } else {
                uint32_t w1 = ((pos < 0 ? 0 : pos) & 0xfffff) >>
                              (20 - BLIT_SC_FRAC);

                t->idx[n] = i0;
                t->wt[n++] = BLIT_SC_ONE - w1;
                t->idx[n] = i0 + 1;
                t->wt[n++] = w1;
            }
        } else {
            /* span in units of 1 / F input pixels: [x, x + 1) * 2^19 */
            uint64_t a = (uint64_t)x << 19, b = a + (1u << 19);
            uint32_t sum = 0, first = n;

            for (uint64_t i = a / F; i * F < b && n + 1 < cap; i++) {
                uint64_t lo = MAX(a, i * F), hi = MIN(b, (i + 1) * F);
                uint32_t w = (hi - lo) >> (19 - BLIT_SC_FRAC);

                t->idx[n] = MIN(i, n_in - 1);
                t->wt[n++] = w;
                sum += w;
            }
            if (n == first) {
                t->idx[n] = n_in - 1;
                t->wt[n++] = 0;
            }
            t->wt[n - 1] += BLIT_SC_ONE - sum;
        }
    }
    t->start[n_out] = n;
    return t;
}

/* Output pixel @o of a pass over the input pixels @in, @stride apart. */
static BlitSc blit_sc_px(const BlitScTaps *t, uint32_t o, const BlitSc *in,
                         size_t stride)
{
    BlitSc r;

    for (int c = 0; c < 4; c++) {
        uint32_t acc = 0, v;

        for (uint32_t k = t->start[o]; k < t->start[o + 1]; k++) {
            v = in[t->idx[k] * stride].c[c] * t->wt[k];
            acc += t->up ? v : v >> (BLIT_SC_FRAC - 4);
        }
        v = t->up ? (acc + (BLIT_SC_ONE >> 1)) >> BLIT_SC_FRAC
                  : (acc + 8) >> 4;
        r.c[c] = MIN(v, c == 3 ? 255 : 1023);
    }
    return r;
}

/* One scaler's setup from its registers; false if it does not scale. */
static bool imx95_blit_sc_axis(IMX95DPUState *s, hwaddr dyn, hwaddr ctl,
                               hwaddr setup1, hwaddr setup2, uint32_t n_in,
                               uint32_t n_out, BlitScTaps **t)
{
    uint32_t c = dpu_r(s, ctl), f = dpu_r(s, setup1) & 0xfffff;

    *t = NULL;
    if (!BLIT_SCALER_CLKEN(dpu_r(s, dyn)) || !BLIT_SCALER_ACTIVE(c) ||
        n_in == n_out) {
        return false;
    }
    if (dpu_r(s, setup2)) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: scaler start phase 0x%x not "
                      "modelled\n", dpu_r(s, setup2));
    }
    if (!f || f > 0x80000) {
        /* Not programmed (or invalid): take the factor from the sizes */
        qemu_log_mask(LOG_GUEST_ERROR, "imx95-dpu: bad scale factor 0x%x\n",
                      f);
        f = ((uint64_t)MIN(n_in, n_out) << 19) / MAX(n_in, n_out);
        f = MAX(f, 1);
    }
    *t = blit_sc_taps(n_in, n_out, f, BLIT_SCALER_UP(c),
                      BLIT_SCALER_LINEAR(c));
    return true;
}

/*
 * Scale the FetchDecode9 frame (@sw x @sh) to @w x @h and store it to the
 * Store9 buffer. The scaler order comes from the pipeline routing. Returns
 * false (nothing written) if the frame is too large for the intermediate
 * buffers.
 */
static bool imx95_blit_scale(IMX95DPUState *s, const BlitFmt *sfmt,
                             const BlitFmt *dfmt, uint32_t sw, uint32_t sh,
                             uint32_t w, uint32_t h, uint64_t dbase,
                             uint32_t dstride, bool to_yuv)
{
    BlitScTaps *ht = NULL, *vt = NULL;
    BlitYuvStore yst = { };
    bool vfirst = (dpu_r(s, BLIT_HSCALER9_DYN) & 0x3f) == BLIT_LINK_VSCALER9;
    uint32_t mw = vfirst ? sw : w;      /* width between the two passes */
    uint32_t mh = vfirst ? h : sh;
    uint32_t dn = dfmt->bpp / 8;
    g_autofree BlitSc *plane = NULL;    /* V first: the fetched frame */
    g_autofree BlitSc *mid = NULL;      /* between the passes */
    g_autofree BlitPix *px = NULL;
    g_autofree BlitPix *opx = NULL;
    g_autofree uint8_t *raw = NULL;
    g_autofree BlitSc *line = NULL;
    BlitSc *src;
    bool ok = false;

    imx95_blit_sc_axis(s, BLIT_HSCALER9_DYN, BLIT_HSCALER9_CONTROL,
                       BLIT_HSCALER9_SETUP1, BLIT_HSCALER9_SETUP2, sw, w,
                       &ht);
    imx95_blit_sc_axis(s, BLIT_VSCALER9_DYN, BLIT_VSCALER9_CONTROL,
                       BLIT_VSCALER9_SETUP1, BLIT_VSCALER9_SETUP2, sh, h,
                       &vt);
    if (to_yuv && !blit_yuv_store_init(s, &yst, w)) {
        goto out;
    }
    if (MAX(MAX(sw, w), MAX(sh, h)) > BLIT_SC_MAX_DIM ||
        (uint64_t)MAX(sw, mw) * MAX(sh, mh) > BLIT_SC_MAX_PIX) {
        qemu_log_mask(LOG_GUEST_ERROR, "imx95-dpu: scaled blit %ux%u -> %ux%u "
                      "too large\n", sw, sh, w, h);
        goto out;
    }
    mid = g_try_new(BlitSc, (size_t)mw * mh);
    if (vfirst) {
        plane = g_try_new(BlitSc, (size_t)sw * sh);
    }
    if (!mid || (vfirst && !plane)) {
        goto out;
    }
    px = g_new(BlitPix, MAX(sw, w));
    opx = g_new(BlitPix, w);
    raw = g_malloc((size_t)MAX(sw, w) * 4);
    line = g_new(BlitSc, MAX(sw, w));

    /* Fetch every source row; with H first it is scaled on the way in. */
    for (uint32_t y = 0; y < sh; y++) {
        BlitSc *row = vfirst ? plane + (size_t)y * sw : line;

        imx95_blit_fetch_line(s, BLIT_FU_FD9, sfmt, y, px, raw, sw);
        for (uint32_t x = 0; x < sw; x++) {
            row[x] = (BlitSc){ { px[x].c[0], px[x].c[1], px[x].c[2],
                                 px[x].a } };
        }
        if (!vfirst) {
            BlitSc *m = mid + (size_t)y * mw;

            for (uint32_t x = 0; x < mw; x++) {
                m[x] = ht ? blit_sc_px(ht, x, line, 1) : line[x];
            }
        }
    }
    if (vfirst) {
        for (uint32_t y = 0; y < mh; y++) {
            for (uint32_t x = 0; x < mw; x++) {
                mid[(size_t)y * mw + x] = vt ?
                    blit_sc_px(vt, y, plane + x, sw) :
                    plane[(size_t)y * sw + x];
            }
        }
    }

    /* Second pass, packed and written row by row */
    src = mid;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            BlitSc c;

            if (vfirst) {
                c = ht ? blit_sc_px(ht, x, src + (size_t)y * mw, 1) :
                         src[(size_t)y * mw + x];
            } else {
                c = vt ? blit_sc_px(vt, y, src + x, mw) :
                         src[(size_t)y * mw + x];
            }
            opx[x] = (BlitPix){ .c = { c.c[0], c.c[1], c.c[2], c.c[3] << 2 },
                                .f = blit_factor8(c.c[3]), .a = c.c[3] };
        }
        if (to_yuv) {
            blit_yuv_store_row(&yst, y, opx);
            continue;
        }
        blit_pack_row(dfmt, opx, raw, w);
        cpu_physical_memory_write(dbase + (uint64_t)y * dstride, raw,
                                  (size_t)w * dn);
        dma_account("dpu", "blit", true, (size_t)w * dn);
    }
    ok = true;
out:
    blit_yuv_store_free(&yst);
    blit_sc_taps_free(ht);
    blit_sc_taps_free(vt);
    return ok;
}

static void imx95_blit_run(IMX95DPUState *s)
{
    uint32_t store_src = dpu_r(s, BLIT_STORE9_SRCSEL) & 0x3f;
    uint32_t dattr = dpu_r(s, BLIT_STORE9_DSTBUFATTR0);
    uint64_t dbase = dpu_r(s, BLIT_STORE9_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_STORE9_BASEADDRESSMSB0) << 32);
    uint32_t dstride = BLIT_ATTR_STRIDE(dattr);
    uint32_t dbpp = BLIT_STORE_BPP(dattr) ? BLIT_STORE_BPP(dattr) : 32;
    uint32_t dbytes = dbpp / 8;
    uint32_t w, h;

    uint32_t sattr = dpu_r(s, BLIT_FD9_SRCBUFATTR0);
    uint32_t sprop = dpu_r(s, BLIT_FD9_LAYERPROPERTY0);
    uint64_t sbase = dpu_r(s, BLIT_FD9_BASEADDRESS0) |
                     ((uint64_t)dpu_r(s, BLIT_FD9_BASEADDRESSMSB0) << 32);
    uint32_t sstride = BLIT_ATTR_STRIDE(sattr);
    bool copy = (sprop & BLIT_SRCBUF_ENABLE) && sbase != 0;
    /* BlitBlend9 clocked into the pipeline and not neutral => blend. */
    bool blend = copy &&
        BLIT_BLEND9_CLKEN(dpu_r(s, BLIT_PIXENGCFG_BLEND9_DYN)) != 0 &&
        (dpu_r(s, BLIT_BLEND9_CONTROL) & BLIT_BLEND9_MODE_BLEND);
    BlitFmt sfmt, dfmt = { };
    /* The source is converted from YUV (FetchDecode9), the destination to it */
    bool src_yuv = sprop & BLIT_LP_YUVCONV;
    bool dst_yuv = (dpu_r(s, BLIT_STORE9_CONTROL) >> 16) & 3;
    bool dfmt_ok = !dst_yuv && imx95_blit_store_format(s, dbpp, &dfmt);
    bool sfmt_ok = copy && imx95_blit_fu_format(s, BLIT_FU_FD9, &sfmt, src_yuv);
    /* Both buffers are RGB formats the generic pixel path handles */
    bool rgb = copy && sfmt_ok && dfmt_ok && !src_yuv;
    /* One of them is a YUV format (a packed source needs 16 bits per pixel) */
    bool yuv = copy && sfmt_ok && (src_yuv || dst_yuv) &&
        (dst_yuv || dfmt_ok) &&
        (!src_yuv || !(dpu_r(s, BLIT_FD9_CONTROL) & BLIT_FD9_RASTER_YUV422) ||
         sfmt.bpp == 16);

    imx95_blit_frame_size(s, &w, &h);

    if (copy && ((src_yuv && ((sprop >> 17) & 3) != 2) ||
                 (dst_yuv &&
                  ((dpu_r(s, BLIT_STORE9_CONTROL) >> 16) & 3) != 2))) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit YUV conversion mode other "
                      "than full-range BT.601 not modelled - converted as "
                      "BT.601\n");
    }

    /* 64bpp is only a fill target (see the fill path below). */
    if (dbase == 0 || w == 0 || h == 0 || dbytes == 0 || dbytes > 8 ||
        (dbytes > 4 && copy)) {
        if (s->trace) {
            qemu_log("imx95-dpu: blit skipped (dbase=0x%" PRIx64 " %ux%u "
                     "dbpp=%u)\n", dbase, w, h, dbpp);
        }
        return;
    }

    /*
     * Store9 fed by FetchRot9 => rotation (same format) or colour conversion
     * (format differs). FetchDecode9 (copy/blend/scale) is the other source.
     */
    if (store_src == BLIT_STORE9_SRC_FETCHROT9 &&
        (dpu_r(s, BLIT_FR9_LAYERPROPERTY0) & BLIT_SRCBUF_ENABLE)) {
        if (BLIT_FR9_RASTER_WARP(dpu_r(s, BLIT_FR9_CONTROL))) {
            imx95_blit_warp(s, dbpp);
        } else {
            imx95_blit_rotate(s, dbpp);
        }
        return;
    }
    if (copy) {
        /*
         * The frame is the source rectangle; a scaler in scaling mode resizes
         * it to its OUTPUT_SIZE on the way to Store9.
         */
        uint32_t sw = w, sh = h;
        uint32_t hctl = dpu_r(s, BLIT_HSCALER9_CONTROL);
        uint32_t vctl = dpu_r(s, BLIT_VSCALER9_CONTROL);
        bool scaler_on =
            (BLIT_SCALER_CLKEN(dpu_r(s, BLIT_HSCALER9_DYN)) != 0 &&
             BLIT_SCALER_ACTIVE(hctl)) ||
            (BLIT_SCALER_CLKEN(dpu_r(s, BLIT_VSCALER9_DYN)) != 0 &&
             BLIT_SCALER_ACTIVE(vctl));
        bool scale;

        if (scaler_on) {
            if (BLIT_SCALER_ACTIVE(hctl)) {
                w = SC_OUTPUT_SIZE(hctl);
            }
            if (BLIT_SCALER_ACTIVE(vctl)) {
                h = SC_OUTPUT_SIZE(vctl);
            }
        }
        scale = sw != w || sh != h;

        if (!rgb && !yuv && BLIT_FETCH_BPP(sattr) != dbpp) {
            qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit format-convert (src "
                          "%ubpp -> dst %ubpp) not modelled - skipped\n",
                          BLIT_FETCH_BPP(sattr), dbpp);
            return;
        }
        if (scale) {
            /*
             * Transforming blit: HScaler9/VScaler9 in the pipeline scale the
             * source rect to the destination rect (imx95_blit_scale()).
             */
            if (!scaler_on || !(rgb || yuv)) {
                qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit transform (src "
                              "%ux%u -> dst %ux%u, scaler %s) not modelled - "
                              "skipped\n", sw, sh, w, h,
                              scaler_on ? "on" : "off");
                return;
            }
            if (blend) {
                qemu_log_mask(LOG_UNIMP, "imx95-dpu: blend combined with "
                              "scaling not modelled - scaled without "
                              "blending\n");
            }
            if (imx95_blit_scale(s, &sfmt, &dfmt, sw, sh, w, h, dbase,
                                 dstride, dst_yuv) && s->trace) {
                qemu_log("imx95-dpu: blit SCALE %ux%u -> %ux%u src=0x%" PRIx64
                         " dst=0x%" PRIx64 "\n", sw, sh, w, h, sbase, dbase);
            }
            return;
        }
        if (blend) {
            /*
             * Blend of the source with the destination's current contents,
             * per channel: CLEAR (both factors ZERO) -> 0; SRC (ONE/ZERO) is
             * a copy; DST (ZERO/ONE) keeps the destination; SRC_OVER blends
             * by source alpha. Both sides are unpacked to 10-bit pixels
             * (an absent alpha reads as opaque) and the result is packed in
             * the destination format.
             */
            uint32_t func[4], mode[4];
            uint32_t m1 = dpu_r(s, BLIT_BLEND9_BLENDMODE1);
            uint32_t m2 = dpu_r(s, BLIT_BLEND9_BLENDMODE2);
            uint32_t ccv = dpu_r(s, BLIT_BLEND9_CONSTCOLOR);
            uint8_t cc[4] = { ccv >> 24, ccv >> 16, ccv >> 8, ccv };
            g_autofree uint8_t *raw = NULL;
            g_autofree BlitPix *spx = NULL;
            g_autofree BlitPix *dpx = NULL;
            uint32_t dn = dfmt.bpp / 8;

            if (!rgb) {
                qemu_log_mask(LOG_UNIMP, "imx95-dpu: blit blend of a non-RGB "
                              "format not modelled - skipped\n");
                return;
            }
            raw = g_malloc((size_t)w * 4);
            spx = g_new(BlitPix, w);
            dpx = g_new(BlitPix, w);
            for (int c = 0; c < 4; c++) {
                func[c] = dpu_r(s, BLIT_BLEND9_REDFUNC + 4 * c);
            }
            mode[0] = m1 & 0xffff;
            mode[1] = m1 >> 16;
            mode[2] = m2 & 0xffff;
            mode[3] = m2 >> 16;

            for (uint32_t y = 0; y < h; y++) {
                /*
                 * Source via FetchDecode9. The destination is read where
                 * Store9 writes (libg2d points FetchRot9 at the same pixels)
                 * with FetchRot9's alpha controls.
                 */
                imx95_blit_fetch_line(s, BLIT_FU_FD9, &sfmt, y, spx, raw, w);
                cpu_physical_memory_read(dbase + (uint64_t)y * dstride, raw,
                                         (size_t)w * dn);
                dma_account("dpu", "blit", false, (size_t)w * dn);
                blit_unpack_row(&dfmt, raw, dpx, w);
                blit_layer_px(dpx, w, dpu_r(s, BLIT_FR9_LAYERPROPERTY0),
                              dpu_r(s, BLIT_FR9_CONSTANTCOLOR0));
                for (uint32_t x = 0; x < w; x++) {
                    BlitPix o = { };

                    for (int c = 0; c < 3; c++) {
                        o.c[c] = blit_blend_channel(func[c], mode[c], c,
                                                    &spx[x], &dpx[x], cc);
                    }
                    o.a = blit_blend_channel(func[3], mode[3], 3,
                                             &spx[x], &dpx[x], cc);
                    spx[x] = o;
                }
                blit_pack_row(&dfmt, spx, raw, w);
                cpu_physical_memory_write(dbase + (uint64_t)y * dstride, raw,
                                          (size_t)w * dn);
                dma_account("dpu", "blit", true, (size_t)w * dn);
            }
            if (s->trace) {
                qemu_log("imx95-dpu: blit BLEND %ux%u rgb=0x%08x a=0x%08x "
                         "mode=0x%04x/0x%04x dst=0x%" PRIx64 "\n", w, h,
                         func[0], func[3], mode[0], mode[3], dbase);
            }
            return;
        }
        g_autofree uint8_t *row = NULL;
        g_autofree BlitPix *px = NULL;

        if (yuv && dst_yuv) {
            imx95_blit_copy_to_yuv(s, &sfmt, w, h);
            return;
        }
        row = g_malloc((size_t)w * 4);
        px = (rgb || yuv) ? g_new(BlitPix, w) : NULL;
        for (uint32_t y = 0; y < h; y++) {
            if (rgb || yuv) {
                /*
                 * Any RGB format pair, or a YUV source converted on the way:
                 * honour mirroring and alpha controls
                 */
                imx95_blit_fetch_line(s, BLIT_FU_FD9, &sfmt, y, px, row, w);
                blit_pack_row(&dfmt, px, row, w);
            } else {
                /* Same-size non-RGB buffers (YUV, planes): raw copy */
                cpu_physical_memory_read(sbase + (uint64_t)y * sstride, row,
                                         w * dbytes);
                dma_account("dpu", "blit", false, w * dbytes);
            }
            cpu_physical_memory_write(dbase + (uint64_t)y * dstride, row,
                                      w * dbytes);
            dma_account("dpu", "blit", true, w * dbytes);
        }
        if (s->trace) {
            qemu_log("imx95-dpu: blit COPY %ux%u %ubpp src=0x%" PRIx64
                     " dst=0x%" PRIx64 "\n", w, h, dbpp, sbase, dbase);
        }
    } else {
        /*
         * CONSTANTCOLOR0 is R[31:24] G[23:16] B[15:8] A[7:0]; Store9 writes
         * RGBA8888 as bytes R,G,B,A (g2d_clear's 0xffeeddcc arrives as
         * 0xccddeeff). libg2d clears an RGBA8888 buffer as half as many 64bpp
         * pixels, each holding two copies of the colour. A fill of a 16, 24
         * or 32 bits-per-pixel RGB destination format packs the colour with
         * the Store9 component layout; other formats keep the register's
         * little-endian low bytes.
         */
        uint32_t color = dpu_r(s, BLIT_FD9_CONSTANTCOLOR0);
        uint8_t pix[8] = { color >> 24, color >> 16, color >> 8, color,
                           color >> 24, color >> 16, color >> 8, color };
        g_autofree uint8_t *row = g_malloc(w * dbytes);

        if (dfmt_ok && dbpp >= 16) {
            BlitPix p;

            blit_px_from8(&p, pix);
            blit_pack_row(&dfmt, &p, pix, 1);
        } else if (dbytes < 4) {
            stl_le_p(pix, color);
        }
        for (uint32_t x = 0; x < w; x++) {
            memcpy(row + x * dbytes, pix, dbytes);
        }
        for (uint32_t y = 0; y < h; y++) {
            cpu_physical_memory_write(dbase + (uint64_t)y * dstride, row,
                                      w * dbytes);
            dma_account("dpu", "blit", true, w * dbytes);
        }
        if (s->trace) {
            qemu_log("imx95-dpu: blit FILL %ux%u %ubpp color=0x%08x "
                     "dst=0x%" PRIx64 "\n", w, h, dbpp, color, dbase);
        }
    }
}

/*
 * ComCtrl event banks. Bank n holds events 32n..32n+31; the last bank has
 * BLIT_COMCTRL_EVENTS - 64 of them.
 */
static uint32_t *imx95_blit_status(IMX95DPUState *s, unsigned bank)
{
    switch (bank) {
    case 0:
        return &s->comctrl_status0;
    case 1:
        return &s->comctrl_status1;
    default:
        return &s->comctrl_status2;
    }
}

static uint32_t imx95_blit_bank_mask(unsigned bank)
{
    return bank == BLIT_COMCTRL_BANKS - 1 ?
           MAKE_64BIT_MASK(0, BLIT_COMCTRL_EVENTS - 32 * bank) : UINT32_MAX;
}

/*
 * Drive the ComCtrl interrupt lines: each is an event's status ANDed with its
 * enable bit (the SYNC instruction ignores the enable, 8QM RM 15.7.3.4.5.3.7).
 * The four SW events go to irqsteer inputs 1..4, Store9's three to 448..450.
 */
static void imx95_blit_update_irq(IMX95DPUState *s)
{
    uint32_t act0 = s->comctrl_status0 & dpu_r(s, BLIT_COMCTRL_INTENABLE(0));
    uint32_t act1 = s->comctrl_status1 & dpu_r(s, BLIT_COMCTRL_INTENABLE(1));

    for (int i = 0; i < DPU_NUM_BLIT_IRQ; i++) {
        qemu_set_irq(s->comctrl_irq[i], !!(act1 & (1u << (BLIT_SW0_BIT + i))));
    }
    for (int i = 0; i < DPU_NUM_STORE9_IRQ; i++) {
        qemu_set_irq(s->store9_irq[i], !!(act0 & (1u << i)));
    }
}

static bool imx95_blit_event_level(IMX95DPUState *s, unsigned id)
{
    return (*imx95_blit_status(s, id / 32) >> (id % 32)) & 1;
}

static void imx95_blit_cs_kick(IMX95DPUState *s);
static void imx95_blit_reg_write(IMX95DPUState *s, hwaddr off, uint32_t val);
static uint64_t imx95_dpu_read(void *opaque, hwaddr off, unsigned size);

/* Set an event's status (a hardware event or a PRESET write). */
static void imx95_blit_event_set(IMX95DPUState *s, unsigned id)
{
    *imx95_blit_status(s, id / 32) |= 1u << (id % 32);
    imx95_blit_update_irq(s);
    imx95_blit_cs_kick(s);
}

/* Words the command FIFO holds: the buffer size, as far as it is modelled. */
static uint32_t imx95_blit_cs_capacity(IMX95DPUState *s)
{
    uint32_t words = BLIT_CMDSEQ_SIZE_WORDS(dpu_r(s, BLIT_CMDSEQ_BUFFERSIZE));

    /* a field of 0 stands for the largest buffer */
    return words ? MIN(words, BLIT_CS_QUEUE_MAX) : BLIT_CS_QUEUE_MAX;
}

static bool imx95_blit_cs_idle(IMX95DPUState *s)
{
    return !s->cs_wait && !s->cs_queue_count && !s->cs_depth &&
           !s->blit_busy;
}

static uint32_t imx95_blit_cs_status(IMX95DPUState *s)
{
    uint32_t space = imx95_blit_cs_capacity(s) - s->cs_queue_count;
    uint32_t v = space & BLIT_CMDSEQ_ST_SPACE_MASK;

    if (imx95_blit_cs_idle(s)) {
        v |= BLIT_CMDSEQ_ST_IDLE;
    }
    if (!s->cs_queue_count) {
        v |= BLIT_CMDSEQ_ST_FIFOEMPTY;
    }
    if (!space) {
        v |= BLIT_CMDSEQ_ST_FIFOFULL;
    }
    return v;
}

/* Drop the instruction in flight: the decoder is back at an instruction. */
static void imx95_blit_cs_decoder_reset(IMX95DPUState *s)
{
    s->hif_count = 0;
    s->hif_have_off = false;
    s->cs_opw = 0;
    s->cs_args_left = 0;
    s->cs_fix = false;
}

/* Read a command word the sequencer fetches from system memory. */
static bool imx95_blit_cs_ldl(IMX95DPUState *s, uint32_t addr, uint32_t *val)
{
    hwaddr a = ((hwaddr)(dpu_r(s, BLIT_CMDSEQ_BUFFERADDRMSB) & 0xff) << 32) |
               addr;
    MemTxResult res;

    *val = address_space_ldl_le(&address_space_memory, a,
                                MEMTXATTRS_UNSPECIFIED, &res);
    return res == MEMTX_OK;
}

/* An instruction's operand words have all arrived: execute it. */
static void imx95_blit_cs_operands_done(IMX95DPUState *s)
{
    uint32_t w = s->cs_opw;
    uint32_t cnt = BLIT_HIF_C24(w);
    uint32_t inc = (w & BLIT_HIF_FIX) ? 0 : 4;
    uint32_t src = s->cs_arg[0] & ~3u;
    uint32_t dst = s->cs_arg[1] & ~3u;
    uint32_t v;

    s->cs_opw = 0;
    switch (BLIT_HIF_OP(w)) {
    case BLIT_HIF_OP_CALL:
        if (s->cs_depth >= BLIT_CS_CALL_DEPTH) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "imx95-dpu: command list calls nested too deep\n");
        } else {
            s->cs_pc[s->cs_depth++] = src;
        }
        break;
    case BLIT_HIF_OP_COPY:
        for (uint32_t i = 0; i < cnt; i++) {
            if (!imx95_blit_cs_ldl(s, src + 4 * i, &v)) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "imx95-dpu: COPY source 0x%x unreadable\n",
                              src + 4 * i);
                break;
            }
            imx95_blit_reg_write(s, dst + inc * i, v);
        }
        break;
    case BLIT_HIF_OP_CCOPY:
        for (uint32_t i = 0; i < cnt; i++) {
            v = imx95_dpu_read(s, (src + 4 * i) & (IMX95_DPU_REG_SIZE - 4), 4);
            imx95_blit_reg_write(s, dst + inc * i, v);
        }
        break;
    }
}

/* Feed one word to the sequencer's instruction decoder. */
static void imx95_blit_cs_word(IMX95DPUState *s, uint32_t word)
{
    if (s->hif_have_off) {
        s->hif_off = word;                  /* WRITE target byte offset */
        s->hif_have_off = false;
        if (!s->hif_count) {
            s->cs_fix = false;
        }
        return;
    }
    if (s->hif_count) {
        if (s->trace) {
            qemu_log("imx95-dpu: HIF wr [0x%05x] = 0x%08x\n",
                     (unsigned)s->hif_off, word);
        }
        imx95_blit_reg_write(s, s->hif_off, word);
        if (!s->cs_fix) {
            s->hif_off += 4;
        }
        if (!--s->hif_count) {
            s->cs_fix = false;
        }
        return;
    }
    if (s->cs_args_left) {
        unsigned total = BLIT_HIF_OP(s->cs_opw) == BLIT_HIF_OP_CALL ? 1 : 2;

        s->cs_arg[total - s->cs_args_left] = word;
        if (!--s->cs_args_left) {
            imx95_blit_cs_operands_done(s);
        }
        return;
    }

    if (s->trace) {
        qemu_log("imx95-dpu: HIF op 0x%08x\n", word);
    }
    switch (BLIT_HIF_OP(word)) {
    case BLIT_HIF_OP_NOP:
        break;          /* its wait cycles are not modelled */
    case BLIT_HIF_OP_WRITE:
        s->hif_count = BLIT_HIF_C24(word);  /* N values follow the offset */
        s->hif_have_off = true;
        s->cs_fix = word & BLIT_HIF_FIX;
        break;
    case BLIT_HIF_OP_COPY:
    case BLIT_HIF_OP_CCOPY:
        s->cs_opw = word;
        s->cs_args_left = 2;
        break;
    case BLIT_HIF_OP_CALL:
        s->cs_opw = word;
        s->cs_args_left = 1;
        break;
    case BLIT_HIF_OP_RET:
        if (s->cs_depth) {
            s->cs_depth--;
        } else {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "imx95-dpu: RET outside a called command list\n");
        }
        break;
    case BLIT_HIF_OP_SYNC:
        if (BLIT_SYNC_ID(word) >= BLIT_COMCTRL_EVENTS) {
            /* shadow load requests (never pending here) and HW status */
            qemu_log_mask(LOG_UNIMP, "imx95-dpu: SYNC on signal %u\n",
                          BLIT_SYNC_ID(word));
        } else if (imx95_blit_event_level(s, BLIT_SYNC_ID(word)) !=
                   BLIT_SYNC_LEVEL(word)) {
            s->cs_wait = true;
            s->cs_wait_word = word;
        }
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: sequencer instruction 0x%08x\n",
                      word);
        break;
    }
}

/*
 * Run the sequencer: release a stalled SYNC whose event has arrived, then
 * execute words (those of a CALLed list first, then the HIF queue) until it
 * stalls again or runs dry. Called whenever a word is pushed or an event
 * changes.
 */
static void imx95_blit_cs_kick(IMX95DPUState *s)
{
    uint32_t budget = BLIT_CS_CALL_WORDS;

    if (s->cs_running) {
        return;
    }
    s->cs_running = true;
    if (s->cs_wait &&
        imx95_blit_event_level(s, BLIT_SYNC_ID(s->cs_wait_word)) ==
        BLIT_SYNC_LEVEL(s->cs_wait_word)) {
        s->cs_wait = false;
    }
    while (!s->cs_wait) {
        uint32_t word;

        if (s->cs_depth) {
            uint32_t *pc = &s->cs_pc[s->cs_depth - 1];

            if (!budget-- || !imx95_blit_cs_ldl(s, *pc, &word)) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "imx95-dpu: command list at 0x%x unreadable "
                              "or without RET\n", *pc);
                s->cs_depth = 0;
                imx95_blit_cs_decoder_reset(s);
                break;
            }
            *pc += 4;
        } else if (s->cs_queue_count) {
            word = s->cs_queue[0];
            s->cs_queue_count--;
            memmove(s->cs_queue, s->cs_queue + 1,
                    s->cs_queue_count * sizeof(*s->cs_queue));
        } else {
            break;
        }
        imx95_blit_cs_word(s, word);
    }
    s->cs_running = false;
}

/* Push one word into the command FIFO (HIF write) and let the sequencer run. */
static void imx95_blit_hif_word(IMX95DPUState *s, uint32_t word)
{
    if (!s->cs_lock_cnt[BLIT_LOCK_HIF]) {
        qemu_log_mask(LOG_GUEST_ERROR, "imx95-dpu: HIF write while locked\n");
        return;
    }
    if (s->cs_queue_count >= imx95_blit_cs_capacity(s)) {
        qemu_log_mask(LOG_GUEST_ERROR, "imx95-dpu: command FIFO overflow\n");
        return;
    }
    s->cs_queue[s->cs_queue_count++] = word;
    imx95_blit_cs_kick(s);
}

/* A key written to a LockUnlock register (8QM RM 15.7.3.4.2.3.2). */
static void imx95_blit_lock_write(IMX95DPUState *s, int blk, uint32_t key)
{
    bool ok = false;

    if (!s->cs_lock_freeze[blk]) {
        switch (key) {
        case BLIT_KEY_LOCK:
            ok = s->cs_lock_cnt[blk] > 0;
            s->cs_lock_cnt[blk] -= ok;
            break;
        case BLIT_KEY_UNLOCK:
            ok = s->cs_lock_cnt[blk] < BLIT_LOCK_MAX;
            s->cs_lock_cnt[blk] += ok;
            break;
        case BLIT_KEY_PRIVILEGE:
            ok = !s->cs_lock_priv[blk];
            s->cs_lock_priv[blk] = true;
            break;
        case BLIT_KEY_UNPRIVILEGE:
            ok = s->cs_lock_priv[blk];
            s->cs_lock_priv[blk] = false;
            break;
        case BLIT_KEY_FREEZE:
            ok = true;
            s->cs_lock_freeze[blk] = true;
            break;
        }
    }
    if (!ok) {
        /* the hardware answers with a bus error */
        qemu_log_mask(LOG_GUEST_ERROR,
                      "imx95-dpu: invalid lock key 0x%08x\n", key);
    }
}

static uint32_t imx95_blit_lock_status(IMX95DPUState *s, int blk)
{
    return (s->cs_lock_cnt[blk] == 0) | (s->cs_lock_priv[blk] << 4) |
           (s->cs_lock_freeze[blk] << 8);
}

/* STORE9_TRIGGER SEQ_COMPLETE: the event follows when the pipeline is empty. */
static void imx95_blit_seq_complete(IMX95DPUState *s)
{
    /* The pipeline is empty unless a timed blit is still in flight. */
    if (s->blit_busy) {
        s->blit_seqcomp_pending = true;
        return;
    }
    imx95_blit_event_set(s, BLIT_EV_STORE9_SEQCOMP);
}

/*
 * STORE9_START: run the frame. The shadow registers load first when the
 * synchronizer was triggered (SINGLE mode) or is in AUTO mode, and the frame
 * completes when its data is in memory (8QM RM 15.7.3.4.3.2).
 */
/* ROP9: only the neutral passthrough with a single input is modelled. */
#define BLIT_ROP9_CONTROL        0x4000c
#define BLIT_ROP9_CTRL_MODE      (1u << 0)   /* 0: neutral, 1: operation */
#define BLIT_ROP9_DYNAMIC        0x41008
#define BLIT_ROP9_SEC_TERT_SEL   0x003f3f00  /* sec [13:8], tert [21:16] */

static void imx95_blit_check_rop9(IMX95DPUState *s)
{
    if (dpu_r(s, BLIT_ROP9_CONTROL) & BLIT_ROP9_CTRL_MODE) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: ROP9 operation mode 0x%x not "
                      "modelled, passing the input through\n",
                      dpu_r(s, BLIT_ROP9_CONTROL));
    }
    if (dpu_r(s, BLIT_ROP9_DYNAMIC) & BLIT_ROP9_SEC_TERT_SEL) {
        qemu_log_mask(LOG_UNIMP, "imx95-dpu: ROP9 secondary / tertiary input "
                      "(dynamic 0x%x) not modelled\n",
                      dpu_r(s, BLIT_ROP9_DYNAMIC));
    }
}

/*
 * Clock cycles the configured blit takes, from the engine's throughput: 2
 * pixels per clock for a fill, 1 for a copy, blend or scale (counted on the
 * larger of the source and destination rectangles), 0.5 for rotation and
 * warp. The pixel counts are the frame sizes the run functions use.
 */
static uint64_t imx95_blit_cycles(IMX95DPUState *s)
{
    uint32_t w, h;
    bool rot = dpu_r(s, BLIT_FR9_LAYERPROPERTY0) & BLIT_SRCBUF_ENABLE;

    if ((dpu_r(s, BLIT_STORE9_SRCSEL) & 0x3f) == BLIT_STORE9_SRC_FETCHROT9 &&
        rot) {
        uint32_t fdim = dpu_r(s, BLIT_FU_FR9 + BLIT_FU_FRAMEDIM);

        return 2 * (uint64_t)BLIT_DIM_W(fdim) * BLIT_DIM_H(fdim);
    }
    imx95_blit_frame_size(s, &w, &h);
    if (dpu_r(s, BLIT_FD9_LAYERPROPERTY0) & BLIT_SRCBUF_ENABLE) {
        uint32_t hctl = dpu_r(s, BLIT_HSCALER9_CONTROL);
        uint32_t vctl = dpu_r(s, BLIT_VSCALER9_CONTROL);
        uint64_t spx = (uint64_t)w * h;

        if (BLIT_SCALER_CLKEN(dpu_r(s, BLIT_HSCALER9_DYN)) != 0 &&
            BLIT_SCALER_ACTIVE(hctl)) {
            w = SC_OUTPUT_SIZE(hctl);
        }
        if (BLIT_SCALER_CLKEN(dpu_r(s, BLIT_VSCALER9_DYN)) != 0 &&
            BLIT_SCALER_ACTIVE(vctl)) {
            h = SC_OUTPUT_SIZE(vctl);
        }
        return MAX(spx, (uint64_t)w * h);
    }
    return DIV_ROUND_UP((uint64_t)w * h, 2);
}

/* Run the held blit from its register snapshot, then signal completion. */
static void imx95_blit_finish(IMX95DPUState *s)
{
    uint32_t *live = s->regs;

    timer_del(s->blit_timer);
    s->regs = s->blit_regs;
    imx95_blit_check_rop9(s);
    imx95_blit_run(s);
    s->regs = live;
    s->blit_busy = false;
    imx95_blit_event_set(s, BLIT_EV_STORE9_FRAMECOMP);
    if (s->blit_seqcomp_pending) {
        s->blit_seqcomp_pending = false;
        imx95_blit_event_set(s, BLIT_EV_STORE9_SEQCOMP);
    }
}

static void imx95_blit_timer_cb(void *opaque)
{
    imx95_blit_finish(opaque);
}

static void imx95_blit_start(IMX95DPUState *s)
{
    bool reload = s->store9_sync_pending ||
                  (dpu_r(s, BLIT_PIXENGCFG_STORE9_STATIC) &
                   BLIT_STORE9_SYNC_MODE_AUTO);

    s->store9_sync_pending = false;
    if (s->blit_busy) {
        /* the pipeline takes one frame at a time: finish the earlier one */
        imx95_blit_finish(s);
    }
    if (reload) {
        imx95_blit_event_set(s, BLIT_EV_STORE9_SHDLOAD);
    }
    if (s->blit_timing) {
        uint64_t ns = muldiv64(imx95_blit_cycles(s), NANOSECONDS_PER_SECOND,
                               s->blit_clock_hz);

        memcpy(s->blit_regs, s->regs, IMX95_DPU_REG_SIZE);
        s->blit_busy = true;
        timer_mod_ns(s->blit_timer,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + MAX(ns, 1));
        return;
    }
    imx95_blit_check_rop9(s);
    imx95_blit_run(s);
    imx95_blit_event_set(s, BLIT_EV_STORE9_FRAMECOMP);
}

/* The CONTROL register of the sequencer: clear bits only (write-only). */
static void imx95_blit_cs_control(IMX95DPUState *s, uint32_t val)
{
    if (val & BLIT_CMDSEQ_CTRL_CLEAR) {
        s->cs_queue_count = 0;
        s->cs_wait = false;
        s->cs_depth = 0;
        imx95_blit_cs_decoder_reset(s);
    } else if (val & BLIT_CMDSEQ_CTRL_CLRCMDBUF) {
        s->cs_queue_count = 0;
    }
    /*
     * CLRRBUF and CLRAXIW clear the prefetch buffer and the AXI write path,
     * which are not modelled.
     */
}

/* Registers the blit side handles itself instead of the plain register file */
static bool imx95_blit_owns(hwaddr off)
{
    return (off >= BLIT_CMDSEQ_HIF && off <= BLIT_CMDSEQ_LAST) ||
           (off >= BLIT_COMCTRL_INTENABLE(0) &&
            off < BLIT_COMCTRL_INTSTATUS(BLIT_COMCTRL_BANKS)) ||
           (off >= BLIT_COMCTRL_SEQ_ALIAS &&
            off < BLIT_COMCTRL_SEQ_ALIAS_END) ||
           off == BLIT_STORE9_TRIGGER || off == BLIT_STORE9_START;
}

/*
 * Write one blit register, applying side effects: the HIF pushes a command
 * word, the command buffer registers set up the sequencer, STORE9_TRIGGER and
 * STORE9_START drive the blit, and the ComCtrl interrupt registers maintain
 * the events the sequencer's SYNC and the driver's fence wait on.
 */
static void imx95_blit_reg_write(IMX95DPUState *s, hwaddr off, uint32_t val)
{
    if (off >= BLIT_COMCTRL_SEQ_ALIAS && off < BLIT_COMCTRL_SEQ_ALIAS_END) {
        off -= BLIT_COMCTRL_SEQ_ALIAS - 0x1000;
    }
    if (off >= IMX95_DPU_REG_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "imx95-dpu: write to bad offset 0x%" HWADDR_PRIx "\n",
                      off);
        return;
    }
    off &= ~(hwaddr)3;

    if (off >= BLIT_CMDSEQ_HIF && off < BLIT_CMDSEQ_HIF_END) {
        imx95_blit_hif_word(s, val);
        return;
    }
    if (off >= BLIT_COMCTRL_INTENABLE(0) &&
        off < BLIT_COMCTRL_INTSTATUS(BLIT_COMCTRL_BANKS)) {
        /* ENABLE, PRESET, CLEAR and STATUS: BLIT_COMCTRL_BANKS words each */
        unsigned idx = (off - BLIT_COMCTRL_INTENABLE(0)) / 4;
        unsigned bank = idx % BLIT_COMCTRL_BANKS;
        uint32_t *st = imx95_blit_status(s, bank);

        val &= imx95_blit_bank_mask(bank);
        switch (idx / BLIT_COMCTRL_BANKS) {
        case 0:
            s->regs[off >> 2] = val;
            break;
        case 1:
            *st |= val;
            break;
        case 2:
            *st &= ~val;
            break;
        default:
            return;     /* STATUS is read-only */
        }
        imx95_blit_update_irq(s);
        imx95_blit_cs_kick(s);
        return;
    }

    if (off >= BLIT_CMDSEQ_BUFFERADDRESS && off <= BLIT_CMDSEQ_LAST) {
        if (off == BLIT_CMDSEQ_STATUS) {
            return;     /* read-only */
        }
        if (!s->cs_lock_cnt[BLIT_LOCK_MAIN]) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "imx95-dpu: command sequencer is locked\n");
            return;
        }
        if (off == BLIT_CMDSEQ_CONTROL) {
            imx95_blit_cs_control(s, val);
            return;
        }
        s->regs[off >> 2] = val;
        return;
    }

    switch (off) {
    case BLIT_CMDSEQ_LOCKUNLOCKHIF:
        imx95_blit_lock_write(s, BLIT_LOCK_HIF, val);
        return;
    case BLIT_CMDSEQ_LOCKUNLOCK:
        imx95_blit_lock_write(s, BLIT_LOCK_MAIN, val);
        return;
    case BLIT_CMDSEQ_LOCKSTATUSHIF:
    case BLIT_CMDSEQ_LOCKSTATUS:
        return;         /* read-only */
    case BLIT_STORE9_TRIGGER:
        if (val & BLIT_STORE9_SYNC_TRIGGER) {
            s->store9_sync_pending = true;
        }
        if (val & BLIT_STORE9_SEQ_COMPLETE) {
            imx95_blit_seq_complete(s);
        }
        break;
    case BLIT_STORE9_START:
        s->regs[off >> 2] = val;
        if (val & 1) {
            imx95_blit_start(s);
        }
        return;
    default:
        break;
    }

    s->regs[off >> 2] = val;
}

static uint64_t imx95_dpu_read(void *opaque, hwaddr off, unsigned size)
{
    IMX95DPUState *s = opaque;

    if (off >= BLIT_CMDSEQ_HIF && off < BLIT_CMDSEQ_HIF_END) {
        return 0;               /* the command FIFO port reads as zero */
    }
    switch (off) {
    case BLIT_CMDSEQ_STATUS:
        return imx95_blit_cs_status(s);
    case BLIT_CMDSEQ_LOCKSTATUSHIF:
        return imx95_blit_lock_status(s, BLIT_LOCK_HIF);
    case BLIT_CMDSEQ_LOCKSTATUS:
        return imx95_blit_lock_status(s, BLIT_LOCK_MAIN);
    case BLIT_CMDSEQ_LOCKUNLOCKHIF:
    case BLIT_CMDSEQ_LOCKUNLOCK:
    case BLIT_CMDSEQ_CONTROL:
        return 0;               /* write-only */
    case BLIT_COMCTRL_INTSTATUS(0) ... BLIT_COMCTRL_INTSTATUS(2):
        return *imx95_blit_status(s, (off - BLIT_COMCTRL_INTSTATUS(0)) / 4);
    }
    if (off == DPU_INT_STATUS0) {
        return s->int_status;
    }
    if (off == DPU_INT_ENABLE0) {
        return s->int_enable;
    }
    if (off == DPU_INT2_STATUS(0)) {
        return s->int_status2[0];
    }
    if (off == DPU_INT2_STATUS(1)) {
        return s->int_status2[1];
    }
    if (off == DPU_INT2_ENABLE(0)) {
        return s->int_enable2[0];
    }
    if (off == DPU_INT2_ENABLE(1)) {
        return s->int_enable2[1];
    }
    if (off == DPU_FRAMEGEN0 + FG_FGCHSTAT ||
        off == DPU_FRAMEGEN1 + FG_FGCHSTAT) {
        /*
         * Primary channel "synced up" once the FrameGen is enabled. The CRTC
         * enable path polls this (readl_poll_timeout) and would otherwise log
         * "FrameGen primary channel isn't syncup" and abort the modeset. Leave
         * P/S-FIFOEMPTY clear so the FIFO-empty warning path stays quiet.
         */
        hwaddr fg = (off & ~0xffful);
        return (dpu_r(s, fg + FG_FGENABLE) & FG_FGEN) ? FG_PRIMSYNCSTAT : 0;
    }
    if (off == DPU_FRAMEGEN0 + FG_FGTIMESTAMP ||
        off == DPU_FRAMEGEN1 + FG_FGTIMESTAMP) {
        /* HW vblank counter: drm_crtc diffs the frame index across vblanks. */
        return s->frame_index << FG_FRAMEINDEX_SHIFT;
    }
    return dpu_r(s, off);
}

static void imx95_dpu_write(void *opaque, hwaddr off, uint64_t val,
                            unsigned size)
{
    IMX95DPUState *s = opaque;
    bool scanout_reg = in_block(off, DPU_FETCHLAYER0) ||
                       in_block(off, DPU_FRAMEGEN0) ||
                       in_block(off, DPU_FRAMEGEN1);

    /* display interrupt blocks: stream-0 (n=0) + stream-1 (disp_irq2, n=0,1) */
    switch (off) {
    case DPU_INT_ENABLE0:
        s->int_enable = val;
        imx95_dpu_update_irq(s);
        imx95_dpu_arm_vblank(s);   /* start ticking once a source is enabled */
        return;
    case DPU_INT_CLEAR0:
        s->int_status &= ~(uint32_t)val;   /* W1C ack */
        imx95_dpu_update_irq(s);
        return;
    case DPU_INT_PRESET0:
        s->int_status |= (uint32_t)val;    /* software trigger */
        imx95_dpu_update_irq(s);
        return;
    case DPU_INT2_ENABLE(0):
        s->int_enable2[0] = val;
        imx95_dpu_update_irq(s);
        imx95_dpu_arm_vblank(s);
        return;
    case DPU_INT2_ENABLE(1):
        s->int_enable2[1] = val;
        imx95_dpu_update_irq(s);
        imx95_dpu_arm_vblank(s);
        return;
    case DPU_INT2_CLEAR(0):
        s->int_status2[0] &= ~(uint32_t)val;
        imx95_dpu_update_irq(s);
        return;
    case DPU_INT2_CLEAR(1):
        s->int_status2[1] &= ~(uint32_t)val;
        imx95_dpu_update_irq(s);
        return;
    case DPU_INT2_PRESET(0):
        s->int_status2[0] |= (uint32_t)val;
        imx95_dpu_update_irq(s);
        return;
    case DPU_INT2_PRESET(1):
        s->int_status2[1] |= (uint32_t)val;
        imx95_dpu_update_irq(s);
        return;
    default:
        break;
    }

    if (imx95_blit_owns(off)) {
        imx95_blit_reg_write(s, off, (uint32_t)val);
        return;
    }

    s->regs[off >> 2] = val;

    if (scanout_reg) {
        if (s->trace) {
            qemu_log("imx95-dpu: W %s+0x%03x = 0x%08x\n",
                     in_block(off, DPU_FRAMEGEN0) ? "FG0" : "FL0",
                     (int)(off & 0xfff), (uint32_t)val);
        }
        s->invalidate = true;
    }

    /*
     * Display-pipeline write trace (IMX95_DPU_TRACE_PIPE) — used to reverse-
     * engineer the LayerBlend/ExtDst/plane routing for compositing. Covers the
     * 0xf0000.. units (constframe / fetch* / layerblend / extdst / framegen);
     * the blit blocks sit below 0xf0000 so they are not logged here.
     */
    if (s->pipe_trace && off >= 0xf0000 && off < 0x3a0000) {
        qemu_log("imx95-dpu: PIPE 0x%05x = 0x%08x\n",
                 (unsigned)off, (uint32_t)val);
    }
}

static const MemoryRegionOps imx95_dpu_ops = {
    .read = imx95_dpu_read,
    .write = imx95_dpu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = { .min_access_size = 4, .max_access_size = 4 },
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void imx95_dpu_reset(DeviceState *dev)
{
    IMX95DPUState *s = IMX95_DPU(dev);

    memset(s->regs, 0, IMX95_DPU_REG_SIZE);
    s->fb_base = 0;
    s->rows = 0;
    s->src_width = 0;
    s->invalidate = true;
    s->int_status = 0;
    s->int_enable = 0;
    s->int_status2[0] = s->int_status2[1] = 0;
    s->int_enable2[0] = s->int_enable2[1] = 0;
    s->frame_index = 0;
    s->hif_count = 0;
    s->hif_off = 0;
    s->hif_have_off = false;
    s->comctrl_status0 = 0;
    s->comctrl_status1 = 0;
    s->comctrl_status2 = 0;
    s->store9_sync_pending = false;
    s->cs_queue_count = 0;
    s->cs_wait = false;
    s->cs_depth = 0;
    s->cs_running = false;
    s->blit_busy = false;
    s->blit_seqcomp_pending = false;
    timer_del(s->blit_timer);
    imx95_blit_cs_decoder_reset(s);
    for (int i = 0; i < 2; i++) {
        s->cs_lock_cnt[i] = 1;          /* unlocked */
        s->cs_lock_priv[i] = false;
        s->cs_lock_freeze[i] = false;
    }
    s->regs[BLIT_CMDSEQ_BUFFERSIZE >> 2] = BLIT_CMDSEQ_SIZE_RESET;
    s->regs[BLIT_CMDSEQ_WATERMARK >> 2] = BLIT_CMDSEQ_WATERMARK_RESET;
    s->regs[BLIT_CMDSEQ_PREFETCHEND >> 2] = 0xfffffffcu;
    s->regs[BLIT_PIXENGCFG_STORE9_STATIC >> 2] = BLIT_STORE9_STATIC_RESET;
    imx95_dpu_update_irq(s);
    imx95_blit_update_irq(s);

    /*
     * vblank_next_ns is derived, not migrated: the timer itself is in the
     * stream (VMSTATE_TIMER_PTR), so recover the deadline from it rather than
     * adding a field and a version bump. timer_expire_time_ns() returns -1
     * when the timer is not armed, which is our "not scheduled" 0.
     */
    s->vblank_next_ns = timer_expire_time_ns(s->vblank_timer);
    if (s->vblank_next_ns < 0) {
        s->vblank_next_ns = 0;
    }
    if (s->vblank_timer) {
        timer_del(s->vblank_timer);   /* armed lazily when a source is enabled */
    }
}

static void imx95_dpu_realize(DeviceState *dev, Error **errp)
{
    IMX95DPUState *s = IMX95_DPU(dev);

    s->regs = g_malloc0(IMX95_DPU_REG_SIZE);
    s->cs_queue = g_new0(uint32_t, BLIT_CS_QUEUE_MAX);
    if (s->blit_timing) {
        if (!s->blit_clock_hz) {
            error_setg(errp, "blit-clock-hz must not be 0");
            return;
        }
        s->blit_regs = g_malloc(IMX95_DPU_REG_SIZE);
    }
    s->blit_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, imx95_blit_timer_cb, s);
    s->trace = getenv("IMX95_DPU_TRACE") != NULL;
    s->pipe_trace = getenv("IMX95_DPU_TRACE_PIPE") != NULL;
    s->invalidate = true;

    memory_region_init_io(&s->iomem, OBJECT(dev), &imx95_dpu_ops, s,
                          TYPE_IMX95_DPU, IMX95_DPU_REG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
    for (int i = 0; i < DPU_NUM_IRQ_OUT; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_out[i]);
    }
    for (int i = 0; i < DPU_NUM_BLIT_IRQ; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->comctrl_irq[i]);
    }
    for (int i = 0; i < DPU_NUM_IRQ_OUT2; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_out2[i]);
    }
    for (int i = 0; i < DPU_NUM_STORE9_IRQ; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->store9_irq[i]);
    }
    s->vblank_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, imx95_dpu_vblank_tick, s);
    for (int st = 0; st < DPU_NUM_STREAMS; st++) {
        s->ctx[st].s = s;
        s->ctx[st].stream = st;
    }
    s->con = qemu_graphic_console_create(dev, 0, &imx95_dpu_gfx_ops,
                                         &s->ctx[0]);
    s->con1 = qemu_graphic_console_create(dev, 1, &imx95_dpu_gfx_ops,
                                          &s->ctx[1]);
}

/*
 * Migration. The 4 MiB register file is the device's own backing store for
 * every block in the DPU (fetch units, layerblend, extdst, framegen, and the
 * blit pipeline), so it migrates whole: a restored guest reads back exactly
 * what it wrote, and the scanout geometry is re-derived from it on the first
 * composite after load.
 *
 * Deliberately NOT migrated: con/con1/ctx (consoles are created fresh by
 * realize on the destination), the qemu_irq lines (levels are re-asserted in
 * post_load), and trace/pipe_trace (host-side env knobs, not guest state).
 */
/*
 * A timed blit in flight is not migrated: it completes first, so the saved
 * memory and event state are those of a finished blit.
 */
static int imx95_dpu_pre_save(void *opaque)
{
    IMX95DPUState *s = opaque;

    /* completing a blit can release the sequencer to start the next one */
    while (s->blit_busy) {
        imx95_blit_finish(s);
    }
    return 0;
}

static int imx95_dpu_post_load(void *opaque, int version_id)
{
    IMX95DPUState *s = opaque;

    /*
     * IRQ line levels are not part of the stream: re-derive both the display
     * and the blit-completion outputs from the restored status/enable pairs.
     */
    imx95_dpu_update_irq(s);
    imx95_blit_update_irq(s);

    /*
     * The destination's consoles have never been painted, so the incremental
     * damage path has nothing to build on — force one full re-composite.
     */
    s->invalidate = true;
    return 0;
}

static bool imx95_dpu_cs_needed(void *opaque)
{
    IMX95DPUState *s = opaque;

    return s->comctrl_status2 || s->store9_sync_pending || s->cs_queue_count ||
           s->cs_opw || s->cs_args_left || s->cs_fix || s->cs_wait ||
           s->cs_depth || s->hif_count || s->hif_have_off ||
           s->cs_lock_cnt[0] != 1 || s->cs_lock_cnt[1] != 1 ||
           s->cs_lock_priv[0] || s->cs_lock_priv[1] ||
           s->cs_lock_freeze[0] || s->cs_lock_freeze[1];
}

static bool imx95_dpu_cs_queue_valid(void *opaque, int version_id)
{
    IMX95DPUState *s = opaque;

    return s->cs_queue_count <= BLIT_CS_QUEUE_MAX &&
           s->cs_depth <= BLIT_CS_CALL_DEPTH &&
           s->cs_lock_cnt[0] <= BLIT_LOCK_MAX &&
           s->cs_lock_cnt[1] <= BLIT_LOCK_MAX;
}

/*
 * Blit side state beyond the original stream: the third ComCtrl event bank,
 * the Store9 synchronizer, and the command sequencer's queue, instruction in
 * flight, stall and call stack, and block locks. Sent only when not at reset.
 */
static const VMStateDescription vmstate_imx95_dpu_cs = {
    .name = TYPE_IMX95_DPU "/cmdseq",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = imx95_dpu_cs_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(comctrl_status2, IMX95DPUState),
        VMSTATE_BOOL(store9_sync_pending, IMX95DPUState),
        VMSTATE_UINT32(cs_opw, IMX95DPUState),
        VMSTATE_UINT32(cs_args_left, IMX95DPUState),
        VMSTATE_UINT32_ARRAY(cs_arg, IMX95DPUState, 2),
        VMSTATE_BOOL(cs_fix, IMX95DPUState),
        VMSTATE_BOOL(cs_wait, IMX95DPUState),
        VMSTATE_UINT32(cs_wait_word, IMX95DPUState),
        VMSTATE_UINT32(cs_depth, IMX95DPUState),
        VMSTATE_UINT32_ARRAY(cs_pc, IMX95DPUState, BLIT_CS_CALL_DEPTH),
        VMSTATE_UINT8_ARRAY(cs_lock_cnt, IMX95DPUState, 2),
        VMSTATE_BOOL_ARRAY(cs_lock_priv, IMX95DPUState, 2),
        VMSTATE_BOOL_ARRAY(cs_lock_freeze, IMX95DPUState, 2),
        VMSTATE_UINT32(cs_queue_count, IMX95DPUState),
        VMSTATE_VALIDATE("command queue bounds", imx95_dpu_cs_queue_valid),
        VMSTATE_VARRAY_UINT32(cs_queue, IMX95DPUState, cs_queue_count, 0,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_imx95_dpu = {
    .name = TYPE_IMX95_DPU,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = imx95_dpu_pre_save,
    .post_load = imx95_dpu_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_POINTER_UNSAFE(regs, IMX95DPUState, 0,
                                      IMX95_DPU_REG_SIZE),
        /* stream-0 display interrupt block + the frame tick */
        VMSTATE_UINT32(int_status, IMX95DPUState),
        VMSTATE_UINT32(int_enable, IMX95DPUState),
        /* stream-1 display interrupt block (disp_irq2), registers n=0 and n=1 */
        VMSTATE_UINT32_ARRAY(int_status2, IMX95DPUState, 2),
        VMSTATE_UINT32_ARRAY(int_enable2, IMX95DPUState, 2),
        VMSTATE_UINT32(frame_index, IMX95DPUState),
        VMSTATE_TIMER_PTR(vblank_timer, IMX95DPUState),
        /*
         * The HIF decoder can be mid-burst when the save happens: a command
         * stream is written one word at a time, so hif_count/hif_off/
         * hif_have_off are live state, not scratch.
         */
        VMSTATE_UINT32(hif_count, IMX95DPUState),
        VMSTATE_UINT32(hif_off, IMX95DPUState),
        VMSTATE_BOOL(hif_have_off, IMX95DPUState),
        VMSTATE_UINT32(comctrl_status0, IMX95DPUState),
        VMSTATE_UINT32(comctrl_status1, IMX95DPUState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_imx95_dpu_cs,
        NULL
    },
};

static const Property imx95_dpu_properties[] = {
    /* complete blits after a delay from the engine's throughput */
    DEFINE_PROP_BOOL("blit-timing", IMX95DPUState, blit_timing, false),
    /* clock the throughput is counted in (assumed: 400 MHz) */
    DEFINE_PROP_UINT32("blit-clock-hz", IMX95DPUState, blit_clock_hz,
                       400000000),
};

static void imx95_dpu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = imx95_dpu_realize;
    device_class_set_legacy_reset(dc, imx95_dpu_reset);
    dc->vmsd = &vmstate_imx95_dpu;
    device_class_set_props(dc, imx95_dpu_properties);
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
    dc->desc = "NXP i.MX 95 DPU";
}

static const TypeInfo imx95_dpu_info = {
    .name           = TYPE_IMX95_DPU,
    .parent         = TYPE_SYS_BUS_DEVICE,
    .instance_size  = sizeof(IMX95DPUState),
    .class_init     = imx95_dpu_class_init,
};

static void imx95_dpu_register_types(void)
{
    type_register_static(&imx95_dpu_info);
}

type_init(imx95_dpu_register_types)
