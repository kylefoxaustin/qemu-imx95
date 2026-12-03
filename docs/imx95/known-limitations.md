# qemu-imx95 — Known limitations

These are the things qemu-imx95 does **not** do, with the diagnosis for each.
The recurring theme: where a limitation exists, it is named precisely and
attributed to the correct layer (the i.MX 95 machine model, vs. QEMU core, vs.
a universal property of software SoC emulation).

---

## 1. Deep cpuidle requires `cpuidle.off=1`

**Symptom.** Booting Linux without `cpuidle.off=1` on the cmdline hangs the
machine shortly after `arm-scmi ... SCMI Notifications - Core Enabled`.

**Diagnosis (two layers, both characterized).** Linux's only CPU idle state,
`cpu-pd-wait`, has the `local-timer-stop` property, so entering it requires a
working **broadcast clockevent** and quiesces the per-CPU GIC interface:

1. **Broadcast timer (machine-model layer — fixed).** With `local-timer-stop`,
   an idling core shuts down its per-CPU arch timer and depends on a broadcast
   clockevent to be woken for the next tick. On i.MX 95 that is the system
   counter (`timer@44290000`). It is modelled for real in
   `hw/timer/imx95_sysctr.c`: a live 24 MHz up-counter, the CMPCV/CMPCR compare
   registers, and a compare-match interrupt on GIC SPI 72. (Before this model,
   the counter was a RAM stub with no live count and no IRQ, so idle cores
   never woke — the original reason `cpuidle.off=1` was needed.)

2. **GIC WakeRequest (QEMU-core layer — not fixed).** Once the broadcast timer
   lets Linux enter the deep state, the failure moves: on entry, Linux's GIC
   `cpu_pm` notifier disables the core's GIC CPU interface (group disable / PMR
   mask), then the core WFIs (QEMU's PSCI `CPU_SUSPEND` is a bare `helper_wfi`).
   A subsequent wake interrupt — a `stop_machine`/reschedule **SGI**, the arch
   **PPI**, or an **SPI** — is held pending in the redistributor but never
   delivered: `gicv3_cpuif_update()` only asserts `parent_irq` (the sole path
   that breaks a QEMU CPU out of WFI) when `icc_hppi_can_preempt()` is true,
   i.e. the interface is enabled. The redistributor stores
   `GICR_WAKER.ProcessorSleep`/`ChildrenAsleep` as register bits only — there
   is **no WakeRequest** that wakes a quiesced core on a pending interrupt.

   GIC trace at the hang (CPUs 1–5, each with a pending wake interrupt that is
   not asserted):

   ```
   CPU i/f 0x200  HPPI irq 1   group 2 prio 192 -> setting IRQ 0   (SGI 1, the stop_machine IPI)
   CPU i/f 0x400  HPPI irq 104 group 2 prio 192 -> setting IRQ 0
   CPU i/f 0x100  HPPI irq 26  group 2 prio 255 -> setting IRQ 0   (arch-timer PPI)
   ```

**Attribution.** The i.MX 95 machine model is correct — the broadcast timer
that this platform needs is modelled. The remaining gap is in QEMU core
(`hw/intc/arm_gicv3_cpuif.c` / `arm_gicv3_redist.c`) and affects *every* GICv3
machine whose guest quiesces the CPU interface before WFI; it is just rarely
exercised because most QEMU arm64 setups don't enable such idle states.

**Fix shape (deferred).** Model the architectural WakeRequest: wake a halted
CPU on a pending, distributor/redist-enabled interrupt even when the CPU
interface is quiesced; the guest's cpuidle-exit path re-enables the interface
and takes the interrupt. This wants upstream-grade care (avoid spurious-wake
loops); the proper fix is QEMU-core work
(`docs/reviews/deferred-community-writeups.md`).

**Workaround.** `cpuidle.off=1`. Linux then uses shallow `arch_cpu_idle` WFI on
the still-running per-CPU arch timer and boots cleanly to userspace.

---

## 2. `-icount` inflates the boot ~9× (do not use it for normal boots)

`-icount shift=auto` is a debug-determinism tool, not a normal-boot config. On
this heterogeneous A55+M33 machine, where both sides can sit in WFI between
SCMI/MU round-trips, icount delays interrupt/timer delivery to idle CPUs, so
Linux's `wait_for_completion_timeout()` waits run their full duration in
virtual time instead of completing on the IRQ. Measured boot-to-`/init`:

| config | time to /init |
| --- | --- |
| `-icount shift=auto` | 114.5 s |
| no icount | **13.2 s** |

Both produce the identical set of probe-timeout warnings — icount isn't adding
work, it inflates virtual time. The boot path therefore runs **without** icount
by default; it remains available behind `ICOUNT=1 tests/swap-boot/run.sh` for
when a race actually needs deterministic, non-perturbing tracing (see
methodology Pillar 3). This is also a general QEMU property, filed as a
community writeup.

---

## 3. Accelerator COMPUTE (GPU / VPU / NPU) is out of scope

> Rewritten 2026-11-18. This section described the state before the display,
> camera, ISP and NPU work landed, and contradicted the README for months. What
> remains out of scope is the *proprietary compute* of three blocks -- not the
> display and camera paths, which are functional.

The **compute** of the Mali-G310 (GPU), the Wave6 (VPU) video codec and the
Neutron (NPU) is not modelled: no GPU rendering, no VPU codec, no on-NPU
inference. Linux nonetheless sees all three, and each fails honestly rather than
fabricating a result:

- **Mali GPU.** The model reports the real Mali-G310 `GPU_ID` (read back from
  FRDM silicon), so kbase **identifies** the part -- `GPU identified as 0x4 arch
  10.12.7` -- and then fails the un-modelled CSF bring-up **cleanly** with
  `-EIO`. No hang, and no fake `/dev/mali0`. A fully-bound GPU could not render
  here anyway: kbase's userspace is Arm's proprietary libmali, not Mesa.
- **VPU.** The i.MX 95 codec is **Wave6** (`cnm633c`), not the Amphion of the
  i.MX 8M line. The drivers bind on the stub and register `/dev/video*`; the
  firmware-driven compute engine is not modelled. The two CAST `mxc-jpeg`
  blocks are a *separate* IP and are fully functional (libjpeg-backed encode +
  decode, decode validated through GStreamer).
- **Neutron NPU.** Brings up end to end: `remoteproc` loads
  `NeutronFirmware.elf`, the compute driver binds `/dev/neutron0`, and the LiteRT
  delegate runs `benchmark_model`. A converted model's `NeutronGraph` node is
  claimed and the mailbox `RUN` -> `DONE` round-trip completes
  (`tests/neutron/run-converted.sh`); what is absent is the **numerical** result.
  Two things that are easy to misread: the 0 offloaded nodes reported by
  `run.sh` is a property of its *stock, unconverted* model -- which offloads 0 on
  silicon too -- and NXP's eIQ `neutron-converter` ships x86-64-only, so model
  compilation is a host step on hardware exactly as it is here.
- **Display and camera are NOT in this section any more.** The DPU scans out and
  composites (multi-plane, both pixel pipelines, a Weston desktop), the 2D blit
  engine computes, MIPI-DSI and LVDS bring up panels, and the CSI-2 -> ISI ->
  NeoISP camera chain captures and develops real frames. See the README's
  capability table for the per-block tier and evidence.

Userspace that needs a working Mali ICD (glmark2, Vulkan), `ffmpeg` hwaccel
through the VPU, or real NPU inference will not work here.

This is universal across SoC software emulators: no public software emulator of
any modern SoC's GPU/VPU/NPU exists (Snapdragon, Apple Silicon, Tegra, Exynos,
i.MX — none). The complexity is on the order of writing a full accelerator
driver in reverse, and the result would be orders of magnitude slower than
silicon while still not being functionally useful for accelerator development.
Accelerator work requires real silicon or cycle-accurate RTL simulation; this
emulator targets BSP / SM-firmware / peripheral-driver development and CI.

---

## 4. Some peripheral drivers complete probe with soft failures

A number of Linux drivers for peripherals not on the boot critical path (some
I2C/SPI/PCIe/USB devices, MMC card detection without an actual card, etc.) are
backed by logging stubs and either defer probe or fail soft with `-ENODEV`.
These produce warnings in the boot log but do not panic or hang Linux —
userspace runs cleanly (PID 1 via initramfs). A fully populated runtime
environment (e.g. mounting an actual SD card filesystem, exercising real
I2C-attached sensors) would require modelling more peripherals for real.

**The Linux serial console works in both directions** — LPUART1 for Linux's
stdin/stdout, LPUART2 for the SM debug monitor. The interactive shell from a
BusyBox initramfs accepts typed input and displays output on the host terminal.
(A bug in the LPUART model's FIFO status handling was fixed in commit
741af2f5e3, which also resolved a downstream SCMI desync caused by RX interrupt
storms — one root cause, two symptoms.)

---

## 5. Cortex-M7 — the v1.x milestone (COMPLETE)

The i.MX 95 SoC has a heterogeneous CPU topology of 6× Cortex-A55,
1× Cortex-M33, and 1× Cortex-M7. The M33 has been modelled since v0.6
(it runs the real NXP System Manager firmware and is Linux's sole SCMI
provider). The Cortex-M7 real-time domain was added across the v1.x
milestone, completing the CPU complement. That completion used to be framed
as the gate for an upstream submission to qemu-arm@; **as of 2026-11-18 there
is no planned qemu-devel submission** (see the README's *Licence, provenance
& compliance*), so the milestone stands on its own: the model represents the
full i.MX 95 CPU complement rather than a partial SoC.

The v1.x execution plan has six steps; what's modelled today vs. still
ahead:

| Step | Scope | Status |
| --- | --- | --- |
| 2 | Cortex-M7 CPU instance + TCMs + NVIC + default parallel reset policy + standalone hello firmware + unit/integration tests | **done** (36 h+ parallel-CPU soak passed 2026-05-25, zero anomalies) |
| 3 | M7-first reset sequencing (Scenario 1: M7 released before the A-cluster) | **done** (SRC.SCR.M7MIX-release latch + machine wiring + `tests/m7-first` integration test; 36 h stability soak passed 2026-05-28, zero anomalies, RSS stable, SRC.SCR latch sticky) |
| 4 | SM boots the M7 (real FreeRTOS) before the A-cluster; Linux `imx-rproc` **attaches** to the SM-managed core; full M7↔Linux rpmsg round-trip (Scenario 2) | **done** — see "M7 lifecycle — SM-orchestrated, Linux-attached" below; verified end-to-end with the stock NXP `imx_rpmsg_pingpong` 100-message exchange |
| 5 | M7 lifecycle: the SM boots, manages and **fault-recovers** the M7 (cold-resets the M7 LM on a fault) | **done** — see "M7 fault recovery — SM cold-resets the M7 LM" below; `tests/m7-fault-recovery` verifies the M7 faults and the real SM restarts it |
| 6 | Docs polish + v1.x validation report | **done** — methodology cross-layer patterns in [`methodology.md`](methodology.md); v1.x Steps 3–5 validation in [`validation-report.md`](validation-report.md) |

The **FlexCAN** controllers are now modelled (all five, on QEMU's CAN bus
subsystem — `hw/net/can/flexcan.c`, validated by `tests/qtest/flexcan-test.c`).
Other customer-specific real-time peripherals (TSN networking, audio SAI/DSP,
etc.) remain future scope beyond initial M7 support — none of these are
required for the M7 to demonstrate execution.

### M7 lifecycle — SM-orchestrated, Linux-attached

Unlike a generic remoteproc model where Linux owns the M-core lifecycle,
**the i.MX 95 System Manager boots the M7 before the A-cluster** (per the
SM board configuration `imx-sm/configs/mx95evk.cfg`: `LM1 M7 boot=2`,
`LM2 AP/Linux boot=3`). The AP logical machine does not own the M7 LM, so
Linux cannot start the M7; it only **attaches** to the already-running,
SM-managed core.

Linux's `imx_rproc` driver attaches via the LMM protocol:

```
imx-rproc imx95-cm7: lmm(1) not under Linux Control
```

This is the normal Linux-side behaviour on this board, not an error. (An
earlier draft of this section attributed the Step 4 probe failure to a
`size=0` `rsc_table` reserved-memory node; that hypothesis was wrong. The
real blocker was initrd/DTB **placement**: `arm_load_kernel` landed the
initrd at loader+128 MiB = `0x88000000` and the DTB just above it —
exactly the M7 remoteproc carveout — so the no-map reserved-memory pass
returned `-EBUSY`, the page stayed linear-mapped, and `ioremap` refused
it with `-ENOMEM`. The fix presets the board's initrd start clear of the
carveout.)

The M7 firmware itself is an SCMI agent: the M7's first act after reset
is an SCMI handshake with the SM via MU9 (modelled as the MUI_A5
cross-connect in `hw/misc/imx_mu.c`). This is in addition to the A55↔SM
SCMI channel via MU2.

Once the M7 is running, Linux's `imx_rproc` and the M7's rpmsg-lite
client communicate over the modelled MU7 cross-connect for kick
notifications, with payload exchange via shared vrings in the M7 DRAM
carveout (`0x88000000`). This is the standard OpenAMP architecture:
mailbox notifies, shared memory carries data.

Verified end-to-end with the stock NXP `imx_rpmsg_pingpong` kernel module
performing a 100-message ping/pong exchange in a full A55+M33+M7 boot,
reproducible via the env-gated `m7_rpmsg_pingpong` functional test
(`tests/functional/aarch64/test_imx95_evk.py`; recipe in `tests/m7-rpmsg/`).

**Known unknown (deferred to a later milestone):** MU TR/RR
back-pressure — what real i.MX 95 hardware does when `TR` is written
while `RR` is already full. The current model overwrites silently. The
tested workload (rpmsg-pingpong) does not exercise this case because the
receiver drains `RR` before the sender can issue another kick; the
correct guard behaviour needs reference-manual review before it is
modelled.

### M7 fault recovery — SM cold-resets the M7 LM

The real System Manager owns the M7's whole lifecycle, including
**fault recovery**: the M7 LM is configured (`mx95evk.cfg`:
`FAULT_M7_LOCKUP/RESET/WDOG5 reaction=lm_reset`) so that on an M7
fault the SM cold-resets the M7 logical machine. The model wires this
end-to-end:

- The M7's NVIC `SYSRESETREQ` is routed to the SM as
  `CM7_SYSRESETREQ_IRQn` on the M33's NVIC, the way the SRC routes it
  on silicon. When the M7 asserts `SYSRESETREQ` (or locks up), the SM
  takes the fault.
- The SM's fault handler runs `LMM_SystemLmReset` → shutdown then boot
  of the M7 LM: `DEV_SM_CpuStop` holds the M7 (it asserts the M7-mix
  reset lines via `SRC SLICE_SW_CTRL.RST_RSTR` and sets CPUWAIT in
  AONMIX `M7_CFG`), then `DEV_SM_CpuStart` releases it. The model turns
  the CPUWAIT set into a halt and the clear into a `cpu_reset` + resume,
  so the M7 re-runs from its ITCM reset vector.

For the SM to **manage** the M7 at all, it must learn the M7 from the
boot-ROM handover table it reads at startup
(`LMM_CpuInit` → `DEV_SM_RomBootCpuGet`). On hardware the boot ROM
loads the M7 image and records it; this emulator loads the M7 image
directly (`-device loader`), bypassing the ROM, so the machine
fabricates a minimal one-entry handover for the M7 in reserved M33 DTCM
before the SM runs. That is what lets the SM boot the M7 via
`LMM_CpuStart` (releasing CPUWAIT and enabling the fault IRQ) rather
than the machine force-starting it. The handover is M7-only by design:
the A55 boots outside the SM's LMM path, so it is unaffected.

`tests/m7-fault-recovery` proves the chain: an M7 fixture that
deliberately asserts `SYSRESETREQ` on its first boot, with a DTCM boot
counter that survives the core reset. The counter reaching 2 confirms
the M7 faulted **and** the real SM restarted it — with no SM the M7
would fault once and never come back.

### A note on the M7 fingerprint address

The Step 2 standalone M7 test firmware (`tests/cm7-hello`) writes a
fingerprint magic word + ASCII string to **M7-view `0x20000000` (the
start of the M7's own DTCM)**, observable from the A55/system side via
the architectural system-view alias of M7 DTCM at **`0x20400000`** per
the upstream Linux `imx_rproc_att_imx95_m7` attribute table.

This is **not** the same as the M-core DRAM carveout that Linux's
`imx-rproc` driver uses for remoteproc — that carveout lives in shared
DDR starting at `0x88000000` and includes the `rsc_table` at
`0x88220000` (the resource-table contract between Linux and the M-core
firmware). The Step 2 hello firmware deliberately stays out of shared
DDR entirely: a fingerprint there would have to compete with whatever
Linux placed in general DRAM (initramfs, page cache, etc.), and an
earlier draft of this firmware that wrote to a "looks-safe-enough" DDR
address (`0x88200000`, just below `rsc_table`) was found to corrupt the
initramfs and prevent Linux from booting. The right channel for a
cross-CPU fingerprint is the M7's own private memory, exposed through
its designed-in system-view alias — which is exactly the channel the
upstream remoteproc driver uses to deposit firmware *into* the M7.

The full Linux-remoteproc protocol — which uses `rsc_table` to
negotiate memory regions, virtio devices and trace buffers between
Linux and the M-core — is **not** implemented in the Step 2 hello
firmware. That belongs to the Step 4 scenario above, where the SM boots
the real FreeRTOS M7 firmware and Linux's `imx_rproc` driver **attaches**
to the already-running core (it does not start it) and reads the
resource table the firmware publishes at the DTS address.

Step 4 wires this end-to-end; Step 5 adds SM-driven M7 fault recovery
(above). The remaining v1.x work is docs polish + the validation report
(Step 6).

---

## 6. Networking — three ENETC ports (two 1G + one 10G)

The NETC block is modelled end to end: a functional GICv3 ITS + an
integrated-ECAM PCIe host + a from-scratch ENETC v4 Ethernet PF
(`hw/net/fsl_enetc.c`, PCI `1131:e101`) with a BD-ring DMA engine and MSI-X
via the ITS. The stock Linux `nxp_enetc4` driver binds it, the port links up
at 1Gbps, and traffic flows. RX BD-ring scatter and ring wraparound have
deterministic qtests (`tests/qtest/fsl-enetc-test.c`), and a 24-hour
single-port iperf load-soak over this datapath passed (4.76 B frames /
7.19 TB, ~661 Mbps avg, zero rx/tx errors or drops, flat memory).

**Two 1G ports** are now wired and tested — ENETC0 (`ethernet@0,0`, devfn
`0x0`) and ENETC1 (`ethernet@8,0`, devfn `0x40`), the 1G pair the boards pin
out. ENETC0 sits at devfn `0x0` because the real NETC ECAM is an
integrated-endpoint host with no bridge there; gpex's own root device is
relocated to the unused slot `31.0` to free it. Both ports are validated with
a **back-to-back traffic test** (`tests/netc/run-2port.sh`), which joins the
two PFs on one QEMU L2 hub and pings `eth0`↔`eth1` (with `eth1` moved into its
own netns so frames must cross the modelled wire, not loop back in the host
stack). This runs on **both** the 19×19 EVK and 15×15 FRDM device trees — the
same QEMU machine, only `-dtb` differs — exercising SoC-model generality that
single-board validation can't. The test DTB is patched
(`tests/netc/patch-dtb.py`) to enable both ports as `fixed-link`, drop the
absent efuse MAC, and rewrite the `msi-map` to identity (QEMU's ITS uses the
PCI requester-ID as the DeviceID). The PFs attach to `-nic` backends (not bare
`-netdev`).

**Third port (ENETC2 / 10G) — done, two ways (v2.1.0 fixed-link, v2.4.0 real
chain).** The EVK's second physical port is ENETC2 (`ethernet@10,0`, devfn
`0x80`), a **10G `10gbase-r`** interface with in-band-status link semantics. It
comes up two ways: (a) as a third fixed-link PF (`tests/netc/run-10g.sh`), and
(b) — the v2.4.0 "Path B" work — through the **fully real PHY chain**: a new
NETC EMDIO controller (`hw/net/imx95_netc_emdio.c`, a PCI endpoint on a second
GPEX host for the bus-1 ECAM `pcie@4cb00000`) fronting an Aquantia AQR113C c45
PHY, plus the port's internal DesignWare xPCS. The stock `ethernet@10,0` node
(real `phy-handle`, `managed = "in-band-status"`) links at 10 Gbps with the
`Aquantia AQR113C` driver bound and no `pcs_config` timeout
(`tests/netc/run-real-10g.sh`). The key fix was a model-fidelity one: the ENETC
PF advertised PCI Revision ID 1, and the driver routes a rev1 in-band PCS
through a Lynx PCS but a rev4 one through the DW xPCS — so a stray revision byte
silently forked the driver down the wrong subsystem. On the older
**`imx95-scaffold`** reference branch (pure v1) networking is not present — NETC
is the additive v2.0.0 work, now part of the default `main` branch.

**Downstream note — the BSP rootfs `apt` setup.** Even with outbound
networking via `-nic user` (slirp), NXP's BSP rootfs
(`imx-image-full-imx95evk`) ships `/usr/bin/apt`
configured with a populated `/etc/apt/sources.list.d/`; without a
reachable mirror, package downloads can still fail. Three
working paths for downstream users who need to add packages to the
rootfs:

1. **Pre-bake via Yocto** — edit the image recipe (or a local
   `bbappend`) to add `IMAGE_INSTALL:append = " <pkg-dev> <pkg2-dev>"`
   and `bitbake imx-image-full`. The cleanest long-term posture for any
   workflow that wants a self-contained rootfs.
2. **Pre-populate the apt cache** — `apt download` the needed `.deb`
   files on the host (against NXP's repos), copy them into the rootfs's
   `var/cache/apt/archives/` before booting, then `apt install -y
   --no-download <pkg>` from inside the guest.
3. **Cross-compile from a Yocto SDK** — `bitbake imx-image-full -c
   populate_sdk` produces the standard NXP toolchain installer; install
   to `/opt/fsl-imx-xwayland/walnascar/`, source the
   `environment-setup-armv8a-poky-linux` script, cross-build, bind-mount
   the result into the rootfs.

This is a rootfs/mirror-reachability matter, not a separate model bug.
Surfaced during the first non-author install-target evaluation (see
`validation-report.md`'s "First-customer ecosystem readiness check"
section).

---

## 7. Intentionally-deferred model fidelity (with reasons)

A handful of features are modelled to the point Linux needs and then stop
short, by deliberate choice. Almost none is a *silent-wrong* — the worst class,
where a model returns a plausible-but-incorrect result — each is an honest "not
exercised", an honest "no data", or a clean workaround. The one borderline case
(the ELE read-fuse stub, below) is flagged honestly rather than trusted. They are
recorded here so the scope is explicit rather than surprising.

- **The Arm SMMU-v3 is not modelled; all DMA is identity-mapped.** This is the
  largest *silent-wrong* exposure in the model and is kept honest by
  announcement rather than by modelling. `iommu@490d0000` is a declared stub
  (`hw/misc/imx95_smmu_stub.c`) that reads as zero: enough for U-Boot SPL's
  `disable_smmuv3()` to finish, and it makes Linux's `arm-smmu-v3` fail probe
  deterministically (`no translation support!`, -ENXIO). Because `iommus` and
  `iommu-map` are *optional* fw_devlink supplier bindings, the 31 stream IDs
  across 10 masters (eDMA3, uSDHC1-3, USB2, USB3, Neutron, pcie0/1, NETC) are
  not blocked: each waits out the 10 s deferred-probe timeout, warns `deferred
  probe timeout, ignoring dependency`, and binds with direct DMA ops. Measured
  on a plain boot: `fsl_enetc4 0002:00:10.0: deferred probe timeout, ignoring
  dependency` at t=12.3 s. Real silicon runs the same masters *translated* and
  in *strict* mode (13 iommu groups, `features 0x01f4deaf`, ias 40 / oas 36 on
  a FRDM-IMX95-PRO), so IOVA never equals PA there. The false-pass classes are
  therefore: a CPU physical address used where a `dma_addr_t` is required
  (notably the Neutron `base_ddr` ioctl field, which the kernel writes to
  hardware unvalidated), DMA after `dma_unmap`, under-sized mappings, a new
  master or ENETC VF with no entry, and IOVA leaks. The machine warns once on
  the guest's first `SMMU_IDR0` read, and `imx95-evk.c` warns again if a
  supplied dtb has had the properties stripped (such a dtb must never be
  booted on silicon, where unattached streams get ABORT stream-table entries).

  The first of those two fires on *every* Linux boot, because the stock dtb
  always carries the `arm,smmu-v3` node even when a test has stripped the
  masters' `iommus` properties, so the driver always probes and always reads
  IDR0. A harness that treats any stderr output as a failure can opt out:

  ```
  -global driver=imx95.smmu-stub,property=quiet,value=true
  ```

  The long form is required — `-global`'s shorthand splits on the first `.`, so
  `-global imx95.smmu-stub.quiet=true` is rejected with "invalid class name".
  It suppresses only the host-side announcement; the guest still prints
  `arm-smmu-v3 490d0000.iommu: no translation support!` and DMA is identity
  either way. The dtb audit warning is deliberately *not* gated, since it only
  speaks when that particular dtb has actually been altered.

  **Why it is not simply modelled.** QEMU ships a full SMMUv3, and a re-run of
  the 2026-06 integration spike with the GIC SPI budget corrected (320 → 384,
  which was the real cause of that spike's abort — not MSI/ITS corruption as
  first recorded) gets surprisingly far on the *stock* dtb: the driver probes,
  11 iommu groups form, zero faults, and devices bind at 0.8 s instead of
  12.3 s. It is still not shippable, because QEMU's SMMUv3 translates only its
  single `primary-bus`, so a master that *keeps* its `iommus` property lands in
  a translating domain Linux programs and QEMU does not honour — `tests/sd-emmc`
  and `tests/netc/run-2port` FAIL, while `tests/usb3` and `tests/neutron` pass
  *only because those tests strip the property*. **A partially-plumbed SMMU is
  worse than none**: identity mapping is at least self-consistent, whereas that
  configuration makes Linux believe translation is happening while QEMU does
  not do it, and raises no fault when they disagree. The experiment is preserved
  on an unpublished branch `smmu-spike-2` (marked DO NOT MERGE).

  **The full decision record is `docs/imx95/smmu-not-modelled.md`** — the
  hardware's stream-ID table, what both spikes measured, why a custom SMMU is
  the wrong answer, and the four additive changes that would close the gap
  (which also retire the earlier claim that there is "no incremental path";
  that held for the generic device only).

- **ELE `READ_FUSE` (0x97) returns fuse value 0 with a SUCCESS status for the
  S400-served fuse banks that are not modelled** (`hw/misc/imx95_ele_server.c`).
  This is the one item in this list that leans *silent-wrong*: a consumer cannot
  distinguish "the fuse is genuinely 0" from "not modelled." Exposure is narrow —
  the MAC and most fuses come from the readable FSB shadow region (which *is*
  modelled); only the S400-API banks hit this path, and three stock kernels boot
  clean today. It is deliberately not "fixed" to a failure status, because the
  OCOTP/efuse driver (`read_words_via_s400_api`) validates a 3-word response and
  takes the word from `data[1]` — returning failure risks regressing probe. The
  honest upgrade is an opt-in honest-fault (the pattern the Neutron NPU uses via
  its MBOX error_code) or modelling the real S400 banks; flagged here until then.

- **MICFIL capture rate + SPDIF/XCVR TX rate — hardcoded, not derived (the
  clock Hz lives in the SM, not the model).** `MICFIL_WORD_NS` (48 kHz) and
  `XCVR_TX_WORD_NS` (96 kHz) are hardcoded scaffold, the same class as the SAI
  fixed-48-kHz bug that *was* fixed (SAI's rate authority is the wm8962 codec,
  which announces it over a wired GPIO — MICFIL/XCVR have no such authority). On
  silicon the rate is `pdm_mclk / (CLKDIV·OSR·8)` (MICFIL) / `phy_clk / 64`
  (XCVR), where the driver keeps the divisors constant and puts the rate in the
  clock via `clk_set_rate`. On i.MX95 that goes over SCMI to the SM, which
  programs the AUDIO_PLL + root — **and the resulting Hz is computed by the SM
  firmware's clock-tree walk (`DEV_SM_ClockRateGet`), not stored in any register
  the model can read**: `hw/misc/imx95_ccm.c` holds the root CONTROL words but
  not the Hz, and `hw/misc/imx95_anatop.c` is a PLL lock-stub with no analog
  rate. So the rate is genuinely *not observable in the model* without
  replicating the SM's AUDIO_PLL fractional-N + PDM/SPDIF-root MUX/DIV tree in
  QEMU.

  This is confirmed, not assumed: an anti-fabrication boot (91emulator's guard —
  dump the guest's own `clk_summary` during an active capture) measured the SM
  really does feed a genuine `pdm_mclk = 49152000` (= 48000 × 1024) at capture
  time. So the rate is REAL and the scaffold is not a silent-wrong (nothing
  consumes a wrong rate: the capture/spdif tests exercise only the one rate the
  hardcode matches).

  But it is **not derivable in the model** — proven by measurement, not assumed.
  Instrumenting the ANATOP model to dump AUDIO_PLL1 (0x44481100) as the SM
  actually programs it during a live capture yields `CTRL=0x03 NUM=0 DENOM=0
  DIV=0x00013b00, all four DFS_DIV=0`. Decoded with the SM's own field masks
  (`MIMX95_PLL.h`: MFI[24:16], RDIV[15:13], ODIV[7:0]) that is `MFI=1, RDIV=1,
  ODIV=0` → a 24 MHz VCO, which **cannot encode the 393216000 the SM reports over
  SCMI** (pdm = that ÷8). In other words: because QEMU has no analog PLL, the SM
  firmware does NOT write coherent ANATOP registers — it acks POWERUP/LOCK and
  serves the rate from its own internal clock-tree state (`DEV_SM_ClockRateGet`).
  So there is no register content in the model to derive from; "model the PLL
  tree" would have nothing to compute against. The only in-model source of the Hz
  is the SM firmware itself, which QEMU could reach only by acting as an SCMI
  client to its own SM — architecturally absurd. Left as honest scaffold: the
  rate is real, latent, and genuinely un-derivable from the modelled registers.
  Recorded here (with the measured AUDIO_PLL1 dump) so this is not re-investigated
  from scratch.

- **DPU 2D blit — ROP9 raster ops (deferred by consumer-touched-fields).** The
  blit engine models fill, copy, the Porter-Duff blends, global and
  premultiplied alpha, rotation and flips, scaling, warp, and the RGB and YUV
  formats `libg2d-dpu` offers (see the next entry). It does **not** model ROP9
  raster ops (AND/OR/XOR of source with destination): neither the mainline
  `dpu95-blit` driver nor `libg2d-dpu` programs a raster op; both leave
  `ROP9_CONTROL` at pass-through, which a plain copy already represents. A
  non-pass-through `ROP9_CONTROL` is logged as unimplemented. With no consumer
  and no silicon output to compare against, a raster-op model could not be
  verified. Left at pass-through on purpose.

- **DPU 2D blit — verified against silicon for what `libg2d-dpu` drives; four
  gaps remain.** The blit arithmetic (blending, format conversion, YUV
  conversion and chroma filtering, scaling, warp) was fitted to an i.MX 95
  board with the same `libg2d-dpu` release. `tests/blit/g2d_ref.c` runs 114
  reference blits and 113 give the same bytes as the board (hashes in
  `tests/blit/g2d-ref-expected.txt`). The NXP samples `g2d_basic_test`,
  `g2d_dmabuf_blit_test`, `g2d_yuv_test`, `g2d_dpu_warp_dewarp_test`,
  `g2d_wayland_shm_test` and `g2d_wayland_cf_test` behave as on the board
  (`g2d_wayland_dmabuf_test` crashes on both). The remaining gaps:
  - **`scale_down_50x37`** differs by one code in three samples: the scaler
    resolves rounding ties in a shrink differently, and the rule was not found.
  - **YUV sources on FetchRot9** — rotation by 90/270 degrees or warp of a YUV
    source — are skipped and logged under `-d unimp`. `g2d_basic_test` only
    times these cases, so it reports nothing.
  - **Warp at 4K** (`g2d_dpu_warp_dewarp_test` mode 3) has not been compared
    with the board.
  - **The GStreamer G2D elements do not register in the guest.** They look for
    `/sys/devices/soc0`, which `drivers/soc/imx/soc-imx9.c` creates from the
    reply to the `IMX_SIP_GET_SOC_INFO` SMC (`0xc2000006`). Nothing answers
    that SMC on a direct kernel boot. With a userspace shim that supplies the
    SoC ID, the four `imxvideoconvert_g2d` test pipelines give the same output
    as on the board.

  Further unmodelled settings that no tested client uses (scaler start phase,
  nearest-neighbour filter mode, YUV modes other than full-range BT.601,
  sequencer error halt) are listed in `docs/system/arm/imx95-evk.rst`. Weston's
  G2D renderer needs the Mali GPU driver (section 3), so Weston runs with the
  pixman renderer.

- **OCOTP fuse nvmem — MAC via DT workaround (ELE-gated).** The FSB fuse shadow
  is seeded with real NXP-OUI MACs, but the `fsl,imx95-ocotp` nvmem driver
  hard-defers on `imx_get_se_data_info()`, which needs the EdgeLock (`fsl-se`)
  secure-enclave driver to fully probe. That probe is a multi-step ELE exchange
  (SoC info + FW version + `imem_state` + `soc_device_register` + an SE-firmware
  authenticate path) against an ELE responder that is a deliberate v0.1 stub. So
  the ENETC MAC is supplied via a `local-mac-address` DT patch in the test
  harnesses instead of resolving from the efuse nvmem cell. Closing this means a
  real ELE bring-up to remove a clean, universal workaround — low ROI, deferred.

- **Audio SAI capture — no codec ADC route (shared with i.MX91).** Playback
  (WM8962/SAI3) and PDM capture (MICFIL) work end-to-end; **SAI RX capture** does
  not, because there is no codec-driven `RCSR.RE` ADC-DAPM route modelled (the
  same WM8962-ADC-DAPM gap the i.MX91 has). Capture returns silence, not wrong
  data.

- **Audio BT-SCO — registration-bar (dummy codec).** The BT-SCO ASoC card
  registers, but there is no SCO datapath because there is no real SCO codec
  behind it. Honest absence, not wrong data.

---

## On "stock NXP DTB boots"

The project boots the **unmodified** NXP EVK device tree — limitations are
handled by modelling or stubbing devices in the QEMU machine, never by editing
the DTB to hide hardware. Where a limitation can't be closed from inside the
machine model (cpuidle's GIC WakeRequest, icount's idle behaviour), it is an
honest, documented gap at the QEMU-core layer, not a fidelity compromise in the
machine.
