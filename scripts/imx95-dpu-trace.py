#!/usr/bin/env python3
# Decode the i.MX 95 DPU blit register state from an IMX95_DPU_TRACE log
#
# Copyright (c) 2026, Schreibikus
#
# SPDX-License-Identifier: GPL-2.0-or-later
"""Decode the DPU blit-engine register state per blit.

Input is the QEMU stderr log of a run with IMX95_DPU_TRACE=1 (see
hw/misc/imx95_dpu.c).  The "imx95-dpu: HIF wr [off] = val" lines are the
blit-register writes made by the command sequencer; a blit starts on a write
to STORE9_START (0xe0068) with bit 0 set.  The model's own
"imx95-dpu: blit ..." lines are attached to the blit they follow.

Examples:
  imx95-dpu-trace.py --summary trace.log
  imx95-dpu-trace.py --blit 5 trace.log
  imx95-dpu-trace.py --diff --units fd9,bb9,st9 trace.log
  some-producer | imx95-dpu-trace.py --summary -

Units: fd9 (FetchDecode9), fr9 (FetchRot9), fe9 (FetchEco9), rop9, mx9
(Matrix9), hs9 (HScaler9), vs9 (VScaler9), bb9 (BlitBlend9), st9 (Store9).
The log is processed as a stream; only the register state is kept in memory.
"""
import argparse
import re
import sys

START = 0xE0068

UNITS = [
    ("fd9", "FETCHDECODE9"), ("fr9", "FETCHROT9"), ("fe9", "FETCHECO9"),
    ("rop9", "ROP9"), ("mx9", "MATRIX9"), ("hs9", "HSCALER9"),
    ("vs9", "VSCALER9"), ("bb9", "BLITBLEND9"), ("st9", "STORE9"),
]

REGS = {
    0x01008: "COMCTRL_INTERRUPTENABLE0",
    0x01014: "COMCTRL_INTERRUPTPRESET0",
    0x01018: "COMCTRL_INTERRUPTPRESET1",
    0x01020: "COMCTRL_INTERRUPTCLEAR0",
    0x0102c: "COMCTRL_INTERRUPTSTATUS0",
    0x40008: "ROP9_STATICCONTROL",
    0x4000c: "ROP9_CONTROL",
    0x41008: "PIXENGCFG_ROP9_DYNAMIC",
    0x60008: "MATRIX9_STATICCONTROL",
    0x6000c: "MATRIX9_CONTROL",
    0x61008: "PIXENGCFG_MATRIX9_DYNAMIC",
    0x70008: "BLITBLEND9_STATICCONTROL",
    0x7000c: "BLITBLEND9_CONTROL",
    0x70014: "BLITBLEND9_CONSTANTCOLOR",
    0x70018: "BLITBLEND9_COLORREDBLENDFUNCTION",
    0x7001c: "BLITBLEND9_COLORGREENBLENDFUNCTION",
    0x70020: "BLITBLEND9_COLORBLUEBLENDFUNCTION",
    0x70024: "BLITBLEND9_ALPHABLENDFUNCTION",
    0x70028: "BLITBLEND9_BLENDMODE1",
    0x7002c: "BLITBLEND9_BLENDMODE2",
    0x71008: "PIXENGCFG_BLITBLEND9_DYNAMIC",
    0x80008: "FETCHROT9_STATICCONTROL",
    0x8000c: "FETCHROT9_BURSTBUFFERMANAGEMENT",
    0x80020: "FETCHROT9_BASEADDRESS0",
    0x80024: "FETCHROT9_BASEADDRESSMSB0",
    0x80030: "FETCHROT9_SOURCEBUFFERATTRIBUTES0",
    0x80034: "FETCHROT9_SOURCEBUFFERDIMENSION0",
    0x80038: "FETCHROT9_COLORCOMPONENTBITS0",
    0x8003c: "FETCHROT9_COLORCOMPONENTSHIFT0",
    0x80040: "FETCHROT9_LAYEROFFSET0",
    0x80044: "FETCHROT9_CLIPWINDOWOFFSET0",
    0x80048: "FETCHROT9_CLIPWINDOWDIMENSIONS0",
    0x8004c: "FETCHROT9_CONSTANTCOLOR0",
    0x80050: "FETCHROT9_LAYERPROPERTY0",
    0x80058: "FETCHROT9_FRAMEDIMENSIONS",
    0x8005c: "FETCHROT9_FRAMERESAMPLING",
    0x80060: "FETCHROT9_WARPCONTROL",
    0x8007c: "FETCHROT9_ARBSTARTX",
    0x80080: "FETCHROT9_ARBSTARTY",
    0x80084: "FETCHROT9_ARBDELTA",
    0x80090: "FETCHROT9_CONTROL",
    0x86008: "PIXENGCFG_FETCHROT9_DYNAMIC",
    0x90008: "FETCHDECODE9_STATICCONTROL",
    0x9000c: "FETCHDECODE9_BURSTBUFFERMANAGEMENT",
    0x90028: "FETCHDECODE9_BASEADDRESS0",
    0x9002c: "FETCHDECODE9_BASEADDRESSMSB0",
    0x90038: "FETCHDECODE9_SOURCEBUFFERATTRIBUTES0",
    0x9003c: "FETCHDECODE9_SOURCEBUFFERDIMENSION0",
    0x90040: "FETCHDECODE9_COLORCOMPONENTBITS0",
    0x90044: "FETCHDECODE9_COLORCOMPONENTSHIFT0",
    0x90048: "FETCHDECODE9_LAYEROFFSET0",
    0x9004c: "FETCHDECODE9_CLIPWINDOWOFFSET0",
    0x90050: "FETCHDECODE9_CLIPWINDOWDIMENSIONS0",
    0x90054: "FETCHDECODE9_CONSTANTCOLOR0",
    0x90058: "FETCHDECODE9_LAYERPROPERTY0",
    0x90060: "FETCHDECODE9_FRAMEDIMENSIONS",
    0x90064: "FETCHDECODE9_FRAMERESAMPLING",
    0x90070: "FETCHDECODE9_CONTROL",
    0x91008: "PIXENGCFG_FETCHDECODE9_DYNAMIC",
    0xa0008: "FETCHECO9_STATICCONTROL",
    0xa000c: "FETCHECO9_BURSTBUFFERMANAGEMENT",
    0xa0010: "FETCHECO9_BASEADDRESS0",
    0xa0014: "FETCHECO9_BASEADDRESSMSB0",
    0xa0020: "FETCHECO9_SOURCEBUFFERATTRIBUTES0",
    0xa0024: "FETCHECO9_SOURCEBUFFERDIMENSION0",
    0xa0028: "FETCHECO9_COLORCOMPONENTBITS0",
    0xa002c: "FETCHECO9_COLORCOMPONENTSHIFT0",
    0xa0030: "FETCHECO9_LAYEROFFSET0",
    0xa0034: "FETCHECO9_CLIPWINDOWOFFSET0",
    0xa0038: "FETCHECO9_CLIPWINDOWDIMENSIONS0",
    0xa003c: "FETCHECO9_CONSTANTCOLOR0",
    0xa0040: "FETCHECO9_LAYERPROPERTY0",
    0xa0048: "FETCHECO9_FRAMEDIMENSIONS",
    0xa004c: "FETCHECO9_FRAMERESAMPLING",
    0xa0050: "FETCHECO9_CONTROL",
    0xb0008: "HSCALER9_STATICCONTROL",
    0xb000c: "HSCALER9_SETUP1",
    0xb0010: "HSCALER9_SETUP2",
    0xb0014: "HSCALER9_CONTROL",
    0xb1008: "PIXENGCFG_HSCALER9_DYNAMIC",
    0xc0008: "VSCALER9_STATICCONTROL",
    0xc000c: "VSCALER9_SETUP1",
    0xc0010: "VSCALER9_SETUP2",
    0xc0014: "VSCALER9_CONTROL",
    0xc1008: "PIXENGCFG_VSCALER9_DYNAMIC",
    0xe0008: "STORE9_STATICCONTROL",
    0xe000c: "STORE9_BURSTBUFFERMANAGEMENT",
    0xe0020: "STORE9_BASEADDRESS0",
    0xe0024: "STORE9_BASEADDRESSMSB0",
    0xe0030: "STORE9_DESTINATIONBUFFERATTRIBUTES0",
    0xe0038: "STORE9_BASEADDRESS1",
    0xe003c: "STORE9_BASEADDRESSMSB1",
    0xe0040: "STORE9_DESTINATIONBUFFERATTRIBUTES1",
    0xe0048: "STORE9_BASEADDRESS2",
    0xe004c: "STORE9_BASEADDRESSMSB2",
    0xe0050: "STORE9_DESTINATIONBUFFERATTRIBUTES2",
    0xe0054: "STORE9_DESTINATIONBUFFERDIMENSION",
    0xe0058: "STORE9_FRAMEOFFSET",
    0xe005c: "STORE9_COLORCOMPONENTBITS",
    0xe0060: "STORE9_COLORCOMPONENTSHIFT",
    0xe0064: "STORE9_CONTROL",
    0xe0068: "STORE9_START",
    0xe1008: "PIXENGCFG_STORE9_STATIC",
    0xe100c: "PIXENGCFG_STORE9_DYNAMIC",
    0xe1014: "PIXENGCFG_STORE9_TRIGGER",
}

GL_FACTORS = {
    0: "GL_ZERO", 1: "GL_ONE", 0x300: "GL_SRC_COLOR",
    0x301: "GL_ONE_MINUS_SRC_COLOR", 0x302: "GL_SRC_ALPHA",
    0x303: "GL_ONE_MINUS_SRC_ALPHA", 0x304: "GL_DST_ALPHA",
    0x305: "GL_ONE_MINUS_DST_ALPHA", 0x306: "GL_DST_COLOR",
    0x307: "GL_ONE_MINUS_DST_COLOR", 0x308: "GL_SRC_ALPHA_SATURATE",
    0x8001: "GL_CONSTANT_COLOR", 0x8002: "GL_ONE_MINUS_CONSTANT_COLOR",
    0x8003: "GL_CONSTANT_ALPHA", 0x8004: "GL_ONE_MINUS_CONSTANT_ALPHA",
}
GL_EQ = {0x8006: "GL_FUNC_ADD", 0x8007: "GL_MIN", 0x8008: "GL_MAX",
         0x800A: "GL_FUNC_SUBTRACT", 0x800B: "GL_FUNC_REVERSE_SUBTRACT"}

NAMES = {}      # offset -> (unit short name or "", full name)
for _off, _name in REGS.items():
    _u = ""
    for _short, _long in UNITS:
        if _name.startswith(_long + "_") or _name.startswith("PIXENGCFG_" + _long + "_"):
            _u = _short
            break
    NAMES[_off] = (_u, _name)
UNIT_ORDER = {s: i for i, (s, _) in enumerate(UNITS)}


def fgl(v):
    return GL_FACTORS.get(v, "0x%x" % v)


def decode(name, v):
    """Return a human-readable annotation for a register value or ''."""
    if name.endswith("FRAMEDIMENSIONS"):
        return "%dx%d" % ((v & 0xFFFF) + 1, ((v >> 16) & 0xFFFF) + 1)
    if name.endswith(("SOURCEBUFFERDIMENSION0", "DESTINATIONBUFFERDIMENSION")):
        return "%dx%d" % ((v & 0x3FFF) + 1, ((v >> 16) & 0x3FFF) + 1)
    if name.endswith("CLIPWINDOWDIMENSIONS0"):
        return "%dx%d" % ((v & 0x3FFF) + 1, ((v >> 16) & 0x3FFF) + 1)
    if name.endswith(("CLIPWINDOWOFFSET0", "LAYEROFFSET0", "FRAMEOFFSET")):
        def s16(x):
            return x - 0x10000 if x & 0x8000 else x
        return "(%d,%d)" % (s16(v & 0xFFFF), s16((v >> 16) & 0xFFFF))
    if name.endswith("FRAMERESAMPLING"):
        def s6(x):
            x &= 0x3F
            return (x - 64 if x & 0x20 else x) / 4.0
        return "dx=%g dy=%g swap=%d" % (s6(v >> 12), s6(v >> 18), (v >> 24) & 1)
    if name.startswith("BLITBLEND9_COLOR") and name.endswith("BLENDFUNCTION") \
            or name == "BLITBLEND9_ALPHABLENDFUNCTION":
        return "src=%s dst=%s" % (fgl(v & 0xFFFF), fgl(v >> 16))
    if name in ("BLITBLEND9_BLENDMODE1", "BLITBLEND9_BLENDMODE2"):
        return "color=%s alpha=%s" % (GL_EQ.get(v & 0xFFFF, "0x%x" % (v & 0xFFFF)),
                                      GL_EQ.get(v >> 16, "0x%x" % (v >> 16)))
    return ""


HIF_RE = re.compile(r"imx95-dpu: HIF wr \[0x([0-9a-fA-F]+)\] = 0x([0-9a-fA-F]+)")
LOG_RE = re.compile(r"imx95-dpu: (blit .*)")


def reg_name(off):
    u, n = NAMES.get(off, ("", None))
    return n if n else "UNKNOWN_0x%05x" % off


def unit_of(off):
    if off in NAMES:
        return NAMES[off][0]
    blk = off & 0xF0000
    return {0x90000: "fd9", 0x80000: "fr9", 0xA0000: "fe9", 0x40000: "rop9",
            0x60000: "mx9", 0xB0000: "hs9", 0xC0000: "vs9", 0x70000: "bb9",
            0xE0000: "st9"}.get(blk, "")


def fmt_reg(off, v):
    n = reg_name(off)
    d = decode(n, v)
    return "  0x%05x %-46s = 0x%08x%s" % (off, n, v, ("  [%s]" % d) if d else "")


class Blit:
    def __init__(self, idx, regs, prev):
        self.idx = idx
        self.regs = dict(regs)
        self.prev = prev
        self.logs = []


def store_src(regs):
    v = regs.get(0xE100C)
    return "0x%08x" % v if v is not None else "?"


def frame_size(regs):
    v = regs.get(0x90060)
    return decode("FETCHDECODE9_FRAMEDIMENSIONS", v) if v is not None else "?"


def blend_desc(regs):
    r = regs.get(0x70018)
    a = regs.get(0x70024)
    m = regs.get(0x70028)
    out = []
    if r is not None:
        out.append("rgb(%s,%s)" % (fgl(r & 0xFFFF), fgl(r >> 16)))
    if a is not None:
        out.append("a(%s,%s)" % (fgl(a & 0xFFFF), fgl(a >> 16)))
    if m is not None:
        out.append("mode=%s/%s" % (GL_EQ.get(m & 0xFFFF, "0x%x" % (m & 0xFFFF)),
                                   GL_EQ.get(m >> 16, "0x%x" % (m >> 16))))
    return " ".join(out) if out else "-"


def emit(b, args):
    if args.blit is not None and b.idx != args.blit:
        return
    if args.summary:
        print("blit %d: store9_src=%s frame=%s blend=%s%s" % (
            b.idx, store_src(b.regs), frame_size(b.regs), blend_desc(b.regs),
            ("  | " + " ; ".join(b.logs)) if b.logs else ""))
        return
    print("=== blit %d ===" % b.idx)
    for l in b.logs:
        print("  model: %s" % l)
    groups = {}
    for off, v in b.regs.items():
        if args.diff and b.prev is not None and b.prev.get(off) == v:
            continue
        u = unit_of(off)
        if args.units and u not in args.units:
            continue
        groups.setdefault(u, []).append((off, v))
    for u in sorted(groups, key=lambda s: UNIT_ORDER.get(s, 99)):
        label = dict(UNITS).get(u, "OTHER") if u else "OTHER"
        print(" [%s %s]%s" % (u or "?", label, " (changed)" if args.diff else ""))
        for off, v in sorted(groups[u]):
            print(fmt_reg(off, v))


def main():
    ap = argparse.ArgumentParser(
        description="Decode DPU blit register state from an IMX95_DPU_TRACE=1 QEMU log.",
        epilog="Units: " + ",".join(s for s, _ in UNITS))
    ap.add_argument("log", help="QEMU stderr log, or - for stdin")
    ap.add_argument("--diff", action="store_true",
                    help="print only registers that changed since the previous blit")
    ap.add_argument("--blit", type=int, metavar="N", help="only blit N (1-based)")
    ap.add_argument("--units", metavar="LIST",
                    help="comma-separated unit filter, e.g. fd9,bb9,st9")
    ap.add_argument("--summary", action="store_true",
                    help="one line per blit")
    args = ap.parse_args()
    if args.units:
        args.units = set(x.strip().lower() for x in args.units.split(","))
        bad = args.units - set(s for s, _ in UNITS) - {"?"}
        if bad:
            ap.error("unknown unit(s): " + ",".join(sorted(bad)))

    regs = {}
    prev = None
    cur = None
    n = 0
    f = sys.stdin if args.log == "-" else open(args.log, "r", errors="replace")
    with f:
        for line in f:
            m = HIF_RE.search(line)
            if m:
                off, val = int(m.group(1), 16), int(m.group(2), 16)
                regs[off] = val
                if off == START and (val & 1):
                    if cur is not None:
                        emit(cur, args)
                    n += 1
                    cur = Blit(n, regs, prev)
                    prev = cur.regs
                continue
            m = LOG_RE.search(line)
            if m and cur is not None:
                cur.logs.append(m.group(1).strip())
    if cur is not None:
        emit(cur, args)
    if n == 0:
        print("no blits found (was IMX95_DPU_TRACE=1 set?)", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except BrokenPipeError:
        sys.exit(0)
