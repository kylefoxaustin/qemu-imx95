# qemu-imx95

A QEMU machine type for the NXP **i.MX 95** SoC, targeting the **19x19 EVK**
(LPDDR5) variant.

> **This is a fork of QEMU mainline.** The i.MX 95 work lives on the
> `main` branch (the repository default; formerly
> named `imx95-netc`), from its tip back to the upstream branch point
> `edcc429e9e`; the vast majority of the ~129k-commit history is inherited from
> upstream QEMU. `main` is the full series — from v1 (the A55/M33/M7 complement) through
> the NETC networking, multimedia, storage/Weston, 10G real-PHY, silicon-diffed
> fidelity and U-Boot boot-chain work that followed (see the
> [Roadmap](#roadmap--milestone-history)) — in one linear history. The older
> `imx95-scaffold` branch is the pure-v1 line, kept for reference and without
> NETC. The upstream QEMU README is preserved at [`README.rst`](README.rst) —
> this file describes the i.MX 95-specific work.

qemu-imx95 is one node in a fleet of NXP QEMU ports (i.MX 91 / 93 / 95 and
the MCXN947 microcontroller) that share device models and a validation
standard. The i.MX 95 sits at the **top of the A55 line**: **six Cortex-A55**
application cores, a **Cortex-M33** running NXP's
**System Manager** (SM) firmware, and a **Cortex-M7** real-time core. Its
defining trait — unlike the i.MX 91 / 93 — is that the SM firmware on the M33 is
the **only SCMI provider**: Linux's clock, power, reset and sensor operations are
served by real NXP firmware over a mailbox, not by software inside QEMU. It is
not cycle-accurate.

It boots stock **NXP BSP Linux to userspace** on the A55 cluster, with the **real
System Manager firmware** on the emulated Cortex-M33 serving the cluster's SCMI
traffic. It also runs the **full boot chain a real board does** — boot-ROM
handover tables → SM → SPL → **U-Boot proper off eMMC** → a U-Boot prompt that
**writes eMMC** and **network-boots a Linux kernel over Ethernet** (`tftp` + `booti`)
all the way to a userspace shell. Beyond booting it brings up much of the EVK:
**NETC networking** (ENETC, TCP/IP verified byte-exact between two emulated boards), **read/write
SD/eMMC** (a real ext4 rootfs over uSDHC/ADMA), the **DPU display** — multi-plane
compositing, both pixel pipelines, a **Weston/Wayland desktop** — the **2D blit
engine** (real NXP G2D), **HW JPEG** encode/decode, **FlexCAN**, **USB** HID
keyboard, **three ASoC audio cards**, the **Neutron NPU** stack, all eight
**LPI2C** (`-device`-attachable), and the **Cortex-M33** plus a **Cortex-M7** with
A55↔M7 RPMsg. Intended use: BSP and System-Manager-firmware development,
peripheral-driver development, and CI. The code follows QEMU's own
conventions and is kept rebasable on mainline, but it is **not** headed for
qemu-devel: QEMU's contribution policy
([`docs/devel/code-provenance.rst`](docs/devel/code-provenance.rst)) declines
contributions produced with an AI coding assistant, and this one was (see
[Licence, provenance & compliance](#licence-provenance--compliance)).

The **GPU** and the **VPU** (Wave6) video codec are stubbed at probe time only —
no GPU rendering, no VPU codec — while the HW JPEG codecs are functional; and the
**Neutron NPU** brings up end to end but its proprietary compute is out of scope
(see [Known limitations](#known-limitations)).

Structural and stylistic conventions follow the upstream i.MX 8MP code
(`hw/arm/fsl-imx8mp.c`, `include/hw/arm/fsl-imx8mp.h`, `hw/arm/imx8mp-evk.c`).

**Maintainer:** Kyle Fox ([@kylefoxaustin](https://github.com/kylefoxaustin))
(see [`MAINTAINERS`](MAINTAINERS) for the canonical entry).

![i.MX 95 — six Cortex-A55 + Cortex-M33 System Manager (real SM firmware, SCMI) + Cortex-M7, the top of the A55 line](docs/images/imx95-hero.png)

![i.MX 95 booting Linux on the emulated DPU display — six A55 SMP Tux logos](docs/images/dpu-boot-logo.png)

*Real NXP BSP Linux scanned out at 1920×1200 by the emulated DPU (FetchLayer →
FrameGen), on the NXP `imx95-19x19-evk` device tree. Six Tux logos = six
Cortex-A55 cores.*

## Quickstart

This fork **builds and runs as-is** — everything needed to *use* the i.MX 95
machine is on the default `main` branch (a plain clone lands there).
Nothing needs patching.

**1. Clone and build** — a standard QEMU build (verified on Ubuntu 22.04+; see
[Building](#building) for host packages):

    git clone https://github.com/kylefoxaustin/qemu-imx95.git
    cd qemu-imx95
    mkdir build && cd build
    ../configure --target-list=aarch64-softmmu
    ninja qemu-system-aarch64
    ./qemu-system-aarch64 -M help | grep imx95     # -> imx95-19x19-evk

**2. First boot in seconds — no external artifacts.** The in-tree Cortex-M7
firmware boots the M7 standalone and writes a fingerprint the test checks.
(No SM firmware needed: the machine force-starts the M7 directly when no SM is
present. When the SM is loaded, it owns the M7 lifecycle instead.)
You need a bare-metal `arm-none-eabi` toolchain (Ubuntu: `gcc-arm-none-eabi`).
Run from the repo root (`cd ..` if you're still in `build/`):

    make -C tests/cm7-hello TOOLCHAIN=arm-none-eabi-
    tests/m7-boot/run.sh        # -> "M7 fingerprint 0xC0FFEE07 detected"

That proves the emulator end-to-end without downloading anything from NXP.

**3. The full stack — Linux + System Manager + M7.** Booting Linux to userspace
needs four artifacts built from NXP sources (the SM firmware, a kernel `Image`,
a DTB, an initramfs). They are not redistributable, so they aren't in the repo —
see [Required artifacts](#required-artifacts) for the build recipes. The repo
ships the initramfs builder (`tests/busybox-initramfs/build.sh`), so the real
work is just building the NXP SM firmware + a kernel.

**Easiest path:** `tests/swap-boot/run.sh`, with the artifact paths set via the
`QEMU`/`SM_ELF`/`KERNEL`/`DTB`/`INITRD` env vars. The script encapsulates the
canonical invocation.

**Equivalent explicit command** (for adapting to other harnesses):

```
./build/qemu-system-aarch64 -M imx95-19x19-evk -m 2G -display none \
    -kernel <Image> -dtb <imx95-19x19-evk.dtb> -initrd <initramfs.cpio.gz> \
    -append "earlycon=lpuart32,mmio32,0x44380010 console=ttyLP0,115200 cpuidle.off=1 rdinit=/init" \
    -device loader,file=<m33_image.elf>,cpu-num=6 \
    -serial mon:stdio -serial null
```

Two cmdline details are load-bearing:

- **earlycon address `0x44380010`, not `0x44380000`.** The i.MX 95 LPUART has
  VERID/PARAM/GLOBAL/PINCFG at 0x00–0x0C and BAUD at 0x10. Linux's regular
  driver applies the `reg_off = 0x10` offset to the DT base automatically;
  earlycon does not, so the cmdline address must be pre-offset.
- **`cpuidle.off=1` is required** — see [Known limitations](#known-limitations).

For the M7's SM-managed lifecycle (boot, rpmsg, fault recovery), see
[`docs/system/arm/imx95-evk.rst`](docs/system/arm/imx95-evk.rst).

## What runs today

### Scope — what's modelled, what's deferred


This machine models the **full i.MX 95 CPU complement** — all three CPU types. The headline: it boots **real Linux on the A55 cluster, with
SCMI served by the real NXP System Manager firmware** — not a software stub.

- **6× Cortex-A55 — application cluster (the headline).** Boots stock NXP BSP
  Linux 6.12.49 — and mainline aarch64 — all the way to userspace on all six
  cores.
- **1× Cortex-M33 — System Manager.** Runs the **real NXP SM firmware**, which
  is Linux's *sole* SCMI provider: clocks, power, perf/DVFS, reset and sensors
  are all served by the SM running on the emulated M33 over the MU mailbox
  cross-connect — there is no software SCMI server inside the machine.
- **1× Cortex-M7 — real-time domain.** The SM **boots, manages, and
  fault-recovers** it alongside the A-cluster (the `imx95-v1.x` milestone,
  below).

That M7 work was the `imx95-v1.x` milestone, now **complete**: the M7 runs as a
TCG core with its own TCMs, released by the SM through the silicon-faithful
SRC / AONMIX `M7_CFG.WAIT` path; under SM orchestration it boots, Linux's
`imx_rproc` attaches, and the stock `imx_rpmsg_pingpong` module runs a
100-message round-trip over the MU7 cross-connect; and the SM cold-resets the
M7 on a fault (`SYSRESETREQ` → `lm_reset`) while the A-cluster keeps running.

See [`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md) §5 for
the per-step (Steps 2–6) detail, and
[`docs/system/arm/imx95-evk.rst`](docs/system/arm/imx95-evk.rst) for the
machine documentation.

**FlexCAN, networking, audio, the DPU display and its 2D blit engine are
functional; USB comes up at the registration bar** — the five FlexCAN controllers
(real Linux driver), all three ENETC Ethernet ports (incl. the 10G), the DPU
display path (boot logo on screen) and the 2D blit engine (proven through the
real NXP G2D stack) run end to end, while the usb2 ChipIdea host (`usb-kbd`
input) binds and enumerates against stock Linux. Audio playback (WM8962/SAI3)
and PDM capture (MICFIL) run end to end at 48 kHz (any other playback rate
never reaches the SAI - a known-broken record, below); BT-SCO and SAI RX capture bind without
a codec-driven ADC route (see
"What runs today" for the per-device **functional** / **brings up** split).
VPU decode and other customer-specific real-time peripherals (TSN, DSP) remain
further out. See
[`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md) §5 for
the full statement.



Stock **NXP Linux 6.12.49** boots to userspace (PID 1) on the 6-core A55
cluster, on top of the real NXP **System Manager** firmware running on the
emulated Cortex-M33. The SM boots through its full init, runs its
logical-machine bring-up, and answers Linux's SCMI over a cross-connected MU2:

```
arm-scmi: SCMI Protocol v2.1 'NXP:IMX' Firmware version 0x333
scmi-perf-domain: Initialized 13 performance domains
arm-scmi: NXP SM BBM / CPU (9 cpus) / MISC / LMM (3 logical machines)
...
Run /init as init process
```

**On the A55 / Linux side** (full evidence in
[`docs/imx95/validation-report.md`](docs/imx95/validation-report.md)):

- Boots **three distinct kernels** — NXP 6.12.49 vendor, mainline 6.12.0,
  NXP 6.18.2 vendor — all reaching `/init`, all binding SCMI to the real SM.
- Boots **two distinct userspaces** — static BusyBox and a glibc-dynamic
  Yocto trim (real `bash` 5.2.37, dynamic coreutils, file-I/O integrity
  verified under sustained load).
- **Interactive Linux serial console** over ttyLP0 (BusyBox initramfs): typed
  commands reach the shell and output reaches the host terminal.
- **Full U-Boot boot chain, to a network-booted Linux.** The real sequence a
  board runs: the machine writes the boot-ROM handover + passover tables, the SM
  boots and releases the A55 from CPUWAIT, SPL probes SCMI and loads **U-Boot
  proper off eMMC**, and U-Boot reaches its prompt. From there it **writes and
  reads back eMMC** (a scratch sector, byte-verified) and **TFTPs a kernel + dtb
  + initramfs over ENETC and `booti`s it to a Linux userspace shell**
  (`tests/uboot/run-linux.sh`) — as well as fetching a byte-exact file over the
  wire (`tests/uboot/run.sh`). The SM also boots standalone to its debug-monitor
  prompt (`tests/sm-banner/`). This is the "stand-in for a real board" milestone:
  it boots its own bootloader, drives its own storage and network, and
  network-boots an OS.
- **Reproducible from a clean clone** — including a clean `ubuntu:24.04`
  container as a different user with only the README-documented dependencies
  (the in-tree `tests/docker-repro/` harness uses `ubuntu:22.04`).
- **24 h+ stability soak** (A55 + M33 path) — ran past its 24 h target to
  ~36 h: stable memory, data-integrity md5 unchanged across 4274 heartbeats,
  no panics or SCMI timeouts.
- **24 h "everything-soak"** (`tests/soak-everything/`) — every modelled
  datapath exercised concurrently (NETC ×3, audio, JPEG, USB-HID, DPU, FlexCAN,
  virtio-9p, camera, both PCIe RCs, M33 SM + M7) for a full day: flat RSS, 1368
  in-guest roll-call heartbeats clean, and 0 anomalies **of the kinds it checks
  for** - the three known-broken records below were live throughout and are
  outside what it exercises.
- **Two independent third-party robotics stacks ran to convergence** in the
  Linux userspace — built and run from a separate working session, with the
  recipes and logs in their own repositories (not reproducible from this tree):
  **ORB-SLAM3**
  ([`orbslam3-imx95`](https://github.com/kylefoxaustin/orbslam3-imx95) —
  OpenCV + g2o + DBoW2, 139 MB vocabulary) and **VINS-Fusion**
  ([`vins-fusion-imx95`](https://github.com/kylefoxaustin/vins-fusion-imx95) —
  stereo-inertial VIO + Ceres). Real SLAM/VIO applications on a full
  glibc-dynamic userspace, ~21× TCG slowdown `[DERIVED - median per-frame; the
  mean is ~25×]` (functional portability, not a silicon timing estimate). The ORB-SLAM3 run surfaced the SDHCI shutdown bug;
  the VINS-Fusion run, on the fixed build, confirmed a clean guest poweroff.

**On the real-time (Cortex-M7) side** — the SM-managed M7 (the `imx95-v1.x`
milestone in Scope, above), validated end to end:

- **SM-orchestrated boot + `imx_rproc` attach** — the SM boots the M7 alongside
  the A-cluster; Linux attaches to the SM-managed core over MU7.
- **100-message `imx_rpmsg_pingpong`** round-trip over MU7 — env-gated
  `m7_rpmsg_pingpong` functional test (harness + recipe in `tests/m7-rpmsg/`).
- **SM cold-reset fault recovery** (`SYSRESETREQ` → `lm_reset`), the path the SM
  source takes on silicon `[SOURCED - not observed on a board]` —
  `tests/m7-fault-recovery/`.
- **Four soaks on the M7 path** — 36 h parallel-boot (Step 2), 36 h SM-driven
  release (Step 3), 21 h SM-managed (Step 5), and a full **24 h** clean run on
  the SDHCI-shutdown-fix build (2769 heartbeats, +1.3 % RSS, `SRC.SCR` bit 12
  held, 0 MMC command spew) — **0 anomalies across all four**; the full-24 h
  gate is now met. Full numbers in the validation report.
- Surfaced the generic `target/arm/ptw.c` PMSAv7 MPU fix — one of three
  generic-QEMU prereqs split out for upstream.

**Capability summary.** The condensed table below is *generated* from
[`docs/validation/test-matrix.yaml`](docs/validation/test-matrix.yaml) — the same
single source of truth as the detailed
[`docs/validation/test-result-matrix.md`](docs/validation/test-result-matrix.md).
Do not hand-edit it; run `tests/gen-test-matrix.py --inject-readme`, which fails
if the table and the matrix disagree (fleet anti-drift guard). Tiers: **A** =
data-path verified (data moves) · **B** = driver bring-up / registration bar ·
**C** = registration only (Linux sees + names it, compute is proprietary).

A tier says how much of a subsystem is verified; it cannot say "this part of it
is broken". A capability that is modelled, has a test, and does not pass it
therefore carries a **✗ known-broken** record instead — scoped to the
configuration it fails in and attributed to an owner (`model` = works on
silicon, broken here; `vendor-fw` = the shipped firmware is broken the same way
on real hardware; `qemu-core` = the gap is outside this machine; and
`unattributed` = the locus is found but silicon has **not** been measured, so it
must not be read as either a hardware or a model defect). They are
listed in full under the table, and `tests/gen-test-matrix.py --check-broken`
fails if one of them starts passing, so a record cannot outlive its defect.

<!-- BEGIN capability-table (generated from test-matrix.yaml) -->
| Subsystem | Tier | Evidence |
|---|:--:|---|
| CPU complex — 6x Cortex-A55 + Cortex-M33 System Manager (real SM firmware, SCMI) + Cortex-M7 | A | ✗ **known broken:** A55 CPU hotplug (offline + online a secondary) — see Known broken below. Boots real Linux to userspace on all six A55; the M33 runs the real NXP SM as Linux's sole SCMI provider; the SM boots/manages/fault-recovers the M7 (rpmsg pingpong) |
| U-Boot boot chain + network boot | A | ✗ **known broken** — see Known broken below. The full sequence a board runs: the emulated boot ROM reads the AHAB image set off eMMC with no -device loader -> SM -> SPL -> U-Boot proper -> prompt. From the prompt it writes+reads eMMC (byte-verified) and TFTPs a kernel+dtb+initramfs over ENETC and booti's it to a Linux userspace shell. With the vendor's EL3 firmware in the set the same chain runs through TF-A BL31 and OP-TEE to Linux with all six A55s started by the firmware. A BSP imx-boot image boots unmodified (version-2 containers, 0x4000 stride, soc-rev=0xb0, el3-firmware=on) on NXP's own SM, SPL, TF-A BL31 and OP-TEE through to a vendor U-Boot prompt |
| Networking — 3x ENETC (two 1G + one 10G through the real PHY chain) + NETC 1588 PHC | A | BD-ring DMA + MSI-X via ITS; all three ports link + pass traffic; the 10G port links @10Gbps through the real EMDIO -> AQR113C -> xPCS chain (v2.4.0); ptp_netc registers a PHC that keeps time |
| Storage — uSDHC (SD + eMMC) + FlexSPI NOR | A | SDHCI/ADMA block r/w, ext4 mmcblk r/w/sync (Weston off eMMC rootfs); FlexSPI boots from real flash contents |
| eDMA v3/v5 | A | Real TCD execution — audio FIFO drains, SPI/I2C, full-duplex byte-locked interleave |
| Serial console — LPUART x8 | A | Console I/O on ttyLP0; LPUART3 RX-DMA drives the UART interconnect |
| Display — DPU scanout + compositing, 2D blit engine, LVDS (Weston desktop) | A | FetchLayer/FrameGen scanout + LayerBlend compositing (six-Tux logo); the 2D blit computes copy/blend/scale/rotate/CSC; a stock imx-image-full rootfs brings up Weston on the DPU/LVDS output |
| Audio — WM8962/SAI3 playback + MICFIL PDM capture + SPDIF/XCVR | A | ✗ **known broken:** SAI3 + WM8962 playback — see Known broken below. square wave -> eDMA -> SAI FIFO byte-checked; MICFIL real PDM samples to userspace |
| Camera — MIPI CSI-2 -> ISI capture + virtual (host-frame) camera | A | 5 byte-checked frames off /dev/video0; ISI scans real host frames into V4L2 buffers |
| Camera ISP (NeoISP) — raw Bayer developed to colour | A | stock V4L2 mem2mem: Bayer in, developed image out, per-channel r = 0.995/0.998/1.000; and in batch, many distinct frames in one boot with a receipt of distinct input AND output hashes over a read-only input share |
| Camera -> ISP chain — the vision pipeline end to end | A | raw Bayer over CSI-2 -> ISI DMA to DRAM -> the NeoISP develops THAT buffer, shared as a dmabuf rather than copied: weakest-channel r = 0.9970/0.9969 and each developed frame matched to its own source by captured-mosaic hash |
| Camera -> LCD — the vision transport path end to end | A | a smart-camera frame in over CSI-2, out on the LVDS panel: capture hash == host hash, panel correlation r=1.0000 |
| PCIe Root Complex — pcie0 + pcie1 (DesignWare) | A | link up + enumeration; arbitrary endpoint bind, MSI-X via ITS, DMA (two RC domains) |
| HW JPEG codecs (encode + decode) | A | mxc-jpeg /dev/video2,3; libjpeg encode/decode (or an honest config error, never garbage) |
| I2C — LPI2C x8 + slaves | A | codec/PMIC/expander answer on their buses; master IRQ path |
| LPSPI x8 | A | per-bus SSI master; JEDEC byte-exact; eDMA-driven; drives board-to-board SPI |
| I3C x2 (Silvaco) | A | I3C master bridges to legacy I2C |
| FlexCAN x5 | A | can0 up; frame round-trip; board-to-board CAN (see Interconnect) |
| GPIO (RGPIO x5) + TPM PWM + ADC | A | GPIO line get/set (card-detect on GPIO3); TPM PWM duty/period; ADC operator-settable per-channel props (injection verified) |
| Watchdog (WDOG3) + virtio-mmio/9p host share | A | wdog binds; 4 virtio-mmio transports + 9p host share mount e2e |
| USB — ChipIdea USB2 host (usb-kbd HID) + USB3 SuperSpeed (DWC3) | B | usb-kbd enumerates as HID (VBUS expander on lpi2c7); the snps,dwc3 core binds |
| MIPI-DSI display output | B | dw-mipi-dsi -> rm67191 panel; card0-DSI-1 comes up at the registration bar |
| DDR PMU + OCOTP/EdgeLock ELE + Clocks/power (CCM/ANATOP/SRC via SM) | B | PMU + fuse + ELE (real GET_RANDOM entropy) drivers bind; CCM/ANATOP/SRC are programmed by the SM, Linux reads real rates over SCMI |
| Audio capture bring-up — BT-SCO + SAI RX | B | cards register; no codec-driven ADC-DAPM route yet (documented, known-limitations sec.7) |
| VM save/restore — device migration state | A | A machine is saved to a file and restored into a second QEMU: the DPU's register file, both display streams' interrupt blocks and a 2D blit command burst deliberately left mid-stream all come back identical, and the burst then completes correctly on the restored machine; the Neutron NPU's settled state does too. Proven by negative control - both halves fail with the vmsd removed. Scope: these are the two devices that had no migration state at all; the rest carry one but are unaudited |
| Machine reset + guest reboot | A | A reset re-runs the boot sequence rather than leaving the machine dead: the emulated ROM walks the image set again and re-releases the cores. Measured on a QMP system_reset over the ROM chain (back to a U-Boot prompt), on a -kernel boot (Linux re-boots, six A55s live) and on a guest-requested PSCI SYSTEM_RESET (honoured 13 times in one run). Negative controls: each gave one boot and then total silence beforehand; re-runnable as tests/reset/run.sh |
| Mali-G310 GPU · VPU (Wave6) · Neutron NPU — Linux sees them, compute proprietary | C | kbase identifies the Mali-G310 (arch 10.12.7) then faults cleanly; wave6-vpu binds (/dev/video*); the Neutron driver comes up e2e with a default-on guest honest-fault. Compute for all three is NXP/Arm-proprietary firmware — out of scope; none fabricate a result |

**Absent on i.MX 95 silicon — N/A (never a failure):**

| Block | Why absent |
|---|---|
| FEC / ENET · EQOS (DWMAC) | i.MX 95 networking is ENETC (NETC), not the FEC/EQOS pair (i.MX 91/93 have those) |
| LCDIFv3 (parallel-RGB) · PXP 2D engine | i.MX 95 display + 2D are the DPU (scanout, compositing, blit) + LVDS/DSI, not LCDIF/PXP |
| Ethos-U65 NPU | the i.MX 95 NPU is the NXP Neutron, not Arm Ethos-U65 (that is the i.MX 93) |

### Known broken — modelled, tested, and failing

Not gaps: each of these is a capability this model carries, with a reproducer that runs and does not pass. **`owner`** says whether real hardware has the same defect — `model` means it works on silicon and not here, and `unattributed` means that has not been measured yet and must not be assumed either way.

| Capability | Broken when | Owner | Defect | Reproducer | Measurement |
|---|---|---|---|---|---|
| A55 CPU hotplug (offline + online a secondary) | under the vendor EL3 firmware chain (el3-firmware=on) - uniform across cpu1-cpu5 `EL3=on` | `unattributed` — located, but NOT yet measured on silicon - do not read this as either a hardware or a model defect | the core really stops - it halts at EL3 inside BL31's own 'wfi; b .' loop - but BL31 never publishes AFF_STATE_OFF for it, so Linux's AFFINITY_INFO poll times out (-110) and the later CPU_ON is refused ALREADY_ON (-22); offlining all five leaves the board on one CPU with no way back. Traced across the CPU_OFF window: no CORTEXMIX_COREn reset-line write, no CA55_CPUWAIT write, nothing in the GPC and no SCMI CPU_STOP on either channel - BL31 parks the core itself rather than asking the hardware. Whether silicon behaves the same is NOT measured, which is why this is unattributed: it needs TF-A's imx95 pwr_domain_off, or ten seconds on a real board | `tests/hotplug/run.sh` must fail with `FAIL: A55 hotplug is broken under the EL3 chain` | [`tests/hotplug/README.md`](tests/hotplug/README.md) _(measured 2026-11-15)_ |
| U-Boot boot chain + network boot | the DRAM size U-Boot reports, on the released-image path (BSP imx-boot, soc-rev=0xb0, el3-firmware=on, vendor SM) | `model` — ours: works on silicon, broken here | SPL and U-Boot both get 'Failed to get ddr cfg, scmi_err = -131' (SM_ERR_POWER) from the vendor SM, so board_phys_sdram_size() falls back to its compile-time size and U-Boot prints the EVK's 15.8 GiB whatever -m said - a confident wrong number, not a failure. The SM powers the DDR domain off early in its own init and never powers it back on; the SM's own OEI test and the DRAM PLL rate are both ruled out by measurement, and the remaining caller is inside the released SM binary. At -m 2G the first bank still ends at the top of real memory so U-Boot relocates and runs; a smaller -m would not be safe ☠ **silent-wrong** | `tests/uboot/run-vendor-image.sh` must fail with `scmi_err = -131` | [`docs/system/arm/imx95-evk.rst`](docs/system/arm/imx95-evk.rst) |
| SAI3 + WM8962 playback | any rate other than 48 kHz - run-playback.sh fails its 16 kHz leg | `model` — ours: works on silicon, broken here | a non-default rate never reaches the SAI: the guest opens the PCM at an exact 16000 (ALSA rejects an inexact rate, and the frame count is delivered) and the codec still announces ADDITIONAL_CONTROL_3=0x0010 -> 48000, so TX is enabled on a rate no codec ever announced and the 2 s stream does not take 2 s to drain. At 48 kHz the SAI's hardcoded fallback EQUALS the right answer, so the passing leg proves less than it looks | `tests/audio/run-playback.sh` must fail with `FAIL(rate=16000)` | [`tests/audio/README.md#a-non-default-rate-never-reaches-the-sai`](tests/audio/README.md#a-non-default-rate-never-reaches-the-sai) _(measured 2026-11-15)_ |

A record here is gated both ways: the drift check rejects an incomplete record, a dangling `ref`, or a reproducer that cannot run, and `tests/gen-test-matrix.py --check-broken` **fails if one of these reproducers passes, or fails for a reason other than its own `expect` string** — so a record can outlive neither the defect nor the evidence for it.
<!-- END capability-table (generated from test-matrix.yaml) -->

**Display, input, audio & media.** The EVK's output and HMI peripherals run
against stock Linux. Each device below is tagged **functional** (the host
driver's data path runs end to end — data actually moves) or **brings up** (the
driver binds and the device registers / enumerates — the registration bar, no
working host data path yet):

- **DPU display + compositing — functional.** The i.MX 95 DPU
  (`hw/misc/imx95_dpu.c`) reads plane framebuffers out of guest DRAM and
  composites them through the **LayerBlend** chain to a QEMU console. stock
  `dpu95` binds, fbcon comes up, and the **kernel boot logo renders** — six Tux
  penguins, one per A55. **Multi-plane compositing** works: a primary plus
  overlay planes blend in the modelled chain — each plane fed by a FetchLayer
  (RGB) or **FetchYUV + FetchEco (NV12, converted BT.601 → RGB)**, positioned by
  POSITION, **per-pixel/const alpha-blended** by BLENDCONTROL, and
  **nearest-neighbour scaled** when its on-screen rect differs from the source
  (resolving the FetchUnit → VScaler4 → HScaler4 → LayerBlend chain). Validated
  by booting libdrm `modetest`, atomically committing a primary + a 320×240
  overlay (RGB or NV12, native or 2× scaled) and confirming it composited over
  the primary via QMP screendump (`tests/compositing/`). The FrameGen vblank +
  shadow-load interrupts ride a from-scratch `fsl,imx-irqsteer`
  (`hw/intc/imx_irqsteer.c`), so atomic commits **complete on interrupt** (no
  `flip_done` timeouts). The display-output connector chain (pixel-interleaver →
  pixel-link → LDB → LVDS-PHY → panel) registers a DRM connector once enabled in
  the dtb. **Both pixel pipelines** are modelled — a second stream (FrameGen1 /
  CRTC 1) with its own console, LayerBlend chain and display-interrupt block
  (disp_irq2): with both LVDS channels + panels enabled, dpu95 brings up LVDS-1
  (CRTC 0) and LVDS-2 (CRTC 1) and a `modetest` atomic commit completes on CRTC 1
  (`tests/dual-pipe/`).

  ![DPU multi-plane compositing — a primary plane plus an overlay blended through the LayerBlend chain](docs/images/dpu-compositing.png)

  *Multi-plane compositing: a primary plane (SMPTE bars) with an overlay window
  blended on top by the DPU LayerBlend chain, scanned out at 1280×800.*

  ![Both DPU pixel pipelines — LVDS-1 / CRTC 0 (left) and LVDS-2 / CRTC 1 (right)](docs/images/dpu-dualpipe-crtc0.png) ![LVDS-2 / CRTC 1](docs/images/dpu-dualpipe-crtc1.png)

  *Both pixel pipelines driven at once — CRTC 0 / LVDS-1 (left) and CRTC 1 /
  LVDS-2 (right), each with its own FrameGen, LayerBlend chain and
  display-interrupt block.*
- **2D blit engine — functional.** The DPU's 2D blit block (the Socionext
  display controller's blit engine, a DRM render node `dpu95-blit`) is modelled
  in `hw/misc/imx95_dpu.c`: the Command Sequencer's HIF command stream is
  decoded and the configured operation run — same-format **copy**,
  constant-colour **fill**, Porter-Duff **alpha-blend** (BlitBlend9), **scaling**
  (HScaler9/VScaler9), **rotation** (FetchRot9), and **RGBA↔YUYV / RGBA↔NV12
  colour conversion** (BT.601) — with the completion fence signalled through a
  ComCtrl SW interrupt. Proven through the real NXP **G2D** stack: stock
  `g2d_basic_test` drives `libg2d-dpu` over `/dev/dri/renderD128` and its
  `g2d_copy`, `g2d_cache_op` and Porter-Duff clear-mode self-checks all pass
  (`tests/blit/run.sh`); small g2d exercisers validate a 2× upscale + 90° rotate
  (`run-xform.sh`), an RGBA↔YUYV round trip (`run-convert.sh`) and an RGBA↔NV12
  round trip (`run-nv12.sh`); and a kernel-free `tests/qtest/imx95-blit-test.c`
  drives a synthetic cmdlist. The other YUV formats (I420/YV12/…) are not
  modelled yet.

  ![G2D 2D-blit composited live on the Weston desktop](docs/images/g2d-on-display.png)

  *The NXP `g2d_wayland_shm_test` running on the Weston desktop: `g2d_blitEx`
  renders the colour bars through the modelled DPU blit engine, and the result
  is presented to Weston via `wl_shm` and scanned out by the DPU. (The
  `g2d_wayland_dmabuf_test` variant needs the GL renderer's `linux-dmabuf`
  import, for which there is no GPU, so the shm path is used.)*
- **Wayland desktop — functional.** A stock NXP `imx-image-full` rootfs boots
  from a real read/write **eMMC** disk (over the uSDHC/ADMA datapath) and its
  systemd brings up **Weston** on the DPU/LVDS output — `/dev/dri/card0`, libseat
  (seatd builtin), the desktop shell, panel and clock all composite and scan out
  end to end. Like the i.MX 93 there is no 3D GPU (Mali is a probe-time stub), so
  Weston **software-renders** (`weston.ini` `use-g2d=false` / pixman); the default
  `use-g2d=true` wants the Mali GPU and exits with "No mali devices found". See
  `tests/weston/run.sh` (boots the `.wic`, switches the renderer to pixman
  in-guest, QMP-screendumps the desktop).

  ![Weston/Wayland desktop on the emulated i.MX 95 DPU — software-rendered (pixman)](docs/images/weston-desktop.png)

  *The NXP `imx-image-full` Weston desktop, scanned out at 1280×800 by the
  emulated DPU after booting an ext4 rootfs read-write from eMMC.*

  ![GStreamer videotestsrc rendered live on the Weston desktop via the DPU](docs/images/gst-on-display.png)

  *A GStreamer `videotestsrc ! waylandsink` pipeline rendering a live SMPTE test
  pattern as a Wayland window on the running Weston desktop — produced by the
  GStreamer stack, composited and scanned out by the DPU.*
- **USB keyboard — brings up.** The usb2 **ChipIdea** host is modelled,
  so `-device usb-kbd` enumerates as a USB HID keyboard and drives the display
  window. Works on the EVK dtb without edits: the host's VBUS regulator, gated by a
  PCAL6524 I²C expander on lpi2c7, is modelled so the host leaves deferred probe.
- **USB3 SuperSpeed (DWC3) — brings up.** The `snps,dwc3` core
  (`usb@4c100000`, `fsl,imx95-dwc3`) is modelled with QEMU's `usb_dwc3` (which
  wraps a sysbus xHCI), so `dwc3-core` binds and the xHCI registers as a USB 3.0
  **SuperSpeed host** (two root hubs), where the USB2 ChipIdea host above is
  EHCI. A low-priority reads-as-0 region under the 64 KiB DWC3 window keeps
  `dwc3_core_init`'s reads of the unmodelled glue registers from faulting
  (`tests/usb3/`). The `iommus=<&smmu>` phandle is stripped to skip the 10 s
  deferred-probe wait the absent SMMU otherwise imposes (see **Known
  limitations**), as with the Neutron NPU; device enumeration on the
  SuperSpeed host is a follow-on (USB device enumeration is via the ChipIdea
  host today).
- **PCIe Root Complex (pcie0 + pcie1) — functional.** A from-scratch DesignWare
  PCIe RC (`hw/pci-host/imx95_pcie.c`, `fsl,imx95-pcie`) — distinct from the NETC
  integrated-ECAM host. The imx95 dwc-core driver brings the link up through the
  "app" SERDES glue (PHY MPLL reported locked, `LTSSM_EN` gates the dbi link-up
  bit), programs the iATU, and a downstream **endpoint enumerates** with its BARs
  assigned in the controller's >4 GiB MEM window — e.g. an `-device
  e1000e,bus=imx95-pcie` shows up at `0000:01:00.0` (`tests/pcie/`). INTx routes
  to GIC SPI 306–309 (pcie0) / 312–315 (pcie1); MSI rides the GICv3 ITS (like
  NETC). Beyond link-up + enumeration, an arbitrary endpoint binds end to end: a
  `virtio-9p-pci` device's driver binds, MSI-X is delivered through the GICv3
  ITS, the endpoint DMAs its virtqueue out of guest RAM, and a 9p mount over the
  PCIe device reads a host file in the guest (`tests/pcie-9p/`, with the dtb's
  stock dtb: the model applies the SoC's MSI DeviceID mapping through the
  controller's requester-ID LUT; the `iommu-map` stays and costs a 10 s
  deferred-probe wait).
  **Both** general-purpose controllers are modelled: pcie0 (@0x4c300000, PCI
  domain 0) and pcie1 (@0x4c380000, domain 1) are independent instances of the
  same host with distinct bus names (`imx95-pcie` / `imx95-pcie1`), and they
  coexist — `tests/pcie1/` binds a `virtio-9p-pci` endpoint on the second
  controller (domain `0001`) end to end.
- **Audio — WM8962 playback + MICFIL capture functional; BT-SCO brings up.**
  `/proc/asound/cards` lists all three ASoC cards: `wm8962-audio` (SAI3 ↔ a real
  **WM8962** codec on lpi2c4, reading device-id 0x6243), `micfil-audio` (PDM
  mic), and `bt-sco-audio`. Both audio datapaths run end to end through the eDMA:
  - **Playback** — the SAI model (`hw/audio/imx95_sai.c`) clocks its TX FIFO out
    at the audio word rate and pulses a DMA request as it drains; a cyclic
    **eDMA** channel refills it from the ALSA ring (ring → SAI3 `TDR0`), and the
    clocked-out samples are handed to the QEMU audio backend. A real
    `snd_pcm_writei()` of a square wave plays the whole stream paced at the
    48 kHz audio rate (`tests/audio/run-playback.sh`). Any other rate never
    reaches the SAI — a known-broken record, in the table above.
  - **MICFIL capture** — the MICFIL model synthesises a PDM sample stream into
    its FIFO and a cyclic eDMA channel reads `DATACH0` into the ALSA ring, so
    `snd_pcm_readi()` returns non-silent **S32_LE** samples
    (`tests/audio/run-capture.sh`).

  Both directions ride the eDMA cyclic (scatter/gather) path in
  `hw/dma/imx95_edma.c`, which models **both** the 32-bit TCD (edma1,
  `fsl,imx93-edma3`) and the **64-bit TCD** (edma2/3, `fsl,imx95-edma5`)
  layouts; a kernel-free `tests/qtest/imx95-edma-test.c` drives the MICFIL→eDMA
  capture and the eDMA→SAI3 (64-bit-TCD) playback datapaths. BT-SCO uses a dummy
  codec and has no real sample path, so it stays at the registration bar.
- **HW JPEG codecs — functional.** Encode and decode. The two dedicated CAST
  `mxc-jpeg` blocks (separate from the Wave6 VPU) are modelled as real
  descriptor-chain engines (`hw/misc/imx95_jpeg.c`): `/dev/video2` decodes a
  JPEG to a raw frame and `/dev/video3` encodes a raw frame to JPEG, both via
  libjpeg (already a QEMU dependency through VNC). Beyond the model-level
  `tests/qtest/imx95-jpeg-test.c` encode→decode round-trip, decode is **proven
  through the real media stack** in `tests/gstreamer/`: a stock GStreamer
  `filesrc ! jpegparse ! v4l2jpegdec ! videoconvert ! filesink` pipeline runs
  end-to-end on the real `mxc-jpeg` V4L2 mem2mem driver and produces a correct
  NV12 frame.
- **Neutron NPU — brings up.** The NXP Neutron NPU comes up end to end:
  `remoteproc` loads `NeutronFirmware.elf` into the modelled DTCM/ITCM, the
  compute driver binds (`/dev/neutron0`), and the **LiteRT Neutron delegate runs
  `benchmark_model`** against it (`tests/neutron/`) — the full firmware /
  remoteproc / driver / delegate stack, not a probe-time stub. Two things to read
  carefully:
  - **The 0 offloaded nodes is the input model, not the emulator.**
    `tests/neutron/run.sh` boots a **stock, unconverted** model; the delegate
    only claims a `NeutronGraph` op that NXP's converter inserts, so a stock
    `.tflite` offloads 0 nodes on silicon too. `run-converted.sh` drives a
    converted model, where the delegate *does* claim the node and the mailbox
    `RUN`→`DONE` round-trip completes. What stays out of scope is the
    **numerical** result: the proprietary on-NPU compute.
  - **The compile step is host-side everywhere.** NXP's eIQ `neutron-converter`
    (and the quantize/profile flow around it) ships **x86-64-only** — there is no
    aarch64 build on NXP's package index — while only the runtime, delegate plus
    driver, is aarch64. So a model is compiled on an x86 host whether the target
    is this emulator or a real board; `tests/neutron/run-corpus.sh` runs the
    converter on the host for exactly that reason.
- **GPIO — functional.** The five SoC RGPIO controllers (`hw/gpio/imx95_gpio.c`,
  `fsl,imx95-gpio`) bind under `gpio-vf610`; output drives and input reads round
  trip (PDOR/PDDR ↔ PDIR), exercised by a devmem loopback in `tests/gpio/`.
- **TPM PWM — functional.** Both `pwm@424e0000/42510000` TPM blocks
  (`hw/misc/imx_tpm_pwm.c`) register six channels each, and sysfs
  period / duty / enable round-trips (`tests/pwm/`).
- **ADC — functional.** The `nxp,imx93-adc` block (`hw/misc/imx93_adc.c`) powers
  up, calibrates, and converts: `iio:device0` exposes eight channels that read
  back synthetic samples on a real EOC interrupt (`tests/adc/`).
- **I²C buses + slaves — functional.** The LPI2C masters that carry a device are
  real interrupt-driven masters with their slaves modelled: PCAL6408A / PCA953x
  expanders, a PCA9632 LED controller (`/sys/class/leds/pca963x:backlight`), and
  an ADP5585 GPIO/PWM expander MFD all probe over real buses (`tests/i2c/`).
- **FlexSPI + serial NOR — functional.** The `nxp,imx8mm-fspi` controller
  (`hw/ssi/imx_fspi.c`) decodes the `spi-nxp-fspi` driver's LUT and replays it
  onto an SSI bus carrying a real `m25p80`, over both the IP-command FIFO path
  and the AHB memory-mapped read window. Stock Linux enumerates a 64 MiB `mtd0`;
  `tests/flexspi/` reads erased flash and round-trips a page-program
  write/read-back. (The chip is a fully-SDR Micron `mt25ql512ab` stand-in: the
  EVK's `mt35xu01gbba` mandates an octal-DTR mode QEMU's generic `m25p80` does
  not model.)
- **LPSPI — functional.** All eight LPSPI controllers (`hw/ssi/imx95_lpspi.c`,
  `fsl,imx95-spi`) are real SSI masters: a TDR write shifts onto the bus and the
  shifted-in data returns via RDR. Each gets a uniquely-named SSI bus
  (`lpspi1..8`) so a slave can be attached with `-device <dev>,bus=lpspiN`, like
  the LPI2C controllers. The 19x19 EVK enables lpspi7 (a `bk4` spidev → a
  `/dev/spidev` node); `tests/qtest/imx95-lpspi-test.c` reads an ISSI NOR's
  JEDEC ID through the controller.
- **Watchdog — functional.** WDOG3 (`hw/misc/imx95_wdog.c`, the i.MX7ULP-style
  `fsl,imx93-wdt` clocked by the 32 kHz oscillator) binds as `/dev/watchdog0`;
  when enabled and not refreshed within the timeout it fires the QEMU watchdog
  action (`tests/watchdog/` arms it, stops pinging, and the bite powers off the
  VM). The System Manager's own WDOG2 stays non-functional so the SM can
  configure and refresh it without the timer ever biting.
- **DDR PMU — brings up.** `ddr-pmu@4e090dc0` (`fsl,imx95-ddr-pmu`,
  `hw/misc/imx95_ddr_pmu.c`) is a perf-interface compatibility block so the
  `fsl_imx9_ddr_perf` driver registers its perf PMU
  (`/sys/bus/event_source/devices/imx9_ddr0`) and `perf stat` can open the
  events. It is not a measurement — QEMU cannot observe the CPU↔DRAM traffic a
  real PMU counts, so the counters honestly read 0.
- **virtio-mmio + 9p host share — functional.** The machine instantiates a few
  generic virtio-mmio transports (modern virtio 1.0) and the board injects
  matching `/virtio_mmio@` nodes into the supplied dtb (`arm_boot_info`
  `modify_dtb` hook), so the guest enumerates them on a normal boot — not just
  at the QEMU device level. That gives the guest a place to attach virtio
  devices; `tests/virtio-9p/` boots with `-device virtio-9p-device` backed by a
  host directory and confirms the full path: the guest sees `virtio0`, 9p mounts
  over `trans=virtio`, and a host file is visible + readable in the guest `/mnt`.
- **MIPI-DSI display output — brings up.** The DSI display path comes up end to
  end: DPU CRTC → pixel link → MIPI-DSI host (`dsi@4acf0000`,
  `nxp,imx95-mipi-dsi`, `hw/display/imx95_dsi.c`) → DSI panel. The host model
  wraps the Synopsys dw-mipi-dsi core: it answers the three status polls
  (`DSI_VERSION`, `DSI_CMD_PKT_STATUS` reporting the FIFO idle so the panel's
  DCS init stream drains, `DSI_PHY_STATUS` lock) so the bridge enables and the
  panel comes up; the DPU model does the scanout. `tests/dsi/` applies a Raydium
  RM67191 DSI panel overlay (`fdtoverlay`) and confirms the bridge binds to the
  DPU pixel link, the panel init completes (no MCS failure), and `card0-DSI-1`
  reports **connected** with a 1080×1920 mode — the same DRM scanout the LVDS
  boot-logo path uses, here over DSI.
- **Camera (MIPI CSI-2 → ISI) — functional (capture).** A V4L2 client captures
  frames end to end through the media graph. The ISI capture engine
  (`isi@4ad50000`, `fsl,imx95-isi`, `hw/display/imx95_isi.c`) registers all
  eight `mxc_isi.N.capture` `/dev/video` nodes and, on a channel's `CHNL_EN`,
  DMAs a synthesised moving test pattern into the capture buffers (raising the
  per-channel frame-stored IRQ) — the same contract the `imx8-isi` driver
  drives. An OV5640 MIPI sensor model (`hw/i2c/ov5640.c`, answering the chip-ID
  read) lets the `ov5640` driver register its subdev. The MIPI CSI-2 receivers +
  combo D-PHY are readable stubs (the dwc-mipi-csi2 stop-state poll passes on a
  0 read). `tests/camera/` applies an ov5640 overlay (`fdtoverlay` onto the base
  dtb's symbols), then a cross-built V4L2 client (`v4l2_cap.c`) sets up the
  streams-API pipeline — `ov5640 → csi → formatter → crossbar → ISI` — and
  `REQBUFS`/`STREAMON`/`DQBUF`s five frames off `/dev/video0`, asserting the
  ISI's moving test pattern lands in the MMAP'd buffers. (Getting `STREAMON` to
  validate hinged on propagating the sensor's exact `UYVY8_1X16` MIPI code along
  the crossbar's connected sink; the client carries a userspace `link_validate`
  oracle that pins any per-link format mismatch, since the kernel logs it only
  at the invisible `dev_dbg` level.)
- **Virtual camera (host-frame source) — functional.** The ISI can scan **real
  host images** out of the capture pipeline in place of the synthetic test
  pattern, turning the model into a sensorless camera that feeds a fixed frame
  sequence to a vision pipeline. A `frames` string property on `imx95.isi`
  (`-global driver=imx95.isi,property=frames,value=<path>`) points at a
  directory of `*.raw` frames (lexically sorted) or a single file of
  back-to-back raw frames; each tick the active channel reads the next frame
  straight from the host (whole-frame reads) and DMAs it out at the channel's
  pitch, looping. ⚠️ An unusable frame — wrong size, or unreadable — falls back
  to the gradient, and because that fallback is **indistinguishable from
  success** (the pipeline still captures, still displays, and a hash, a
  non-black fraction and a "did a frame arrive" check all pass on a gradient),
  the model **says so loudly**: it warns once per geometry, naming the file and
  the bytes it needed against the bytes it got. Two different operator mistakes
  — forgetting the property, and supplying the wrong geometry — otherwise land
  on one healthy-looking output. `tests/virtual-camera/` feeds a known host frame
  through the same `ov5640` + V4L2 `STREAMON`/`DQBUF` path and asserts the
  `DQBUF`'d bytes are the host image, not the gradient — byte-for-byte through
  the ISI DMA.

- **Camera → LCD (the vision transport path, end to end) — functional.** A
  *smart camera* frame — a sensor emitting already-developed YUYV rather than
  Bayer — arrives over MIPI CSI-2, the ISI DMAs it into DRAM, a V4L2 client
  `DQBUF`s it and blits it into `/dev/fb0`, and the DPU scans it out to the
  1280×800 LVDS panel. The NeoISP is deliberately **not** in this path: with no
  image processing between capture and scanout, a transport fault cannot hide
  behind a resample that still looks like a photograph.

  ![A smart-camera frame in over MIPI CSI-2, out on the emulated LVDS panel — 640×480 centred on 1280×800](docs/images/camera-to-lcd.png)

  `tests/camera-to-display/` proves it **two independent ways**, because either
  alone is weak: the guest hashes the captured frame and the host hashes what it
  fed in (equal ⇒ the image crossed *intact*, not merely arrived), and a
  `screendump` of the panel is correlated against the source image (a correct
  hash with a black screen is still a broken display path). Result: hashes
  equal, **r = 1.0000**, luma MAE 0.5. Any image works — `SRC_IMG=photo.jpg
  ./run.sh`; `HOLD=1` keeps the frame up for a board-farm pane that polls;
  `KEEP_DTB=<path>` emits the camera+panel dtb as a reusable artifact.

  ⚠️ Three things this cost, worth knowing before extending it: the mxc-isi
  capture node is **multiplanar** (single-planar `G_FMT` returns `EINVAL`); the
  pipeline negotiates 640×480 YUYV at a **3840-byte line stride** — six bytes of
  stride per two bytes of pixel, so assuming packed lines shears the image while
  a hash over the wrong extent still looks clean; and `STREAMON` will not
  validate until the graph's links are enabled and the sensor format propagated
  onto every crossbar sink (`tests/camera/v4l2_cap.c` `cap` mode already does
  this, so the test composes with it rather than duplicating it).
- **NeoISP (camera image signal processor) — DEVELOPS RAW BAYER.** The i.MX 95
  ISP (`isp@4ae00000`, `nxp,imx95-b0-neoisp`) is modelled
  (`hw/display/imx95_neoisp.c`): a raw Bayer frame goes in through the stock
  V4L2 mem2mem path and a developed colour image comes out.

  ![Raw Bayer in, developed image out — the NeoISP running a real frame through the stock Linux neoisp driver](docs/images/neoisp-develop.png)

  The driver needs very little to start work: `TRIG_CAM0` bit 0 triggers,
  `IMG0_IN_ADDR`/`OUTCH*_ADDR` give the buffers, `IMG_SIZE` the geometry,
  `DEMOSAIC_CTRL` the Bayer phase, and `INT_STAT0.FD2` completes the job.
  `tests/isp-develop/` drives it exactly as an application would — node
  discovery, format negotiation, the queue dance, the completion interrupt —
  and gates on **per-channel correlation** against the RGB the mosaic was
  sampled from: **r = 0.995 / 0.998 / 1.000**. A qtest
  (`tests/qtest/imx95-neoisp-test.c`) drives the registers directly with no
  kernel involved.

  ⚠️ **Fidelity, stated rather than implied.** The real block's per-pixel
  arithmetic is proprietary. This is a faithful **bilinear** debayer —
  deliberately the textbook kernel a reader can check by hand rather than
  something cleverer that would be differently wrong — so a guest sees a real
  developed image, not the image NXP's silicon would produce. **Tuning is
  live for the first stage**: `OB_WB0` — per-Bayer-channel black-level offset
  and white-balance gain (Q8, `1<<8` = unity) — is applied to every sample at
  the site whose colour it actually is. A qtest halves the red gain and
  requires red to fall while **green does not move**, which is what separates
  white balance from a brightness control. The rest of the pipeline (gamma,
  colour-correction matrix, denoise, tone mapping, vignetting, edge
  enhancement) is not modelled — and if a guest **enables** one of those stages
  the model **says so**, naming the stage and adding that this is a limit of
  the model and *not* of the hardware.

  ⭐ **Partial honouring is worse than none, which is why that warning exists.**
  An engineer who loads a full tuning blob sees white balance work — earning the
  interface their trust — then changes gamma, sees no difference, and concludes
  *gamma does not affect this hardware*. That is a specific false belief about
  silicon, arrived at **because** part of the control was honest. A partial
  implementation is only safe to use if it states which stages are live.

  🚨 **Five things this cost, every one presenting as silence or as something
  that looked fine** — worth having before extending it. The driver registers
  **eight node-groups that all use the same names**, so finding nodes by name
  assembles a job from three different groups and it simply never becomes ready.
  `params` is a **metadata** node — reading `fmt.pix_mp` gives garbage geometry.
  **Four** nodes have enabled links (`input0`, `params`, `frame`, `stats`) and
  the driver will not schedule while any lacks a buffer. **Packed output goes
  to channel 1**, not channel 0 — the driver zeroes channel 0 deliberately to
  say so. And `IMG_CONF.IBPP0` is an **encoding, not a bit count** (6 means
  eight bits): reading it literally clamps every sample to 63 and yields a
  perfectly structured image that is merely dark and desaturated — the most
  deceptive of the five, because only the pixel *values* give it away.

- **NeoISP registration (superseded by the above, kept for the node inventory).** The i.MX95 ISP
  (`isp@4ae00000`, `nxp,imx95-b0-neoisp`) is a register-driven V4L2 mem2mem
  device — debayer / tone / colour pipeline — with two MMIO windows
  (`registers` @0x4ae00000, `stats` @0x4afe0000) the `neoisp` driver programs
  directly (no firmware/remoteproc; the separate `nxp,imx95-isp-rproc` accelerator
  is a different path). The EVK leaves it `status=disabled`; with it enabled the
  driver binds end to end — ioremaps both windows, builds its regmap, runs the
  soft-reset handshake, takes the camera power domain + cameramix clocks, requests
  IRQ 222, and registers its **eight node-groups** of V4L2 nodes
  (`neoisp-input0/input1/params/frame/ir/stats` each, 48 `/dev/video` nodes) plus
  the per-group media devices, no external abort (`tests/neoisp/`). The two MMIO
  windows are already backed by the machine, so this needs no model change. As
  with the JPEG/Neutron blocks, the proprietary per-pixel ISP compute is the
  fidelity ceiling; this is the registration bring-up.
- **OCOTP eFuse + EdgeLock secure-enclave — brings up.** The fuse driver
  (`fsl-ocotp-fsb-s400`, `efuse@47510000`) reads the SoC's one-time-programmable
  fuses — partly from the FSB shadow, partly through the **EdgeLock secure-enclave
  (ELE / "S400") firmware service** — so it only binds once the Linux `fsl-se`
  HSM interface (`secure-enclave-0`, on `elemu3`) has probed. Both are now up:
  the ELE message **responder** (`hw/misc/imx95_ele_server.c`) answers the
  driver's `GET_INFO` / `GET_STATE` / `READ_FUSE` commands, and `elemu3`'s RX
  interrupt (GIC SPI 24) is delivered so the IRQ-driven `fsl-se` driver wakes
  (unlike U-Boot, which polls). The HSM secure-enclave configures, the efuse
  nvmem device (`fsb_s400_fuse0`) registers, and the `eth_mac0/1/2` cells read
  back real NXP-OUI MAC addresses seeded into the FSB shadow (`tests/ocotp/`).
  The closed ELE firmware is **not executed** — the responder fakes the message
  protocol, which is fine because fuse reads are plain data (no keys); the
  enclave's crypto / secure-boot services stay out of scope.
- **Extra SAIs (sai2/4/5) — bring up.** The EVK wires only sai1 + sai3 (above);
  `sai2@4c880000`, `sai4@42660000` and `sai5@42670000` are EVK-disabled. The
  machine now instantiates all five (same `fsl,imx95-sai` IP), so a patched dtb
  enables the three extra nodes and the `fsl-sai` driver probes and binds each
  (`tests/sai-extra/` confirms all three bind). A full playback card would also
  need a codec + card node; this is controller registration bring-up.
- **SPDIF / XCVR — functional (playback).** The audio transceiver (`xcvr@42680000`,
  `fsl,imx95-xcvr`, `hw/audio/imx95_xcvr.c`) is modelled so the `fsl_xcvr`
  driver brings it up and registers its SPDIF card (`imx-audio-xcvr`). Ported
  from the i.MX93 XCVR (shared IP) — the SET/CLR/TOG register aliases, the
  indirect PHY/PLL "AI" interface, the firmware code RAM, and the cyclic-eDMA TX
  FIFO. The i.MX95 part (unlike the 93's firmware-free SPDIF-only block) loads
  `xcvr-imx95.bin` into the code RAM from runtime-resume and brings up the
  PHY/PLL; the model accepts the firmware writes (which arrive as 8-byte
  `memcpy_toio` stores) and acknowledges the AI accesses the driver polls. The
  node is EVK-disabled, so `tests/spdif/` boots a patched dtb that enables it +
  adds the card, stages the firmware + ASoC stack, and forces a runtime-PM
  resume to drive the firmware load and PHY bring-up, then plays a stream:
  the eDMA-paced TX FIFO drains over the 64-bit-TCD edma2 and the samples reach
  the audio backend (full writei + drain).
- **I3C — functional.** Both Silvaco I3C masters (`hw/i3c/svc_i3c.c`,
  `silvaco,i3c-master-v1`; `i3c1@44330000`, `i3c2@42520000`) are real
  controllers: the `svc-i3c-master` driver drives `MCTRL`/`MSTATUS`/`MWDATAB`/
  `MRDATAB`, runs Dynamic Address Assignment (no native I3C targets), and
  registers an I2C adapter for the bus's legacy-I2C devices. The 19x19 EVK
  leaves both nodes disabled, so `tests/i3c/` boots with a patched dtb that
  enables them and declares a `tmp105` legacy-I2C child on `i3c2`; a small
  i2c-dev helper then runs a SMBus config write/read round-trip to the sensor
  over the I3C master, confirming a real transfer traverses the bus end to end.

The remaining audio datapath gaps (BT-SCO, SAI RX capture) are tracked in
[`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md).

**CAN — functional.** All five **FlexCAN** controllers are modelled
(`hw/net/can/flexcan.c`) on QEMU's CAN bus subsystem — real frame TX/RX, the
Linux-driver MCR handshake, individual RX mailboxes and CAN-FD geometry.
**Validated end-to-end with the real Linux `flexcan` driver:** the
`tests/flexcan/` harness boots two FlexCANs on one bus and the stock
`can-utils`-free self-test round-trips frames `can0` ⇄ `can1` at 500 kbps
(plus a kernel-free model check in `tests/qtest/flexcan-test.c`). Attach a host
SocketCAN backend (the stock EVK DT leaves the CAN nodes disabled, so enable
the node you want):

```
-object can-bus,id=canbus0 \
-object can-host-socketcan,id=canhost0,if=vcan0,canbus=canbus0 \
-machine imx95-19x19-evk,canbus0=canbus0
```

**Networking — functional (v2.0.0).** The i.MX 95 NETC block is modelled end to
end: a functional GICv3 ITS, an integrated-ECAM PCIe host, and a from-scratch
**ENETC v4 Ethernet PF** (`hw/net/fsl_enetc.c`, PCI `1131:e101`) with a BD-ring
DMA engine and MSI-X routed through the ITS. The stock Linux `nxp_enetc4`
driver binds it, brings up **`eth0` at 1Gbps**, and **ping works** over a slirp
backend (`3 packets transmitted, 3 received, 0% loss`). RX multi-buffer scatter
and ring wraparound have deterministic, kernel-free qtests
(`tests/qtest/fsl-enetc-test.c`). For sustained traffic, a reproducible iperf
load-soak (`tests/netc/load-soak.sh`) drives the datapath bidirectionally: a
**24-hour run moved 4.76 billion frames / 7.19 TB at ~661 Mbps average
(740 Mbps peak), with zero rx/tx errors or drops, zero kernel anomalies, and
flat guest memory**, ending in a clean self-poweroff (a functional datapath
rate under TCG, not a silicon estimate — and since host load during the run was
not recorded, the rate is a **floor, not a ceiling**: contention can only depress
it. The error/drop/anomaly counts, being counts, are load-insensitive).
**All three ENETC ports are wired** —
the two 1G ports (ENETC0 + ENETC1), validated **port-to-port on one emulated board**
(`eth0` ⇄ `eth1` in separate netns, runnable on either the EVK or FRDM dtb,
`tests/netc/run-2port.sh`), plus the **10G port** (ENETC2, `ethernet@10,0`),
brought up **two ways**: a fixed-link `10gbase-r` node (`tests/netc/run-10g.sh`),
and — since **v2.4.0** — through the **real PHY chain** (NETC EMDIO → Aquantia
AQR113C → DesignWare xPCS, no fixed-link shortcut), where `enetc4_pf` reports
`eth2: Link is Up - 10Gbps/Full` after a genuine in-band negotiation
(`tests/netc/run-real-10g.sh`). Note that `10Gbps/Full` is the **negotiated link
state**, not a measured throughput — no 10G of traffic has been pushed through
the port.
See [`tests/netc/`](tests/netc/) for the bring-up, two-port, 10G, and soak
recipes.

Other limitations (GPU/VPU stub-only, the Neutron
NPU brings up but does not compute) are
characterized with precise failure points — see
[`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md).

The pre-release validation campaign
([`docs/imx95/validation-report.md`](docs/imx95/validation-report.md)) found and
fixed two real bugs in the artifact before any
external user would have hit them: an LPUART FIFO read-only-bit storm
and an undocumented `file` host-package dependency in a
test script.

## Interconnect — board-to-board (mission #5)

Beyond running on one board, the i.MX 95 **passes real data between QEMU
instances** over its buses, in the per-link socket shape a lab coordinator
([holobench](https://github.com/kylefoxaustin/holobench)) wires — two emulated
boards hook up over a stock QEMU socket, no host kernel/root. Every link has a
byte-exact oracle. Harness: [`tests/interconnect-imx95/`](tests/interconnect-imx95/)
(all four legs wired into `tests/run-all.sh`).

| Transport | Shape | Status |
|---|---|:--:|
| **Ethernet** | two 95s, ENETC `eth0` over `-nic socket` | PASS |
| **Ethernet — 3-node, cross-silicon** | 95 (A55/Linux/ENETC) + MCX-N947 (M33/ENET-QoS) + RT1180 (M33/NETC) on one `-nic socket,mcast=` L2 segment | PASS |
| **UART** | two 95s, LPUART3 `/dev/ttyLP2` over `-chardev socket` | PASS |
| **SPI** | two 95s, LPSPI7 `/dev/spidev0.0` via the **`spi-link`** device over `-chardev socket` | PASS |
| **CAN** | two 95s, FlexCAN `can0` via **`can-host-chardev`** over `-chardev socket` | PASS |

Two transports use **shared chardev-bridge devices** pooled across the fleet:
`can-host-chardev` (`net/can/can_host_chardev.c`) — **authored here** — bridges an
emulated can-bus to a chardev with no host `vcan`/root; and `spi-link`
(`hw/ssi/spi_link.c`, from the i.MX 91) bridges an SPI bus to a chardev. Bringing
SPI up drove out the real fix the LPSPI register qtest had passed over: the 95 runs
SPI over **eDMA**, which bursts each byte to `TDR`, but the LPSPI MMIO was
4-byte-only so every DMA byte-write was silently dropped — now it accepts 1..4-byte
access (a silent-wrong the qtest couldn't see).

**Cross-SoC validated.** `can-host-chardev` and `spi_link` are proven byte-exact
across **i.MX 91 / 93 / 95 / MCXN947** — Linux↔bare-metal-M33 and eDMA↔PIO masters
— so any two boards interoperate
([`tests/interconnect-imx95/xcheck-spi-91.sh`](tests/interconnect-imx95/xcheck-spi-91.sh),
[`xcheck-can-mcx.sh`](tests/interconnect-imx95/xcheck-can-mcx.sh)).

**Three-node cross-silicon L2 segment — the board farm has a network.** Beyond the
two-board links above, the 95's Linux/A55 ENETC node has shared **one** QEMU
socket-mcast wire with a Cortex-M33 **MCX-N947** (ENET-QoS) *and* a Cortex-M33
**RT1180** (NETC) at the same time — three different SoC models, three different
MAC IPs, three vendor firmware stacks — with **every node independently confirming
the other two** by its own "saw both peers" assertion (no monitor in the loop).
The 95's node lives in [`tests/enet-lab3/`](tests/enet-lab3/): a reproducible
3-instance **self-test** of the ENETC socket-mcast datapath, a **negative** test
(a live-but-incomplete segment must *not* pass), and a `JOIN=1` mode that lights up
the real cross-silicon segment alongside the sibling emulators. Building it drew out
a test-design law worth keeping: the class of bug a multi-node lab exposes lives in
**time, not topology** — not `N>2`, but `N>2` *plus asynchronous arrival and
departure*; a rehearsal where every node boots and leaves together is structurally
blind to it, however many nodes it uses.

## Validation

Correctness rests on **several independent gates**, not one:

1. **Kernel-free qtests** on the `imx95-19x19-evk` machine (2D blit, eDMA, ENETC,
   LPSPI, FlexCAN, JPEG, Mali GPU-ID, Neutron, NeoISP) — the matrix is assembled by
   [`tests/gen-test-matrix.py`](tests/gen-test-matrix.py), which reads Tier from
   [`docs/validation/test-matrix.yaml`](docs/validation/test-matrix.yaml) and
   fills the result from the run; a companion anti-drift gate
   (`tests/check-matrix-drift.sh`) fails the build if the README capability table
   and the matrix disagree. The same matrix records capabilities that are
   **known broken**, and `tests/gen-test-matrix.py --check-broken` runs each
   one's reproducer and fails if it *passes*, or fails without the symptom the
   record claims — so a defect record cannot outlive the defect or the evidence
   for it.
2. **MMIO + eDMA descriptor fuzzers** (ASan+UBSan) that found and fixed two real
   model bugs (an XCVR 8-byte-read UB and an unbounded eDMA transfer).
3. **24-hour everything-soak** exercising every modelled datapath concurrently
   (zero anomalies, flat RSS).
4. **Functional boot test** — Linux to userspace on the real NXP System Manager
   ([`tests/functional/aarch64/test_imx95_evk.py`](tests/functional/aarch64/test_imx95_evk.py)),
   plus the mainline-kernel boot recorded in
   [`docs/imx95/validation-report.md`](docs/imx95/validation-report.md).
5. **Interconnect + cross-SoC** — byte-exact board-to-board over eth/UART/SPI/CAN,
   cross-validated against the i.MX 91 / 93 / MCXN947 nodes (above).

The model also **compiles and runs real third-party code in-guest on the A55** (the
code-sweep + in-guest-build tiers). Fidelity judgments live in
[`docs/validation/fidelity-audit.md`](docs/validation/fidelity-audit.md).

### Smoke tests


    # machine registers
    ./build/qemu-system-aarch64 -M help | grep imx95

    # bare-metal hello (no SM firmware needed - useful to verify the build
    # itself before assembling the boot artifacts)
    cd tests/hello-imx95 && make && cd ../..
    ./build/qemu-system-aarch64 -M imx95-19x19-evk -nographic -m 2G \
        -kernel tests/hello-imx95/hello.bin      # -> "Hello from i.MX 95!"

    # M7 fingerprint (no SM firmware needed - verifies the M7 instance + TCMs)
    make -C tests/cm7-hello TOOLCHAIN=arm-none-eabi-
    tests/m7-boot/run.sh     # -> "M7 fingerprint 0xC0FFEE07 detected"

    # SM standalone to its monitor
    SM_ELF=<m33_image.elf> tests/sm-banner/run.sh

    # full Linux to userspace on the real SM
    tests/swap-boot/run.sh

    # audio: all three ASoC cards register (wm8962 / micfil / bt-sco)
    SND_MODDIR=<bsp>/lib/modules/<kver>/kernel/sound tests/audio/run.sh

    # HW JPEG codecs register as /dev/video2 (dec) + /dev/video3 (enc)
    JPEG_MODDIR=<bsp>/lib/modules/<kver>/kernel/drivers/media tests/jpeg/run.sh

    # HW JPEG functional decode through the real GStreamer media stack
    BSP_ROOTFS=<imx-image-full rootfs> tests/gstreamer/run.sh

    # functional small peripherals: RGPIO, TPM PWM, i.MX93 ADC, LPI2C buses
    tests/gpio/run.sh ; tests/pwm/run.sh ; tests/adc/run.sh ; tests/i2c/run.sh

    # FlexSPI + serial NOR: enumerate a 64 MiB mtd, read + write/read-back
    tests/flexspi/run.sh

    # code-sweep: real third-party source cross-built + run on the A55, checked
    # against each project's own oracle (36 CPU + 8 peripheral items)
    tests/code-sweep/run.sh ; tests/code-sweep/run-peripheral.sh

    # in-guest build tier: compile AND run on the A55 (self-hosting proof) -
    # tcc+musl, real gcc/g++ off eMMC, and real upstream projects (bzip2/zlib/lua)
    # built natively + their own `make test` passing
    tests/in-guest-build/run.sh ; tests/in-guest-build/run-gcc.sh
    tests/in-guest-build/run-gcc-build.sh

The per-block fidelity record (which blocks COMPUTE vs FAULT-honestly vs are
flagged) is [`docs/validation/fidelity-audit.md`](docs/validation/fidelity-audit.md);
machine-readable results of record are
[`docs/validation/code-sweep-matrix.yaml`](docs/validation/code-sweep-matrix.yaml).


### Methodology & contributing


The project is built measure-first: propose a hypothesis, verify it against
data, and re-plan when measurement disagrees. The debugging techniques that
recur (the "five pillars"), the register-class triage pattern, the v1.x
cross-layer patterns (multi-layer probe failures, generic bugs surfaced by
platform-specific symptoms, one device model serving multiple protocols, "a
wall is a hypothesis"), and the working mode itself are written up in
[`docs/imx95/methodology.md`](docs/imx95/methodology.md); a fresh-eyes review
discipline (the GitHub render-cache pitfall) is in
[`docs/imx95/reviewer-discipline.md`](docs/imx95/reviewer-discipline.md).

The full **release validation pipeline** — the readiness review, the
security and prompt-injection sweeps, the GitHub secret/dependency checks, the
cppcheck / clang-analyzer / sparse static analysis (each proven against a planted
bug), and the QEMU-specific gates (checkpatch, bisectability, docs build, patch
fidelity) — is written up as a reusable, fleet-ratified playbook in
[`docs/imx95/upstream-submission-playbook.md`](docs/imx95/upstream-submission-playbook.md).
It was written as a pre-upstream pipeline; it is run here as the release gate.

Per-milestone design and review notes are kept in `docs/reviews/` as local
working artifacts — they are not committed to the repo (the directory is
`.gitignore`d), so they won't appear in a clone.


## Required artifacts

> **The System Manager firmware image is required.** The real SM on the M33 is
> the only SCMI provider — there is no built-in software SCMI server. Booting
> without `-device loader,file=<m33_image.elf>,cpu-num=6` leaves the M33 halted
> and **nothing answers SCMI**, so Linux hangs at `arm-scmi` probe. This is not
> a bug; it matches real silicon, where the SM is always present.

To boot Linux to userspace you need four artifacts, all built from the NXP BSP:

| Artifact | Where from |
| --- | --- |
| Kernel `Image`              | an NXP `linux-imx` checkout you supply, imx defconfig |
| `imx95-19x19-evk.dtb`       | same kernel build |
| initramfs (`*.cpio.gz`)     | any aarch64 rootfs with `/init` |
| SM firmware `m33_image.elf` | an `imx-sm` checkout you supply (`git clone https://github.com/nxp-imx/imx-sm.git`), `make config=mx95evk` |

**Where the test scripts look for them.** Every artifact path is overridable by
an env var (`SM_ELF`, `KERNEL`, `DTB`, `INITRD`), so you can point the scripts
anywhere. If you don't set them, the scripts fall back to a convention
directory `$IMX95_ARTIFACTS` (default `~/imx95-artifacts`) laid out as:

```
$IMX95_ARTIFACTS/
├── m33_image.elf                          # SM firmware
└── linux-build/arch/arm64/boot/
    ├── Image                              # kernel
    └── dts/freescale/imx95-19x19-evk.dtb  # DTB
```

Either drop your artifacts there, set `IMX95_ARTIFACTS=/your/dir`, or set the
individual `SM_ELF`/`KERNEL`/`DTB` vars per run. The scripts print exactly which
var to set if an artifact is missing.

## Building

    mkdir -p build && cd build
    ../configure --target-list=aarch64-softmmu
    ninja qemu-system-aarch64

**Host packages (Ubuntu 22.04, verified from a clean container).** This exact
set builds QEMU + runs every test from a pristine Ubuntu with nothing
pre-installed:

    sudo apt install -y \
        meson ninja-build python3 python3-venv python3-tomli \
        gcc libc6-dev pkg-config libglib2.0-dev libpixman-1-dev \
        binutils-aarch64-linux-gnu gcc-aarch64-linux-gnu \
        gcc-arm-none-eabi \
        netcat-openbsd \
        bison flex libssl-dev libgnutls28-dev efitools

What each group is for:

- `meson ninja-build python3 python3-venv python3-tomli gcc libc6-dev
  pkg-config libglib2.0-dev libpixman-1-dev` — the QEMU build itself.
  (`python3-venv` provides `ensurepip` and `python3-tomli` the TOML parser that
  QEMU's `configure`/meson need; both are stdlib on newer distros but separate
  packages on 22.04.)
- `binutils-aarch64-linux-gnu gcc-aarch64-linux-gnu` — the aarch64 bare-metal
  hello test + a static initramfs init.
- `gcc-arm-none-eabi` — the Cortex-M7 firmware tests (`tests/cm7-hello`,
  `tests/m7-boot`).
- `netcat-openbsd` — the M7 boot/fault tests drive QEMU's HMP monitor over a
  Unix socket with `nc -U`; the openbsd variant is the one with `-U`.
- `bison flex libssl-dev libgnutls28-dev efitools` — the U-Boot SPL test.

This list is exercised end-to-end by `tests/docker-repro/run.sh` (a clean
`ubuntu:22.04` container: build + smoke tests + a Linux boot to userspace).

## Architecture overview

- **6× Cortex-A55** (GICv3 / GIC-600), the application cores running Linux.
- **1× Cortex-M33** running the real NXP System Manager firmware. Released from
  reset only when SM firmware is present in its ITCM.
- **MU2 cross-connect — the SCMI transport.** The A55-side mailbox
  (MUA @0x445b0000) and the M33-side mailbox (MUB @0x445c0000) are peer-linked
  over a shared SMT SRAM. Linux's SCMI doorbells on MUA reach the SM via MUB;
  the SM's responses on MUB raise the A55's MU IRQ via MUA.
- Real device models for the pieces the base boot exercises: LPUART, uSDHC, MU,
  GIC, the system-counter timer, ANATOP PLLs, SRC, GPC, ELE responder, LPI2C +
  PMICs, and the DPU display controller (FetchLayer scanout + a
  `fsl,imx-irqsteer` vblank). The networking, CAN, audio, JPEG and
  small-peripheral models listed under "What runs today" are likewise real;
  blocks no driver touches are logging stubs.

All memory-map addresses and IRQ numbers come from the NXP BSP, never guessed:
the Linux DTS
(`references/linux-imx/.../imx95.dtsi`) for peripherals the kernel sees, and
the U-Boot RM-derived header for the SCMI-routed peripherals SPL pokes before
SCMI is up. The RM is authoritative for register behaviour; the DTS for
addresses and IRQ numbers.

## Repository tour

| Path | Purpose |
| --- | --- |
| `hw/arm/fsl-imx95.c`, `include/hw/arm/fsl-imx95.h` | SoC realization: CPUs, GIC, M33, device wiring, memory map, logging stubs |
| `hw/arm/imx95-evk.c`        | 19x19 EVK board file |
| `hw/char/imx_lpuart.c`      | LPUART model (console) |
| `hw/misc/imx_mu.c`          | NXP MU (V2) model — doorbell + peer cross-connect |
| `hw/i2c/imx_lpi2c.c`        | LPI2C master (interrupt-driven) |
| `hw/net/can/flexcan.c`      | FlexCAN controller (all 5; QEMU CAN bus, CAN-FD) |
| `hw/net/fsl_enetc.c`        | NETC ENETC v4 Ethernet PF (PCIe endpoint; BD-ring DMA, MSI-X via ITS) |
| `hw/timer/imx95_sysctr.c`   | system-counter clockevent timer |
| `hw/misc/imx95_{src,anatop,gpc,pmic,dpu,ele_server,wdog}.c` | SM/Linux bring-up device models |
| `hw/misc/imx95_aonmix.c`    | AONMIX CPU-WAIT gates (the SM's M7 and A55 run/hold control) + A55 reset vectors |
| `tests/swap-boot/run.sh`    | full Linux-on-real-SM boot |
| `tests/sm-banner/run.sh`    | SM standalone to its debug monitor |
| `tests/cm7-hello/`, `tests/m7-boot/` | in-tree M7 firmware + standalone M7 boot test |
| `tests/m7-fault-recovery/`  | SM-driven M7 fault recovery test (v1.x Step 5) |
| `tests/flexcan/`, `tests/qtest/flexcan-test.c` | FlexCAN Linux end-to-end harness + model qtest |
| `tests/docker-repro/`       | clean-room reproducibility: build + boot in a pristine `ubuntu:22.04` container |
| `tests/netc/`, `tests/qtest/fsl-enetc-test.c` | NETC bring-up (DT patch + boot), iperf throughput load-soak, + RX-scatter/wraparound qtests |
| `tests/functional/aarch64/test_imx95_evk.py` | env-gated functional test (Linux boot + M7 fault recovery) |
| `scripts/probe_stall.py`    | A55-hang frame-pointer debugger ([scripts/README.md](scripts/README.md)) |
| `docs/system/arm/imx95-evk.rst`   | QEMU-conventions machine documentation |
| `docs/imx95/methodology.md`       | debugging methodology + the project's working mode |
| `docs/imx95/known-limitations.md` | full limitation diagnoses |
| `docs/imx95/smmu-not-modelled.md` | decision record: why the Arm SMMU-v3 is not modelled |

## Known limitations

Three capabilities are **modelled, tested and failing** rather than missing or
stubbed — A55 hotplug under the vendor EL3 chain, the DRAM size U-Boot reports on
the released-image path (silent-wrong), and SAI playback at any rate but 48 kHz.
Each has a reproducer and is recorded under
[Known broken](#known-broken--modelled-tested-and-failing) above; this section
covers what is *absent or deferred*, which is a different thing.

**Deep cpuidle requires `cpuidle.off=1`.** Without it, Linux hangs shortly
after `SCMI Notifications - Core Enabled`. The mechanism is fully
characterized, and the gap is in QEMU core, **not** the i.MX 95 machine model:

1. Linux's `cpu-pd-wait` idle state has `local-timer-stop`, so an idling core
   shuts down its per-CPU arch timer and relies on a broadcast clockevent.
   **The machine model provides this** — `hw/timer/imx95_sysctr.c` is a real
   system-counter timer (live counter + compare-match IRQ on GIC SPI 72).
2. On entering that state, Linux's GIC `cpu_pm` notifier disables the per-CPU
   GIC interface (matching real silicon, where a deeper power state is entered).
3. **QEMU's GICv3 model does not implement the architectural WakeRequest** — it
   never wakes a halted CPU on a pending interrupt once the CPU interface is
   quiesced. So a cross-CPU wake (e.g. a `stop_machine` IPI) can't reach the
   idle core, and the boot hangs. This affects any GICv3 guest whose idle state
   quiesces the CPU interface; it was observed here, not surveyed across machines.
4. With `cpuidle.off=1`, Linux uses shallow WFI on the still-running per-CPU
   arch timer and boots cleanly. The proper fix is QEMU-core work.

**The Arm SMMU-v3 is not modelled, so all DMA is identity-mapped.** The window
at `iommu@490d0000` reads as zero. That is enough for U-Boot SPL's
`disable_smmuv3()` to complete, and it makes Linux's `arm-smmu-v3` fail probe
deterministically (`no translation support!`, -ENXIO). Because `iommus` and
`iommu-map` are *optional* device-tree supplier bindings, the masters behind the
SMMU are not blocked: each one waits out the 10 s deferred-probe timeout, warns
`deferred probe timeout, ignoring dependency`, and binds with **direct DMA ops,
where the device address equals the physical address**. The affected masters on
a stock dtb are eDMA3, uSDHC1-3, USB2 (ChipIdea), USB3 (dwc3), the Neutron NPU,
and every PCIe/NETC endpoint — 31 stream IDs across 10 masters. Our tests strip
the property only to skip that wait; the machine warns on the first guest read
of `SMMU_IDR0`, and warns again if a supplied dtb has had the properties
stripped. The first warning fires on every Linux boot; a harness that treats
stderr as a failure can silence it with
`-global driver=imx95.smmu-stub,property=quiet,value=true` (long form required)
without changing anything the guest sees. The reasoning behind not modelling it
— the stream-ID table, what two integration spikes measured, and the four
additive changes that would close the gap — is in
[`docs/imx95/smmu-not-modelled.md`](docs/imx95/smmu-not-modelled.md).

Real i.MX 95 silicon runs those same masters in a **translated, strict-mode**
IOMMU domain, so this is a gap in the direction that matters: DMA-addressing
bugs that hardware catches pass silently here. Specifically, a CPU physical
address used where a `dma_addr_t` is required (including the Neutron
`base_ddr` ioctl field, which the kernel writes to hardware unvalidated), DMA
after `dma_unmap`, an under-sized mapping, a new master or ENETC VF with no
`iommus`/`iommu-map` entry, and IOVA leaks all work in this emulator and fault
on the real part. Validate DMA-API correctness on hardware before release, and
consider `CONFIG_DMA_API_DEBUG=y` for emulator runs. Equally, anything that
*needs* a working IOMMU cannot be exercised here at all: VFIO/device
passthrough, `/sys/kernel/iommu_groups`, DMA isolation between the A55s and the
NPU/USB3/PCIe, SMMU fault reporting and the PMCG counters. A dtb with its IOMMU
properties stripped must never be booted on silicon, where the SMMU aborts DMA
from any stream nobody attached.

**The GPU and the VPU (Wave6) are not functionally modelled** (no GPU rendering,
no VPU video codec; the HW JPEG codecs, a separate block, are functional). Linux
still *sees* both: the Wave6 VPU drivers bind (`/dev/video*` present), and the
Mali GPU model reports the real Mali-G310 GPU_ID so kbase **identifies** it
(`GPU identified as 0x4 arch 10.12.7`) and then fails the un-modelled CSF
bring-up **cleanly** (-EIO) — no hang, no fake `/dev/mali0`. (A fully-bound GPU
couldn't render anyway: kbase's userspace is Arm's proprietary libmali, not
Mesa.) The **Neutron NPU brings up end to end**: the remoteproc
loads `NeutronFirmware.elf` into the modelled DTCM/ITCM, the compute driver binds
(`/dev/neutron0`), and the LiteRT Neutron delegate + `benchmark_model` run
(`tests/neutron/`) — but the NPU itself does not compute: the proprietary
firmware's inference is out of scope. (The 0 offloaded nodes that `run.sh`
reports is a property of its **stock, unconverted** model, which offloads 0 on
silicon too, not of this emulator — see the Neutron entry under "What runs
today". NXP's eIQ `neutron-converter` is x86-64-only, so model compilation is a
host step here and on hardware alike.)

Full diagnoses, including the icount × multi-CPU finding, are in
[`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md).

## Roadmap & milestone history


Near-term focus is the **display** and **camera ISP** rows in the table below.
The generic-QEMU changes this machine depends on — in `target/arm` (the ARMv7-M
PMSAv7 fix in `ptw.c`, and `tcg/tlb_helper.c`) and `hw/sd` (`sdhci.c`, `sd.c`)
— are carried in this fork rather than submitted; see
[Licence, provenance & compliance](#licence-provenance--compliance).

**NETC networking** (all three ENETC ports, incl. 10G), **FlexCAN** (all five
controllers), the **DPU display** (boot logo on screen), the **usb2 ChipIdea**
host (`usb-kbd` input), **audio** (all three ASoC cards), the **functional HW
JPEG** codecs (encode + decode via libjpeg; decode additionally validated
through the real GStreamer stack), and the
functional **GPIO / TPM PWM / ADC / I²C** peripherals are **done** and described
under "What runs today" above. **Linux block storage** is now functional too —
read/write **eMMC + SD** over the uSDHC/ADMA datapath, enough to mount an ext4
rootfs read-write and boot a **Weston desktop** off it. The **Neutron NPU** also
comes up end to end (`remoteproc` + driver + LiteRT delegate running
`benchmark_model`); only its proprietary on-NPU compute is deferred. What
remains is forward-looking:

| Feature | What | Target |
|---|---|---|
| **Display — bridge timing + deeper KMS** | DSI/HDMI bridge timing and deeper KMS coverage — multi-plane compositing (RGB + NV12 planes, alpha-blend, scaling), the boot-logo scanout, a real vblank/irqsteer and **both pixel pipelines** (CRTC 0 + CRTC 1) already work today over the LayerBlend chain | next |
| **Camera ISP** | **Done for debayer (v2.6.0):** raw Bayer in, developed colour out through the stock V4L2 mem2mem path; the harness gates per-channel correlation at r ≥ 0.95 and measures 0.995 / 0.998 / 1.000. Black level and white balance (`OB_WB0`) are live. What remains is the rest of the `params` pipeline — gamma, colour matrix, denoise, tone mapping — which the model accepts and announces rather than silently applying. Design note: `docs/design/neoisp-model.md` | tuning next |
| **Functional codec** | The VPU (Wave6) encode-decode datapath — the **JPEG codecs are now functional** (libjpeg-backed encode + decode; decode validated through the real GStreamer media stack); the firmware-driven Wave6 compute engine is not modelled | deferred |
| BT-SCO audio + SAI capture | A real sample path for the BT-SCO (dummy-codec) card and SAI RX capture (**WM8962 playback + MICFIL PDM capture are already functional**) | deferred |
| GPU / VPU / NPU compute | Functional Mali / Wave-VPU models, and actual NPU inference (the Neutron driver/firmware/delegate stack already brings up end to end; the proprietary NPU compute itself is out of scope) | deferred |
| Real-time peripherals | TSN, DSP for M7 / mixed-criticality workloads (FlexCAN + audio SAI already done) | deferred |

The deferred rows are characterized with precise failure points in
[`docs/imx95/known-limitations.md`](docs/imx95/known-limitations.md); none is a
fidelity compromise in the modelled hardware.



- **v0.0.1–v0.0.2** — scaffold; real memory map from the DTS; `imx.lpuart`
  model + LPUART1 console; bare-metal hello.
- **v0.1** — U-Boot SPL banner. NXP MU model, SCMI server stub, ELE responder,
  watchdog stub.
- **v0.2** — SPL → U-Boot proper over an emulated SD boot chain. `TYPE_IMX_USDHC`,
  the uSDHC SDMA-boundary fix, AHAB-container SD boot.
- **v0.3** — U-Boot interactive prompt. LPI2C, `psci-conduit=smc`, USB stubs,
  the LPUART WATER RX-count fix.
- **v0.4** — Linux 6.12.49 boots via `-kernel`: 6 A55s up via PSCI, GICv3, SCMI
  mailbox transport.
- **v0.5** — Linux to userspace (on the C-stub SCMI server); the cpuidle hang
  root-caused and worked around with `cpuidle.off=1`.
- **v0.6** — Cortex-M33 SM core; loads + executes the real NXP SM firmware.
- **v0.7** — SM through early init + PMIC/IO-expander (BBNSM, WDOG2, XCACHE,
  HSIOMIX, LPI2C + PF09/PCAL6408A).
- **v0.8** — SM to its debug monitor (GPC modelled).
- **v0.9** — the real SM serves Linux's SCMI: dual-aperture MU2 cross-connect +
  the SM driven through full init (PF53, FSB, SRC, eMcem, ELE, ANATOP/ARM-PLL,
  config-ops) so `LMM_Init` enables the AP mailbox.
- **v0.10** — Linux boots to userspace **on the real SM**: walked the
  deferred-probe cascade (eDMA, the DPU command-sequencer, clock-provider
  syscons, netc, usb3) to `/init`.
- **v1.0** — polish: boot time cut ~9× (icount off the default boot path), the
  system counter modelled as a real clockevent timer, the vestigial C-stub SCMI
  server removed (real SM is now the only provider), and documentation.
- **v1.0.1** — LPUART RX read-only-bit storm fix.
- **v1.x** — Cortex-M7 integration, completing the i.MX 95 CPU complement
  (6× A55 + M33 SM + M7). Six steps: M7 instance + parallel boot + 36 h soak
  (Step 2); silicon-faithful SM-driven release via `SRC_GEN.SCR.M7MIX_RELEASE`
  + 36 h soak (Step 3); SM-orchestrated boot + Linux `imx_rproc` attach + stock
  NXP `imx_rpmsg_pingpong` 100-message exchange + a generic ARMv7-M PMSAv7 fix
  in `target/arm/ptw.c` (Step 4); SM-driven M7 fault recovery via
  `CM7_SYSRESETREQ_IRQn` → `lm_reset` (Step 5); methodology + validation docs
  (Step 6). Tagged `imx95-v1.x` (commit `179debec9c1`).
- **v1.1** — accumulated v1-line work on top of v1.x: a from-scratch **FlexCAN**
  controller (`hw/net/can/flexcan.c`, all 5 instances) validated end-to-end with
  the real Linux `flexcan` driver (`tests/flexcan/` + a model qtest); the
  **SDHCI shutdown fix** so guest `poweroff` exits cleanly
  (`SDHCI_QUIRK_SDCLK_AUTO_GATE`), banked by a clean 24 h stability soak;
  graceful display/camera interface stubs; and an M7 rpmsg ping/pong functional
  test. Tagged `imx95-v1.1` (commit `1136cb4c17b`).
- **v2.0.0** — NETC networking. NETC was
  developed on this branch (`main`) on top of the v1 line, so the series is
  one linear history; `main` is the repository default. (The
  `imx95-scaffold` branch remains the pure-v1 line, without NETC.) A functional
  GICv3 ITS + an integrated-ECAM
  PCIe host + a from-scratch ENETC v4 Ethernet PF (`hw/net/fsl_enetc.c`, PCI
  `1131:e101`) with a BD-ring DMA engine and MSI-X via the ITS. The stock Linux
  `nxp_enetc4` driver brings up `eth0` at 1Gbps and **ping works** over a slirp
  backend; RX BD-ring scatter + ring wraparound have deterministic qtests
  (`tests/qtest/fsl-enetc-test.c`), and a 24-hour iperf load-soak passed (zero
  errors, flat memory).
- **v2.x (on `main`)** — the EVK's display / HMI / media peripherals on
  top of v2.0.0: the **second + third ENETC ports** (1G port-to-port on one emulated board
  traffic, plus the 10G `eth2`); the **DPU display** path (FetchLayer
  scanout + a from-scratch `fsl,imx-irqsteer` driving the FrameGen vblank, so
  the boot logo renders — six Tux at 1920×1200 — and atomic commits complete on
  interrupt); the **usb2 ChipIdea** host (`usb-kbd` HID input, with the VBUS
  PCAL6524 expander modelled); the **audio stack** (eDMA + SAI + MICFIL + a real
  WM8962 codec, so all three ASoC cards register — `tests/audio/`); the
  **functional HW JPEG** codecs (libjpeg-backed encode + decode, validated
  model-level by qtest and through the real GStreamer media stack —
  `tests/gstreamer/`); and a sweep of **functional small peripherals** —
  RGPIO (`tests/gpio/`), TPM PWM (`tests/pwm/`), the i.MX93 ADC (`tests/adc/`),
  real interrupt-driven LPI2C masters with their expander / LED / ADP5585
  slaves (`tests/i2c/`), and a LUT-driven **FlexSPI** controller + serial NOR
  (`hw/ssi/imx_fspi.c`, a 64 MiB `mtd0` with read + write/read-back —
  `tests/flexspi/`); and the **Neutron NPU** brought up end to end (`remoteproc`
  loads `NeutronFirmware.elf`, the compute driver binds `/dev/neutron0`, and the
  LiteRT Neutron delegate runs `benchmark_model` — `tests/neutron/`; the
  proprietary on-NPU compute stays out of scope). Along the way: backed the PCIe
  `app`/`atu` windows so an unbacked-register external abort can't wedge the boot.
- **v2.x storage + Wayland desktop (on `main`)** — made Linux block
  storage functional and stood up a Weston desktop on it. A generic `hw/sd`
  fix (open-ended multi-block read+write returned the card to the transfer
  state via the controller's implicit STOP — the "Card stuck being busy" hang)
  unblocked read/write **eMMC + SD** over the uSDHC/ADMA datapath; the board
  now wires the SD slot (`-drive if=sd` on uSDHC2 with GPIO3 card-detect), with
  `tests/sd-emmc/` proving write+readback+persist on both card types. On top of
  that, the NXP `imx-image-full` rootfs mounts read-write from eMMC and systemd
  brings up **Weston** (software-rendered/pixman) on the DPU — `tests/weston/`.
- **v2.3.0 — robustness hardening + the M33 idle/density fix (on `main`).**
  Two QA fuzzers (`tests/imx95-mmio-fuzz/`): an MMIO register-robustness sweep
  over the full device surface and an eDMA descriptor fuzzer that builds
  coherent-but-hostile TCDs. Together they found and fixed two real model bugs —
  an XCVR undefined-behaviour on 8-byte register-region reads (a 32-bit
  accumulator shifted ≥32) and an unbounded eDMA channel transfer a guest could
  turn into a VM hang (now length-bounded). A **24 h "everything-soak"**
  (`tests/soak-everything/`) ran every modelled datapath concurrently — NETC ×3,
  audio, JPEG, USB-HID, DPU, FlexCAN, virtio-9p, camera, both PCIe RCs, plus the
  M33 SM and M7 — for a full day with zero anomalies. And the headline: the
  **M33 idle/density fix**. An idle board was burning ~1 host core; it was
  root-caused to an upstream QEMU Cortex-M bug (the WFE *event register* wrongly
  gating WFI in `arm_cpu_has_work()`, so a Cortex-M that takes an interrupt then
  idles with `WFI` spins) — reproduced on a stock `mps2-an505` with a 12-line
  bare-metal program. The fix was already upstream (`6fd2fcdc61b`, cherry-picked)
  plus a 95-side commit it exposed: the SM/boot drove M33/M7 start/stop via
  `cs->halted` without the PSCI `power_state`/`halt_reason`, so a running M-core
  tripped the new assert (`fsl_imx95_set_cpu_run()` keeps them consistent). With
  the SM built `M=2` (no debug-monitor busy-poll), an idle board drops from
  **~109 % to ~15 % host-CPU/board** `[MEASURED — 25-board A/B]`, a **~7.3×**
  per-board CPU cut `[DERIVED — the ratio of those two]`. The board-count limits
  that used to be quoted here (~29 CPU-bound → ~51 RAM-bound) are `[DERIVED]`
  extrapolations from that per-board figure; **no run at that scale has ever been
  performed**, and the host census was not recorded, so they are predictions and
  not results.
- **v2.4.0 — Path B: the 10G port links through its real PHY chain (on
  `main`).** The stock `ethernet@10,0` (`10gbase-r`,
  `managed = "in-band-status"`) now comes up at 10 Gbps through a fully-modelled
  **NETC EMDIO → Aquantia AQR113C → DesignWare xPCS** path — no fixed-link
  shortcut. A new EMDIO controller (`hw/net/imx95_netc_emdio.c`, a PCI endpoint on
  a second GPEX host for the bus-1 ECAM) fronts an embedded AQR113C c45 PHY; a
  model **fidelity fix** flips the ENETC PCI Revision ID 1→4 so the driver routes
  the in-band PCS through the DW xPCS (not a Lynx PCS) — a wrong revision byte was
  silently forking the driver down the wrong subsystem — and the AQR vendor probe
  registers + the xPCS in-band config/link-status handshake complete the link.
  `tests/netc/run-real-10g.sh` PASSes only when a port reports `Link is Up -
  10Gbps/Full` with the Aquantia AQR113C driver bound and no `pcs_config`
  timeout. Also lands the **board-to-board SPI + CAN interconnect** (joining
  eth/UART): `net/can/can_host_chardev.c` and a real eDMA-driven `fsl-lpspi`
  over `spi_link`, cross-validated 95↔91 (SPI) and 95↔MCX (CAN).
- **v2.5.0 — camera → LCD: the vision transport path, end to end (on
  `main`).** A *smart camera* frame — a sensor emitting already-developed YUYV
  rather than Bayer — arrives over MIPI CSI-2, the ISI DMAs it into DRAM, a V4L2
  client `DQBUF`s it and blits it into `/dev/fb0`, and the DPU scans it out to
  the 1280×800 LVDS panel. The NeoISP is deliberately **not** in this path: with
  no image processing between capture and scanout, a transport fault cannot hide
  behind a resample that still looks like a photograph. Proved two independent
  ways (`tests/camera-to-display/`), because either alone is weak — the guest
  hashes the captured frame and the host hashes what it fed in (equal ⇒ the image
  crossed *intact*, not merely arrived), **and** a `screendump` of the panel is
  correlated against the source image (a correct hash with a black screen is
  still a broken display path). Result: hashes equal, **r = 1.0000**, luma MAE
  0.5. Also hardens the ISI's host-frame source: an unusable frame used to fall
  back to the synthetic gradient **silently**, which every downstream check
  passes; it now warns loudly and the harness fails on it. Ships alongside the
  Neutron runner backend + cross-executor oracle and the enet-lab3 two-port lab
  artifacts.
- **v2.6.0 — the ISP develops raw Bayer (on `main`).** `isp@4ae00000` was two
  windows of backing store: the `neoisp` driver bound completely — regmap, soft
  reset, power domain, clocks, IRQ 222, 48 `/dev/video` nodes — and processed no
  pixel. `hw/display/imx95_neoisp.c` makes it work. A raw Bayer frame goes in
  through the stock V4L2 mem2mem path and a developed colour image comes out,
  gated on **per-channel correlation** against the RGB the mosaic was sampled
  from (**r = 0.995 / 0.998 / 1.000**, `tests/isp-develop/`), plus a qtest that
  drives the registers with no kernel involved. The debayer is bilinear and the
  block's real arithmetic is proprietary, so this is structurally correct rather
  than bit-exact — and **tuning beyond the first stage is accepted but not yet
  applied** (`OB_WB0` black level / white balance is live),
  which is stated in the model's own header because a knob that silently does
  nothing is worse than one that is absent.

- **Silicon-diffed fidelity + the full U-Boot boot chain (on `main`).**
  Register-diffed the model against a **real board** — an **FRDM-IMX95-PRO**,
  the same SoC as the modelled 19x19 EVK but a different board, which bounds
  what the comparison can settle. Silicon disagreed with, and corrected: the
  Mali GPU_ID, the NETC EMDIO PCI class/revision, RGPIO identity registers, a
  Neutron mailbox RESET that was quietly reloading NPU firmware before every
  inference (average inference 165 ms → 41 ms), and a **two-phase Neutron
  mailbox** (the driver's synchronous `RUN_ACK` (0xA3) is posted before the
  later `DONE`, matching how silicon acknowledges a submitted job — the on-NPU
  compute stays out of scope as before). The board also confirmed ENETC rev 4,
  the SCMI protocol counts and the LPUART/LPSPI/LPI2C identity registers.
  Found by other means, not by the register diff: the **A55/SM boot order**
  (all A55 cores held in `CA55_CPUWAIT` until the SM boots the AP), which
  un-broke the SPL banner; the **ROM handover/passover tables**, so **U-Boot
  proper loads off eMMC and reaches its prompt**; **three ENETC RX-descriptor
  bugs that Linux had hidden** (R-bit ownership, swapped F/R status bits,
  ignored `RBPIR` writes) and the **EMDIO clause-22 PHY** — so U-Boot **writes
  eMMC and network-boots a Linux kernel over Ethernet to userspace**
  (`tests/uboot/run.sh`, `tests/uboot/run-linux.sh`); the **NETC 1588 PHC**
  (`ptp_netc`); a missing **ENETC TX-checksum offload**, without which TCP to a
  *real peer* had never worked and only ping had — slirp does not verify L4
  checksums, which is why the iperf soak over slirp passed while board-to-board
  TCP was dead (surfaced by a failing interconnect gate between two emulated
  boards, not by silicon); and a **host-seeded BBNSM RTC**
  (the guest wall-clock was stuck at 1970 — the SM RTC → SCMI BBM → Linux
  `hctosys` chain now yields real host time, so guest `date` is correct).

## Licence, provenance & compliance

GPL-2.0-or-later, the same as QEMU. Based on upstream QEMU; see
[`README.rst`](README.rst) and `LICENSE` for QEMU's own authorship and
licensing. The implementation was written by the maintainer working
with an AI coding assistant (Anthropic's Claude); hardware behaviour was specified from the NXP
i.MX 95 Reference Manual, and the result was reviewed, built, executed and validated on
emulation and against an FRDM-IMX95-PRO board (same SoC; the machine modelled is the 19x19 EVK).

Licence, derivation and validation checks were run on the **13-patch subset that was
prepared as an upstream candidate** — tag
[`imx95-compliance-13p`](https://github.com/kylefoxaustin/qemu-imx95/tree/imx95-compliance-13p)
at `3d82d068f32`, so the tree the numbers describe can be fetched and the checks re-run —
21 added files and 18 modified — **not** on the whole `main` branch, which adds roughly
350 files. These checks are kept even though the series is not being submitted to
qemu-devel: this is a public fork of a GPL project, and clean provenance is what makes
it reusable. Results:

- **21 of 21** added files carry `SPDX-License-Identifier: GPL-2.0-or-later`; every added
  `.c`/`.h` file on `main` carries one too.
- **19 of 21** carry a copyright notice. The two without are the `.rst` and the functional test,
  matching upstream convention: 0 of 2 peer `test_*_evk.py` files carry one, and 36 of the 38
  peer board documents carry no SPDX tag either.
- **0** added files carry a third-party copyright notice.
- **0** verbatim overlap at 8 significant lines against four corpora totalling 40,173 files —
  this repository, and NXP's `linux-imx`, `uboot-imx` and `imx-qemu` driver trees. `linux-imx`
  and `uboot-imx` are also zero at 5 lines; the 5-line hits elsewhere are QEMU framework
  boilerplate, established by inspecting the matched blocks.
- No external dependencies and no vendored third-party source. The fork adds no compiled
  binaries; the images it tracks are screenshots and test fixtures under `docs/images/` and
  `tests/`. Test fixtures needing third-party binaries are built on demand rather than stored.

Method, the per-file manifest, the full results and **the limits of each check** are in the
documents below. The derivation check is a local one: 8 significant lines is one threshold, not
any particular tool's algorithm; it detects reformatted copies but not restructured or
renamed-variable derivation; and four corpora are not a commercial database.

### Where the documents are

| document | contents |
|---|---|
| [`docs/oss-compliance-log.md`](docs/oss-compliance-log.md) | full procedure and log: what was run, how to read `reuse` output, every finding and non-finding with the peer counts behind it, the pitfalls that produced wrong answers during the pass, the known gaps in the wider fork, and a re-run checklist |
| [`docs/oss-compliance-manifest.csv`](docs/oss-compliance-manifest.csv) | per-file manifest (path, added/modified, SPDX, copyright, lines) |
| [`docs/oss-compliance-derivcheck.py`](docs/oss-compliance-derivcheck.py) | the derivation-check script, so the table above can be reproduced or re-run at a different threshold |

---

**Created and maintained by Kyle Fox — [@kylefoxaustin](https://github.com/kylefoxaustin).**
A QEMU port of the NXP i.MX 95 with the full CPU complement
(6× Cortex-A55 + the Cortex-M33 System Manager + the Cortex-M7), booting real
Linux on the real NXP System Manager firmware.
