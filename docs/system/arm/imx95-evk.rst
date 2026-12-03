.. SPDX-License-Identifier: GPL-2.0-or-later

NXP i.MX 95 19x19 Evaluation Kit (``imx95-19x19-evk``)
======================================================

The ``imx95-19x19-evk`` machine models the NXP i.MX 95 19x19 LPDDR5
Evaluation Kit. The i.MX 95 is a heterogeneous SoC; the machine
correspondingly emulates a fixed topology of **6 Cortex-A55 application
cores, 1 Cortex-M33** that runs the NXP **System Manager** (SM)
firmware, **and 1 Cortex-M7** real-time core that the System Manager
boots, manages and fault-recovers (see ``Cortex-M7 real-time core``
below).

A defining property of this SoC is that the System Manager firmware is
the only SCMI provider: Linux's clock, perf-domain, power, sensor, and
reset operations are all served by the SM running on the M33 over a
shared mailbox (MU2), not by software inside QEMU. Booting Linux to
userspace on this machine therefore requires the SM firmware as an
input — see ``Required artifacts`` below.

Supported devices
-----------------

The ``imx95-19x19-evk`` machine implements the following devices:

 * 6 Cortex-A55 application cores
 * 1 Cortex-M33 (System Manager core; runs NXP SM firmware)
 * 1 Cortex-M7 (real-time core; SM-booted and SM-managed)
 * Generic Interrupt Controller (GICv3, GIC-600 layout)
 * LPUART serial controllers (LPUART1 = Linux console; LPUART2 = SM
   debug monitor; LPUART3 = M7 console)
 * NXP Messaging Unit v2 (MU2) with the dual-aperture A55-MUA <->
   M33-MUB cross-connect that carries SCMI; plus MUI_A5 (M7 <-> SM
   SCMI) and MU7 (A55 <-> M7 rpmsg) cross-connects
 * BLK_CTRL_S_AONMIX CPU-WAIT gates (the SM's M7 and A55 hold/run control)
   and the A55 reset-vector registers
 * System Counter (24 MHz live up-counter with compare-match IRQ; the
   Linux broadcast clockevent on this machine)
 * uSDHC storage controller (SDMA, used by U-Boot SD boot)
 * LPI2C masters (interrupt-driven; used by the SM for PMIC / IO
   expander bring-up, and by Linux for the wm8962 audio codec and the
   USB-VBUS / audio-power IO expanders)
 * NETC Ethernet: a functional GICv3 ITS, an integrated-ECAM PCIe host,
   and three from-scratch ENETC v4 Ethernet PFs (``hw/net/fsl_enetc.c``,
   PCI ``1131:e101``) with BD-ring DMA and MSI-X via the ITS; the stock
   ``nxp_enetc4`` driver brings up two 1G ports (``eth0`` / ``eth1``)
   and the 10G ``eth2`` (fixed-link ``10gbase-r``)
 * FlexCAN: all five controllers on QEMU's CAN bus subsystem (real
   frame TX/RX, validated with the Linux ``flexcan`` driver)
 * usb2 ChipIdea USB host (``-device usb-kbd`` enumerates as a USB HID
   keyboard; the VBUS PCAL6524 expander on LPI2C is modelled)
 * DPU display: the primary-plane FetchLayer scans a framebuffer out of
   guest DRAM to a QEMU console, and the FrameGen vblank / shadow-load
   interrupts are funnelled through a ``fsl,imx-irqsteer`` model, so the
   ``dpu95`` driver binds, atomic commits complete on interrupt, and the
   kernel boot logo renders at 1920x1200 on the LVDS panel timing
 * DPU 2D blit engine: the ``dpu95`` blit render node, driven by NXP's
   ``libg2d``, runs through a model of the command sequencer (with real
   SYNC stalls), the blit fetch units, BlitBlend9, the scalers, the warp
   path and Store9, and computes the result into guest memory. The G2D
   sample programs, ``g2d_yuv_test`` and the GStreamer ``imxvideoconvert_g2d``
   and ``imxcompositor_g2d`` elements give the same output as on a board
   (see ``Caveats``)
 * Audio: eDMA (``hw/dma/imx95_edma.c``), SAI and MICFIL front-ends, and
   a WM8962 I2C codec, so all three EVK ASoC cards register
   (``wm8962-audio``, ``micfil-audio``, ``bt-sco-audio``)
 * HW JPEG codecs (``mxc-jpeg``) register as V4L2 mem2mem devices
   ``/dev/video2`` (decode) and ``/dev/video3`` (encode)
 * Functional models for the SM bring-up path: ANATOP (PLL lock and
   DFS), SRC (system reset controller), GPC (general power
   controller), ELE responder, FSB (fuse shadow block), eMcem, PF53
   and PCAL6408A on LPI2C
 * Logging stubs for blocks that are not on the boot critical path or
   that have no behaviour to emulate (Wave6 VPU, GPU/NPU MMIO, PCIe
   link training, the camera ISI/ISP, watchdog, etc.)

The Mali-G310 (GPU), Wave6 (VPU), and Neutron (NPU) are intentionally
probe-time stubs only; no rendering, codec, or inference occurs. The DPU
and the HW JPEG / audio paths are modelled to their registration bar (the
drivers bind and the devices enumerate, and the DPU additionally renders
the boot logo), but functional compositing, playback / capture and codec
encode-decode are not driven. See ``Caveats`` below.

Boot options
------------

The ``imx95-19x19-evk`` machine can start a Linux kernel directly
using ``-kernel``, but **only together with the System Manager firmware
loaded onto the Cortex-M33** via ``-device loader,...,cpu-num=6``.
Booting Linux without the SM firmware leaves the M33 halted, nothing
answers SCMI, and Linux will hang at ``arm-scmi`` probe.

Required artifacts
''''''''''''''''''

Four artifacts are needed; all are built from NXP source trees:

* **System Manager firmware** (``m33_image.elf``). Built from the NXP
  ``imx-sm`` source tree, with the ``mx95evk`` board configuration:

  .. code-block:: bash

     git clone https://github.com/nxp-imx/imx-sm.git
     cd imx-sm
     make config=mx95evk
     # Result: build/mx95evk/m33_image.elf

* **aarch64 Linux kernel** (``Image``). Either the NXP BSP kernel
  (e.g. ``linux-imx`` 6.12.49) built with the NXP defconfig, or a
  mainline kernel built with the standard arm64 defconfig — both have
  been tested.

* **Device tree blob** (``imx95-19x19-evk.dtb``). Produced by the same
  kernel build under
  ``arch/arm64/boot/dts/freescale/imx95-19x19-evk.dtb``.

* **Initramfs** (``*.cpio.gz``) containing an ``/init``. Any aarch64
  initramfs will do; the project ships a script that builds a static
  BusyBox initramfs at ``tests/busybox-initramfs/build.sh`` (it
  downloads Ubuntu's prebuilt static-aarch64 BusyBox; no cross
  compiler required on the host).

Direct Linux Kernel Boot
''''''''''''''''''''''''

Once the four artifacts are built, boot Linux to userspace as
follows:

.. code-block:: bash

  $ qemu-system-aarch64 -M imx95-19x19-evk -m 2G -display none \\
      -kernel Image \\
      -dtb imx95-19x19-evk.dtb \\
      -initrd initramfs.cpio.gz \\
      -device loader,file=m33_image.elf,cpu-num=6 \\
      -append "earlycon=lpuart32,mmio32,0x44380010 \\
               console=ttyLP0,115200 cpuidle.off=1 rdinit=/init" \\
      -serial mon:stdio -serial null

On a successful boot, Linux negotiates SCMI with the real SM
(``SCMI Protocol v2.1 'NXP:IMX' Firmware version 0x333``), brings up
all 6 A55 cores via PSCI, mounts the initramfs, and starts ``/init``.

LPUART1 (``ttyLP0``) is Linux's console; it is wired to the first
``-serial`` backend above. LPUART2 carries the System Manager's own
debug monitor; it is wired to the second ``-serial`` backend
(``null`` above), and can be redirected to a separate file or pty if
desired.

Booting from the card, as the ROM does
''''''''''''''''''''''''''''''''''''''

The ``-device loader`` lines above hand firmware straight to a core, which is
not how a board starts. With **no** ``-kernel``, the machine instead stands in
for the boot ROM: it walks the AHAB container set 32 KiB into the device on
uSDHC1, loads each executable image to the address its container entry names,
and only then starts the M33 and lets the SM release the A55. So a card
carrying a full image set needs nothing else on the command line:

.. code-block:: bash

  $ qemu-system-aarch64 -M imx95-19x19-evk -m 2G -display none \\
      -drive if=none,format=raw,file=boot.img,id=mmc0 \\
      -device emmc,drive=mmc0 \\
      -serial mon:stdio -serial null

``tests/uboot/mkbootimg.py --sm m33_image.bin --spl u-boot-spl.bin`` builds
such an image; ``tests/uboot/run.sh`` boots one through to a U-Boot prompt and
a byte-exact TFTP transfer. Note that the SM goes in as the raw
``m33_image.bin``, not the ELF: a container entry carries an explicit load
address, which is what the ROM works from.

The ROM reads every image whose container entry declares ``IMG_TYPE_EXEC``,
to the address that entry names, whatever core it is for; the core id only
decides whether the A55's reset vector is taken from it or the M33 is
re-reset. Media built for the ``-device loader`` flow is left untouched and
boots exactly as it did before, because the set it describes ends at its
second container and the one image in reach carries no ``IMG_TYPE_EXEC``.
The walk itself can be followed with
``-D walk.log -trace 'imx95_rom_*'``:

.. code-block:: none

  imx95_rom_container container at 0x8000 hdr_len 0x10 images 0
  imx95_rom_container container at 0x8400 hdr_len 0x110 images 2
  imx95_rom_image load core 1 from 0x9000 to 0x1ffc0000 size 0x2c750
  imx95_rom_image load core 2 from 0x35800 to 0x20480000 size 0x2aaa1

The vendor's EL3 firmware
'''''''''''''''''''''''''

The chain above is the one our own build produces, where U-Boot itself runs at
EL3 and QEMU answers its PSCI SMCs. A board runs firmware below U-Boot, and
that boots here too. Set 1 of an NXP ``imx-boot``/``flash_all`` image holds
three images, not one - BL31 at 0x8a200000, U-Boot at 0x90200000 and OP-TEE at
0x8c000000 - and SPL takes its entry point from image 0, so it enters BL31
rather than U-Boot. Build media the same way and tell the machine that EL3 now
belongs to the firmware:

.. code-block:: bash

  $ python3 tests/uboot/mkbootimg.py u-boot.bin boot.img \\
      --sm m33_image.bin --spl u-boot-spl.bin \\
      --bl31 bl31.bin --optee tee.bin
  $ qemu-system-aarch64 -M imx95-19x19-evk,el3-firmware=on -m 2G \\
      -display none \\
      -drive if=none,format=raw,file=boot.img,id=mmc0 \\
      -device emmc,drive=mmc0 -serial mon:stdio -serial null

``el3-firmware=on`` leaves QEMU's built-in PSCI handler off the SMC conduit so
BL31 owns EL3, as it does on silicon. Without it QEMU answers the SMCs BL31
exists to implement. It cannot be derived: the card is attached after the CPUs
are realized, so nothing can see that set 1 holds a BL31.

The chain then runs ROM -> SM -> SPL -> BL31 (EL3) -> OP-TEE (S-EL1) ->
U-Boot (BL33). ``tests/uboot/run-tfa.sh`` checks the stages that announce
themselves on the console - SPL, the passover, BL31's banner, U-Boot as BL33,
an interactive prompt - and fails on U-Boot's ``api uid mismatch``, which is
the only thing this console says about OP-TEE and it only says it when OP-TEE
is absent. For positive evidence that BL32 is live, ``run-tfa-linux.sh``
checks ``optee: revision``, which is a real round trip through BL31 into
OP-TEE. Two pieces of the model exist only for this chain:

* **The SM's second SCMI channel.** Its own configuration declares two agents
  for the AP - ``SCMI_AGENT1 name="AP-S", secure`` on MU1 and
  ``SCMI_AGENT2 name="AP-NS"`` on MU2 - and TF-A is the secure one. MU1 is
  cross-connected like MU2, with one shared SMT page behind two apertures.
* **Two more ELE services.** BL31 uses the ELE mailbox at 0x47540000, which is
  neither of the two U-Boot uses, and OP-TEE's RNG init polls
  ``ELE_CMD_TRNG_STATE`` until both of its state bytes report ready.

BL31 and OP-TEE are NXP BSP artifacts and are not redistributable, so they are
operator-supplied; both can be taken out of a BSP ``imx-boot`` image, which is
a container set in the format ``mkbootimg.py`` documents.

NXP's released image, unmodified
''''''''''''''''''''''''''''''''

``tests/uboot/run-vendor-image.sh`` puts a BSP ``imx-boot``/``flash_all`` on
the card exactly as NXP ships it - nothing extracted, repacked or rebuilt -
and boots it. A released image differs from the one ``mkbootimg.py`` builds in
three ways, all of which the emulated ROM now handles: its container headers
are version 2, the stride between them is 0x4000 rather than 0x400, and its
set has three containers because the second one is a V2X container, which is
the only shape in which a third is looked at at all.

The stride is a function of the SoC revision, not a constant. U-Boot's
``container_hdr_alignment()`` returns 0x400 below rev 2.0 and 0x4000 from rev
2.0 up, and the ROM follows the same rule off the same place, the machine's
``soc-rev`` property (the byte ``ele_get_info()`` reports; 0xA1 is rev 1.1,
0xB0 is rev 2.0). One property, because a ROM and the SPL it loads disagreeing
about where the next header is would be a silent misboot. The default stays
0xA1; a released image needs that revision, and the EL3 firmware it carries
needs EL3 left to the guest::

  -machine imx95-19x19-evk,el3-firmware=on -global fsl-imx95.soc-rev=0xb0

With that, the chain measured on a ``LF6.18.20`` EVK image runs end to end:
the ROM walks the set and loads NXP's SM to M33 ITCM and NXP's SPL to OCRAM,
the SM announces itself on the M33 console, SPL reads the ROM passover, works
out the second image set at 0xf5800 by its own arithmetic and loads all three
images in it - TF-A BL31 v2.14.1 to 0x8a200000, OP-TEE to 0x8c000000 and
U-Boot proper to 0x90200000 - BL31 runs at EL3, enters OP-TEE in secure EL1,
and U-Boot proper comes up as BL33 and offers a prompt. That U-Boot prints
``i.MX95 Rev2.0``, which is the guest reading back the revision the
``soc-rev`` property set rather than this document asserting it.

``el3-firmware=on`` is required, for the same reason the TF-A tests need it:
EL3 belongs to the guest here, so QEMU's own PSCI has to be off. Without it
the SMC OP-TEE issues to tell BL31 its init is done gets answered by QEMU
instead, OP-TEE never hands back, and the chain stops after BL31's banner
with all three images correctly loaded and CPU 0 parked in secure EL1 - a
failure that prints nothing at all.

Two things are worth knowing about this path:

* SPL and U-Boot both report ``Failed to get ddr cfg, scmi_err = -131``, and
  the consequence is a wrong number rather than a failure: U-Boot's
  ``board_phys_sdram_size()`` falls back to its compile-time size when the
  call fails, so **it prints the EVK's 15.8 GiB whatever ``-m`` said**. At
  ``-m 2G`` the first bank it derives still ends exactly at the top of real
  memory, so it relocates and runs; a smaller ``-m`` would not be safe.

  -131 is ``SM_ERR_POWER``. NXP's own SM is the one answering, and it answers
  that way because it powers the DDR power domain off early in its own init
  and never powers it back on, so it has no DDR regions to report. Two causes
  have been ruled out by measurement: it is not the SM's "was DDR initialised
  by the OEI" test, which reads the DRAM PLL's ``CTRL.POWERUP`` and which this
  machine now satisfies (that power-down no longer happens), and it is not the
  DRAM PLL rate. What is left is a ``DEV_SM_PowerStateSet(DDR, OFF)`` whose
  caller is inside the released SM binary, which is a different build from the
  ``imx-sm`` source. The half of it this tree owns is in place: the DDRC at
  0x4e080000 is modelled and reports this machine's own geometry, which the SM
  does read - its DRAM type comes back as LPDDR5 rather than unknown.
* Linux on top of this is the one stage still missing, and the revision is
  why. U-Boot's ``disable_smmu_node()`` strips ``iommu@490d0000`` out of the
  dtb only when the revision's top nibble is 0xa or the SM's config name is
  ``mx95alt``; this image's SM reports ``mx95evk``, so at 0xB0 neither
  applies and Linux is handed a dtb that still has the SMMU node in it -
  which this machine does not model. The machine's own SMMU gap never showed
  through U-Boot before, because every release so far reported an A revision.

Which revision real EVK or FRDM silicon reports is not measured here; the
measurement is ``/sys/devices/soc0/revision`` on a board.

Linux SMP on the secure chain
'''''''''''''''''''''''''''''

``tests/uboot/run-tfa-linux.sh`` carries that same image set up into Linux and
checks that every A55 comes online. Nothing in QEMU starts them: each core's
``CA55_RVBARADDR<n>`` is programmed with BL31's warm entry and its
``CA55_CPUWAIT`` bit is cleared, and the machine turns that released bit into
a reset of the core at the vector it was handed - which is both where it
starts and how it comes up at EL3, where BL31's warm-boot path expects to be
entered.

Worth knowing before you read a trace of it: the five secondaries are
released back to back early in the boot, long before Linux asks for any of
them, each pointed at the same warm entry, and no further gate traffic
happens when Linux does issue its PSCI CPU_ONs - so they are waiting inside
BL31 by then rather than being started one at a time. Traced with
``-trace imx95_a55_release -trace imx95_aonmix_cpuwait -trace
imx_mu_scmi_request``, that boot carries no SCMI ``CPU_START`` (the SM's own
``COMMAND_CPU_START``, protocol 0x82 message 0x4) at all. Which agent
performs the AONMIX writes is not attributed by that trace - the model does
not record the writing CPU - so while the SM owns this block on silicon and
implements exactly this sequence, reading the releases as the SM's own work
is a derivation rather than something measured here.

Two details of the model are load-bearing for this, and both were silent until
real firmware asked:

* **All six CPUWAIT bits.** Only core 0's gate was wired, because on the
  non-secure path QEMU's own PSCI starts the secondaries and the register is
  never read.
* **MPIDR.MT.** The six A55s are one DynamIQ cluster, so the core number is in
  Aff1 and Aff0 is a thread level - and MPIDR.MT is what tells a reader so.
  The affinity fields here matched the DTS while that bit stayed clear, which
  none of Linux, U-Boot or TF-A objects to, because each numbers cores its own
  way. OP-TEE's generic ``get_core_pos_mpidr()`` does object: with MT clear it
  re-normalises the MPIDR as though Aff0 held the core, derives core positions
  0, 4, 8, ..., and parks every core whose position lands past
  ``CFG_TEE_CORE_NB_CORE`` in its ``unhandled_cpu`` loop. With
  ``CFG_CORE_CLUSTER_SHIFT`` 2 and six cores that admits core 1, at position
  4, and parks core 2 onward - which is exactly what the console showed:
  CPU1 up, CPUs 2 to 5 timing out with "failed to come online", and
  ``SMP: Total of 2``. Sampling each core's PC found CPU2 in OP-TEE's
  ``unhandled_cpu`` loop with its derived position, 8, still in X0, and
  CPUs 3 to 5 queued on a BL31 lock behind it. One parked core looked like
  four broken ones.

  That this bit is set on silicon is a derivation, not a measurement: the
  vendor's own OP-TEE binary could not boot a six-core board with MT clear,
  and it does boot real boards. Reading ``MPIDR_EL1`` on an FRDM board would
  settle it.

Taking a core back out again does not work, though. Offlining one from Linux
(``echo 0 > /sys/devices/system/cpu/cpu1/online``) reports it down but warns
that it "may not have shut down cleanly (AFFINITY_INFO reports 0)", and
bringing it back fails with ``psci: failed to boot CPU1 (-22)`` - BL31
refusing a core it still believes is on.

The model is not asked to do anything for it. Traced with
``-trace imx_mu_scmi_request -trace imx95_aonmix_cpuwait``, the offline
produces exactly one request to the SM, ``COMMAND_CPU_INFO_GET``
(protocol 0x82 message 0xc) for CPU 1, and no ``CA55_CPUWAIT`` write at all;
``COMMAND_CPU_STOP`` is never sent. Nor could the SM act on one if it were:
its ``CPU_ResetSet()`` has cases for the M7 and for the A55 cluster as a
whole, and an individual A55 index falls through to a ``default`` that
returns false, so ``DEV_SM_CpuStop()`` would answer ``SM_ERR_NOT_FOUND``.
Whatever stalls is inside BL31's own CPU_OFF path, which cannot be read from
here. Nothing on a boot path needs it, so none of it is modelled.

System Manager standalone
'''''''''''''''''''''''''

To exercise the SM in isolation (no Linux), boot it with LPUART2 as
the only console and stop at the SM debug monitor prompt:

.. code-block:: bash

  $ qemu-system-aarch64 -M imx95-19x19-evk -m 2G -display none \\
      -device loader,file=m33_image.elf,cpu-num=6 \\
      -serial null -serial mon:stdio

Cortex-M7 real-time core
''''''''''''''''''''''''

The i.MX 95 System Manager owns the Cortex-M7's whole lifecycle. Unlike a
generic remoteproc model where Linux starts the M-core, on this SoC the SM
boots the M7 **before** the A-cluster and the AP logical machine does not own
the M7; Linux's ``imx_rproc`` driver therefore only *attaches* to the
already-running M7 (kernel log: ``imx-rproc imx95-cm7: lmm(1) not under Linux
Control``).

Load M7 firmware onto the M7 (CPU index 7) with a second loader device:

.. code-block:: bash

  $ qemu-system-aarch64 -M imx95-19x19-evk -m 2G -display none \\
      -device loader,file=m33_image.elf,cpu-num=6 \\
      -device loader,file=cm7_firmware.elf,cpu-num=7 \\
      ... (kernel/dtb/initrd as above for a full Linux + M7 boot)

When the SM firmware is present it boots the M7 itself: the machine fabricates
the boot-ROM image handover the SM reads at startup to learn it owns the M7
(real hardware gets this from the boot ROM; the direct ``-device loader`` path
bypasses it), so the SM runs its full ``DEV_SM_CpuStart`` for the M7. With no SM
loaded, the M7 is released directly by the machine's reset handler if its reset
vector was populated. The M7's console is LPUART3.

Two SM-managed behaviours are modelled:

* **rpmsg.** Once Linux has attached, the stock NXP ``imx_rpmsg_pingpong``
  kernel module exchanges 100 messages with an M7 rpmsg-lite client over the
  MU7 cross-connect (doorbell kicks) and shared vrings (payload) in the M7 DRAM
  carveout, printing ``goodbye!`` after the final round-trip. The
  ``Cortex-M7 rpmsg ping/pong`` functional test below exercises this end to
  end (see also ``tests/m7-rpmsg/``).

* **Fault recovery.** The M7 logical machine is configured ``reaction=lm_reset``,
  so an M7 fault triggers an SM-driven cold reset of the M7. When the M7 asserts
  ``SYSRESETREQ`` it is routed to the SM as ``CM7_SYSRESETREQ_IRQn``; the SM runs
  ``LMM_SystemLmReset`` (stop then start the M7), printing ``Reset LM 1`` on its
  debug monitor. The ``Cortex-M7 fault recovery`` functional test below
  exercises this end to end.

Storage and networking
----------------------

Both uSDHC controllers carry a card Linux can read and write. The soldered
eMMC on uSDHC1 is attached with ``-drive if=none,...,id=mmc0 -device
emmc,drive=mmc0``; the removable SD slot on uSDHC2 with ``-drive ...,if=sd``,
whose card-detect (``cd-gpios = <&gpio3 0>``) the board drives, so it is
detected on the stock EVK dtb with no override. Both appear as ``/dev/mmcblk*``
and survive an ext4 mkfs, mount and sync; ``tests/sd-emmc/run.sh`` writes a
2 MiB pattern to each raw device through the stock ``sdhci-esdhc-imx`` driver,
reads it back after dropping caches, and confirms it reached the backing image.

The three NETC ENETC ports bring up ``eth0`` / ``eth1`` (1G) and ``eth2``
(10G); attach a host backend with ``-nic`` / ``-netdev``.

Reset
-----

A reset re-runs the whole boot sequence, so the machine comes back the same way
it came up: the emulated boot ROM walks the image set on uSDHC1 again, places
the SM, SPL and any BL31 / OP-TEE / U-Boot images, and releases the cores. This
holds for ``system_reset`` from the monitor or QMP, and for a reset the guest
asks for itself - a Linux ``reboot``, or any other PSCI ``SYSTEM_RESET`` -
since both arrive by the same request path.

The ``-kernel`` boot path resets the same way; there ``arm_load_kernel()``
re-applies the kernel's entry point and the machine re-releases the boot CPU.

Caveats
-------

* **Deep cpuidle requires** ``cpuidle.off=1`` **on the kernel command
  line.** Linux's ``cpu-pd-wait`` idle state quiesces the per-CPU GIC
  CPU interface before WFI; QEMU's GICv3 model has no WakeRequest
  path, so a halted CPU is not woken by a pending interrupt while its
  interface is disabled. The kernel-command-line workaround is the
  v1.0 recommendation; the deeper fix needs upstream QEMU work in
  ``hw/intc/arm_gicv3_cpuif.c``.

* **No hardware-accelerated rendering, codec, or inference.** The Mali-G310
  GPU, Wave6 VPU and Neutron NPU are modelled far enough to be seen and
  identified, not to compute. ``kbase`` reads the real Mali-G310 GPU_ID,
  identifies the GPU (``GPU identified as 0x4 arch 10.12.7``) and reads its
  property registers, then fails the CSF bring-up cleanly with ``-EIO``
  (``Miscellaneous device initialization failed``) when the un-modelled
  reset/power/firmware handshake times out. The boot still reaches userspace.
  No Mali Vulkan ICD is installed - the userspace is Arm's proprietary
  libmali, not Mesa - so ``vulkaninfo`` reports
  ``ERROR_INCOMPATIBLE_DRIVER``.

* **The DPU 2D blit engine is verified against silicon only for what
  libg2d drives.** The inputs and outputs below were compared with an i.MX 95
  board running the same BSP and ``libg2d`` release.

  - 113 of 114 reference blits (``tests/blit/g2d_ref.c``) give the same bytes
    as the board: copy, clear, the Porter-Duff blends, global and
    premultiplied alpha, rotation and flips, scaling, crop and clip, the 12
    RGB and 10 YUV formats as source and destination, colour conversion and
    warp. The one difference is ``scale_down_50x37``, a shrink where the
    scaler's rounding of ties is not reproduced. The expected hashes are in
    ``tests/blit/g2d-ref-expected.txt``.
  - ``g2d_basic_test`` and ``g2d_dmabuf_blit_test`` pass. Five
    ``g2d_yuv_test`` conversions (including a downscale and an upscale on
    pseudo-random input), the four GStreamer test pipelines and the
    ``g2d_wayland_shm_test`` and ``g2d_wayland_cf_test`` programs behave as on
    the board; ``g2d_wayland_dmabuf_test`` crashes on both.
  - Not modelled, and logged under ``-d unimp`` when a client asks for it:
    ROP9 operations other than the pass-through (the only one libg2d uses),
    YUV conversion modes other than full-range BT.601 (converted as BT.601),
    YUV sources on the rotate/warp fetch unit (skipped), blend combined with
    scaling (scaled without blending) and the scaler start phase. Modelled
    but not compared with silicon, because libg2d does not use them: the
    scaler's nearest-neighbour filter and the constant-colour, min/max and
    subtract blend settings. Warp at 4K has not been compared either, and the
    sequencer's error halt is not modelled. Blur is accepted and ignored, as
    on the board.

  By default a blit completes inside the ``STORE9_START`` register write. The
  device property ``blit-timing`` (set with
  ``-global driver=imx95.dpu,property=blit-timing,value=on``) completes it
  later instead: after a delay computed from the engine's throughput (2 pixels
  per clock for a fill, 1 for a copy, blend or scale, 0.5 for rotate and
  warp) at the clock given by ``blit-clock-hz`` (default 400 MHz, an assumed
  value). The output is then written, the frame-complete and
  sequence-complete events and their interrupts raised, and the sequencer's
  SYNC released when the timer fires; the sequencer reports busy until then.
  The registers are latched at ``STORE9_START``, so later writes do not change
  a running blit. A save for migration completes a running blit first. The
  delay is added to the time QEMU needs to compute the blit, so frame rates
  printed by the samples still depend mostly on the host.

* **Two blit-related userspace programs cannot run.** Weston's G2D renderer
  (``use-g2d=true`` on the DRM back end) exits with ``No mali devices found``:
  it starts the Mali userspace driver, which looks for a bound ``kbase``
  device (``/dev/mali0``), and the Mali model only identifies the GPU, so the
  device never appears. This is not caused by the DPU. Weston works with
  ``--renderer=pixman``, on the DRM back end with the LVDS device tree and
  on the RDP back end. The GStreamer ``imxvideoconvert_g2d`` and
  ``imxcompositor_g2d`` elements are registered only if
  ``/sys/devices/soc0/soc_id`` exists. Linux reads it from the secure
  firmware with an SMC call, which QEMU's built-in PSCI emulation does not
  answer, so without firmware (``el3-firmware=off``) the file is missing and
  the elements are absent; they work when the file is provided (the board
  comparison above used a small library to supply it).

* **Some datapaths bring up without carrying data all the way.** The parts
  that are partial, rather than absent:

  - The NeoISP applies bilinear debayer and OB_WB0 black level / white
    balance. Gamma, colour matrix, denoise and tone mapping are accepted
    and announced, but not applied.
  - Audio playback moves real samples - a square wave reaches the QEMU audio
    backend through eDMA and the SAI3 TX FIFO - but **the requested sample
    rate does not reach the SAI**, which runs on a hardcoded 48 kHz fallback.
    At 48 kHz that fallback happens to be the right answer, so playback there
    looks correct; any other rate plays at the wrong speed rather than
    failing. ``tests/audio/run-playback.sh`` asserts this across two rates and
    currently fails at 16 kHz. Audio *capture* over BT-SCO and SAI RX
    registers its cards but has no codec-driven ADC-DAPM route, so no samples
    move on those two paths.
  - The Wave6 VPU binds and offers ``/dev/video*`` with no codec firmware
    behind it, so no frames are decoded or encoded.

  For what *is* carried end to end - DPU scanout and LayerBlend compositing,
  LVDS and MIPI-DSI output, CSI-2 to ISI capture, the camera-to-ISP chain,
  MICFIL PDM capture, the JPEG codecs - see
  ``docs/validation/test-result-matrix.md``, which is generated from the
  capability matrix and names the test behind each claim. Capability
  statements belong there rather than here, so that they cannot drift out of
  step with the tests.

* **icount is not the default boot mode.** ``-icount shift=auto``
  delays interrupt/timer delivery to idle CPUs on this heterogeneous
  A55+M33 machine, where both sides can WFI between SCMI/MU
  round-trips, inflating the boot ~9x. Enable icount only when
  debugging a race; do not use it for normal boots.

Functional test
---------------

``tests/functional/aarch64/test_imx95_evk.py`` has three env-gated cases; each
takes its artifacts from environment variables and skips cleanly (naming the
unset variables) if any are absent, since the NXP-source-built artifacts are
not redistributable:

* **Linux to userspace on the real SM** — needs ``QEMU_TEST_IMX95_KERNEL``,
  ``QEMU_TEST_IMX95_DTB``, ``QEMU_TEST_IMX95_INITRD`` and
  ``QEMU_TEST_IMX95_SM_FW``. Boots Linux and checks for the SCMI handshake
  followed by an init-printed userspace banner (~14 s on a development host).

* **Cortex-M7 rpmsg ping/pong** — needs ``QEMU_TEST_IMX95_KERNEL``,
  ``QEMU_TEST_IMX95_DTB``, ``QEMU_TEST_IMX95_SM_FW``,
  ``QEMU_TEST_IMX95_M7_RPMSG_FW`` (the M7 rpmsg-lite pingpong firmware) and
  ``QEMU_TEST_IMX95_RPMSG_INITRD`` (an initramfs bundling the matching
  ``imx_rpmsg_pingpong.ko`` and an ``/init`` that loads it). Boots the full
  A55 + SM + M7 stack and checks for the SCMI handshake followed by the
  module's ``goodbye!`` line — printed only after the 100-message exchange
  with the M7 over MU7 completes. The M7 firmware is NXP's
  ``rpmsg_lite_pingpong_rtos_linux_remote`` multicore example; the NXP BSP
  ships it prebuilt in the target rootfs at
  ``/usr/lib/firmware/imx95-19x19-evk_m7_TCM_rpmsg_lite_pingpong_rtos_linux_remote.{elf,bin}``,
  or it can be built from the MCUXpresso SDK multicore examples. See
  ``tests/m7-rpmsg/`` for a standalone harness and an initramfs recipe.

* **Cortex-M7 fault recovery** — needs ``QEMU_TEST_IMX95_SM_FW`` and
  ``QEMU_TEST_IMX95_M7_FW`` (an M7 fixture that asserts ``SYSRESETREQ`` on its
  first boot; build ``cm7_fault.elf`` via ``make -C tests/cm7-hello``). Boots
  the SM + M7 alone and checks the SM debug monitor for ``Reset LM 1`` — the
  SM taking the M7 fault and cold-resetting the M7 logical machine.

.. code-block:: bash

  $ QEMU_TEST_IMX95_SM_FW=/path/to/m33_image.elf \\
    QEMU_TEST_IMX95_M7_FW=/path/to/cm7_fault.elf \\
    meson test -C build --suite thorough func-aarch64-imx95_evk
