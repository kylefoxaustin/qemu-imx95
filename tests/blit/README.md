# i.MX 95 DPU 2D blit engine — real-app end-to-end test

`run.sh` validates the DPU 2D blit engine (`hw/misc/imx95_dpu.c`) through the
whole NXP G2D stack, not just the qtest:

```
g2d_basic_test  ->  libg2d-dpu  ->  /dev/dri/renderD* (dpu95 blit render node)
                ->  Command Sequencer cmdlist  ->  our imx95.dpu blit model
                ->  destination buffer + ComCtrl completion IRQ
```

`g2d_basic_test` self-verifies its `g2d_copy` and `g2d_cache_op` results, so a
clean run proves the copy datapath end to end (the kernel-free
`tests/qtest/imx95-blit-test.c` only drives a synthetic cmdlist).

## What it checks

- `g2d_copy` self-check passes (`copy_fail=0`) — a same-format RGBA copy round
  trips correctly through the model.
- `g2d_cache_op` self-check passes (`cache_fail=0`).
- at least one RGBA blit ran against the model.
- the Porter-Duff **clear-mode blend** zeroes every pixel (`blend_clear_warn=0`)
  — g2d verifies this, so it validates the alpha-blend (BlitBlend9) math.
- every other blend case matches g2d's oracles (`blend_fail=0`): the
  Porter-Duff modes (SRC, DST, SRC/DST OVER, IN, OUT, ATOP, XOR), global alpha
  and premultiplied alpha.
- 90/180/270 degree rotation and horizontal/vertical flips (`rot_flip_fail=0`).
- sub-rectangle blits leave every pixel outside the rectangle untouched
  (`rect_fail=0`), and `g2d_clear` writes the colour, whole buffer and
  rectangle (`clear_fail=0`).

`g2d_basic_test` only times its resize, rotate-with-resize and YUV rotation
cases; the model skips YUV sources on FetchRot9.

## Colour conversion — `run-convert.sh`

`run-convert.sh` validates the blit **colour-space converter** with the
`g2d_convert.c` exerciser: it drives an `RGBA8888 -> YUYV` blit and back
(`YUYV -> RGBA8888`) and checks the round trip reproduces the four quadrant
colours (4:2:2 chroma subsampling is lossless in the flat interiors).
`g2d_basic_test`'s own `YUY2->NV12` self-check is `#if G2D_OPENCL` and so is
compiled out of the DPU build, which is why this needs its own exerciser.

`run-nv12.sh` + `g2d_nv12.c` extend the same idea to **NV12** (2-plane 4:2:0):
RGBA->NV12 writes Y to Store9 plane 0 (BASEADDRESS0, 8bpp) and interleaved Cb,Cr
to Store9 plane 1 (BASEADDRESS1, half-res); NV12->RGBA reads Y from FetchDecode9
and the chroma plane from FetchEco9 (0xa0000). The RGBA->NV12->RGBA round trip
reproduces the quadrant colours.

The model takes the direction of a conversion from the units that do it:
FetchDecode9 converts a YUV source to RGB when its LAYERPROPERTY
YUVCONVERSIONMODE [18:17] is set, and Store9 converts to a YUV destination when
STORE9_CONTROL [17:16] is set. It handles the ten YUV formats libg2d-dpu
offers (YUYV, UYVY, YVYU, VYUY, NV12, NV21, NV16, NV61, I420, YV12) as source
and destination, with the full-range BT.601 conversion and the chroma
interpolation and filtering fitted to silicon; `g2d_ref` (below) checks every
one against board hashes.

## Scaling — `run-xform.sh`

`run-xform.sh` validates the blit **scaler**. It cross-compiles a small g2d
exerciser (`g2d_scale_rot.c`, self-contained — inlined libg2d ABI, links
straight against the rootfs `libg2d.so.2`) that drives a **2× upscale**
(64×64 → 128×128, four solid colour quadrants) plus a 90° rotation, then reads
the destination back and self-checks; the harness asserts `SCALE: PASS`. The
model runs the HScaler9 and VScaler9 passes in the order the PIXENGCFG routing
gives, each with the factor and output size from its own registers: enlarging
interpolates linearly between pixel centres, shrinking is a box filter that
weights each source pixel by its overlap. `g2d_ref` checks both against board
hashes.

Rotation is reported informationally here; `run.sh` checks it through
`g2d_basic_test`. libg2d rotates in 16-line FetchRot9 strips, each with its own
source base and destination offset, using FetchRot9's FRAMERESAMPLING (negative
deltas, SWAPDIRECTION) and LAYEROFFSET. Needs an aarch64 cross compiler (`CC=`, default `aarch64-linux-gnu-gcc`);
SKIPs if absent or no BSP `libg2d`.

```
BSP_ROOTFS=<imx-image-full rootfs>  CC=aarch64-linux-gnu-gcc \
KBUILD=<kernel build>  SM_ELF=<m33_image.elf>   ./tests/blit/run-xform.sh
```

## Running

`dpu95` is built into the BSP kernel, so no modules are staged. The only
external input is the G2D userspace, harvested (readelf closure) from an
`imx-image-full` BSP rootfs. If the rootfs is absent the test SKIPs.

```
BSP_ROOTFS=<imx-image-full rootfs>   # has /opt/g2d_samples/g2d_basic_test
KBUILD=<kernel build>  SM_ELF=<m33_image.elf>   ./tests/blit/run.sh
```

Set `BLIT_TRACE=1` to capture the blit command-stream trace (verbose) to
`$QERR` for debugging the cmdlist / register decode.

## Reference blits against silicon — `g2d_ref`

`g2d_ref.c` runs a fixed table of 114 G2D operations (copy, clear, every blend
mode, global and premultiplied alpha, rotations, flips, scaling, crop,
clipping, CSC, the 12 RGB and 10 YUV formats as source and destination, and
warping with PNT, DPNT and DDPNT coordinate layers)
on inputs generated from a fixed seed, and writes each destination buffer to
`<outdir>/<case>.raw`. `g2d-ref-expected.txt` holds the SHA-256 of every case
as produced on an i.MX 95 board with the same libg2d-dpu release as the BSP
image; the run is deterministic. Running the same binary in the guest and
comparing hashes shows, case by case, where the model differs from silicon.

```
CC=<aarch64-poky-linux-gcc> SYSROOT=<recipe-sysroot with g2d.h> OUT=<dir> \
    ./tests/blit/build-g2d-ref.sh
```

## Running commands in the guest — `guest-run.sh`

Boots the BSP Linux to a root shell on a qcow2 overlay of the image (the image
itself is never written), runs the given commands, prints their output and
powers off. `--trace` sets `IMX95_DPU_TRACE=1` and keeps QEMU's stderr in
`$WORK/trace.log`; `--share DIR` exports a host directory over virtio-9p at
`/mnt/host`. Writes of more than a few KiB to the share fail in the guest, so
keep large results in the guest's `/tmp` and copy back only small files.

```
QEMU=... KERNEL=Image DTB=... SM_ELF=m33_image.elf DISK=image.wic \
    ./tests/blit/guest-run.sh --trace --share out/ -- \
    '/mnt/host/g2d_ref /tmp/o; cd /tmp/o && sha256sum *.raw > /mnt/host/sums.txt'
```

`--qemu-arg ARG` (repeatable) appends arguments to the QEMU command line, for
example `--qemu-arg -global --qemu-arg driver=imx95.dpu,property=blit-timing,value=on`
to run the guest with timed blit completion (the DPU's type name contains a
dot, so the long `-global` form is needed).

The expected hashes match in the guest for 113 of the 114 cases, with
timed completion on or off; `scale_down_50x37` differs.

`scripts/imx95-dpu-trace.py` decodes the trace: one block per blit with every
blit unit's registers (`--summary`, `--diff`, `--blit N`, `--units fd9,bb9`).
