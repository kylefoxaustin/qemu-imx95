#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# PCIe Root Complex - arbitrary endpoint bind + MSI + DMA, via virtio-9p-pci.
#
# The DWC PCIe RC (pcie0, hw/pci-host/imx95_pcie.c) now brings up an arbitrary
# endpoint end to end - not just enumeration (tests/pcie covers e1000e link-up +
# BAR assignment). This attaches a virtio-9p-pci device backed by a host
# directory and confirms the full path: the device's driver binds, MSI-X is
# allocated and delivered through the GICv3 ITS, the endpoint DMAs the virtqueue
# from guest RAM, and a 9p mount over the PCIe device reads a host file in the
# guest. That exercises the root-port bridge forwarding (CPU -> BAR MMIO), the
# pci_setup_iommu DMA path (endpoint -> guest RAM + the MSI doorbell), and the
# requester-ID LUT.
#
# The stock EVK dtb is used unmodified. Its msi-map turns the requester ID into
# the DeviceID (controller ID << 6 | LUT stream ID), which the model applies via
# the controller's requester-ID LUT, and its iommu-map stays: the SMMU is not
# modelled, so the endpoint binds only after the 10 s deferred-probe timeout and
# the init script below waits for it.
#
# Required (override via env): QEMU, KBUILD (Image + base dtb), SM_ELF.
# SKIPs if any is missing.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)

QEMU=${QEMU:-$ROOT/build/qemu-system-aarch64}
KBUILD=${KBUILD:-$HOME/Documents/linux-imx95-build}
SM_ELF=${SM_ELF:-${SMELF:-$HOME/Documents/nxp/sources/imx-sm/build/mx95evk/m33_image.elf}}
IMAGE=${IMAGE:-$KBUILD/arch/arm64/boot/Image}
BASE_DTB=${BASE_DTB:-$KBUILD/arch/arm64/boot/dts/freescale/imx95-19x19-evk.dtb}
INITRD=${INITRD:-$ROOT/tests/busybox-initramfs/busybox-initramfs.cpio.gz}
TMO=${TMO:-130}

skip() { echo "SKIP: $*"; exit 0; }
[ -x "$QEMU" ]     || skip "no QEMU ($QEMU)"
[ -e "$IMAGE" ]    || skip "no kernel Image ($IMAGE)"
[ -e "$BASE_DTB" ] || skip "no base dtb ($BASE_DTB)"
[ -e "$SM_ELF" ]   || skip "no SM firmware ($SM_ELF)"
[ -e "$INITRD" ]   || skip "no busybox initramfs ($INITRD)"

WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
LOG="$WORK/serial.log"
SHARE="$WORK/share"; mkdir -p "$SHARE"
MARK="PCIE_9P_HOSTFILE_$$"
echo "$MARK" > "$SHARE/hostfile.txt"

STAGE="$WORK/root"; mkdir -p "$STAGE"
zcat "$INITRD" | (cd "$STAGE" && cpio -idmu 2>/dev/null)
cat > "$STAGE/init" <<INIT
#!/bin/busybox sh
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sysfs /sys
/bin/busybox mount -t devtmpfs dev /dev 2>/dev/null
/bin/busybox --install -s /bin 2>/dev/null
exec > /dev/console 2>&1
echo "=== PCIE9P ==="
i=0
while [ \$i -lt 60 ] && [ ! -e /sys/bus/pci/devices/0000:01:00.0/driver ]; do
    sleep 1; i=\$((i+1))
done
sleep 3
echo "endpoint: drv=\$(readlink /sys/bus/pci/devices/0000:01:00.0/driver 2>/dev/null | sed 's#.*/##') msi=\$(ls /sys/bus/pci/devices/0000:01:00.0/msi_irqs 2>/dev/null)"
echo "virtio: \$(ls /sys/bus/virtio/devices 2>/dev/null)"
mkdir -p /mnt
timeout 12 mount -t 9p -o trans=virtio,version=9p2000.L hostshare /mnt
echo "mount rc=\$?"
echo "hostfile: [\$(cat /mnt/hostfile.txt 2>/dev/null)]"
echo "=== PCIE9P-DONE ==="
/bin/busybox poweroff -f
INIT
chmod +x "$STAGE/init"
( cd "$STAGE" && find . | cpio -o -H newc 2>/dev/null | gzip ) > "$WORK/initrd.gz"

timeout -k 5 "$TMO" "$QEMU" -M imx95-19x19-evk -m 2G -display none \
  -kernel "$IMAGE" -dtb "$BASE_DTB" -initrd "$WORK/initrd.gz" \
  -append "console=ttyLP0,115200 cpuidle.off=1 rdinit=/init" \
  -device loader,file="$SM_ELF",cpu-num=6 \
  -device virtio-9p-pci,bus=imx95-pcie,fsdev=fs0,mount_tag=hostshare \
  -fsdev local,id=fs0,path="$SHARE",security_model=none \
  -serial file:"$LOG" -serial null >/dev/null 2>&1 || true

echo "--- pcie-9p report ---"
sed -n '/=== PCIE9P ===/,/=== PCIE9P-DONE ===/p' "$LOG"

fail() { echo "FAIL: $*"; exit 1; }
grep -qaE 'drv=virtio-pci'   "$LOG" || fail "virtio-pci did not bind to the endpoint"
grep -qaE '^virtio: virtio0' "$LOG" || fail "no virtio device created (MSI/probe failed)"
grep -qaE 'mount rc=0'       "$LOG" || fail "9p mount over the PCIe endpoint failed"
grep -qaE "$MARK"            "$LOG" || fail "host file not readable through the PCIe 9p mount"
grep -qaiE 'external abort|Unhandled fault|Internal error' "$LOG" \
    && fail "fault during the PCIe endpoint datapath"

echo "PASS: PCIe RC binds a virtio-9p-pci endpoint (MSI-X via ITS + DMA); 9p host file read end to end"
